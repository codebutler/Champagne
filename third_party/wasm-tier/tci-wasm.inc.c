/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A WebAssembly tier above the TCG interpreter (docs/wasm-emitter.md).
 *
 * Included in tcg/tci.c in the Emscripten build. A translation block that
 * has been entered tci_wasm_threshold times is queued; a batch of queued
 * blocks is translated from their interpreter bytecode into one wasm
 * module, a function per block, instantiated synchronously, and from then
 * on called instead of being interpreted. Off unless uc_tci_wasm_tier()
 * sets a threshold.
 *
 * A function has the semantics of interpreting the same bytecode:
 *   f(env: i32, sp: i32, base: i32) -> i64
 * `base` is the address of the block's bytecode: generated code refers to
 * the bytecode (jump slots, GETPC values, the block's own pointer) only
 * relative to it. The 16 TCG registers are wasm locals; no TCG temporary
 * lives across blocks, so nothing is loaded on entry or written back on
 * exit. The result is the value of exit_tb, or 1 << 32 | bytecode address
 * when control goes to a block that has no function yet, where the
 * interpreter continues.
 *
 * Every goto_tb reads its jump slot when it runs, so chaining and
 * unchaining need no invalidation. A jump back to the block's own start is
 * a wasm loop; a jump to another block that has a function is a tail call
 * of it (TW_OPT_CHAIN), found through that block's TranslationBlock, which
 * sits at a fixed distance before its bytecode.
 *
 * Helpers are the module's imports, by name, with the adapters' uniform
 * signature; the address of tci_tb_ptr is an imported constant. So a module
 * holds nothing of the build that made it, and the same bytes serve another
 * process or another link of the same sources (the store, below). Before a
 * helper call the code stores the op's bytecode address in tci_tb_ptr
 * (GETPC()); a softmmu helper gets the address after its op as its
 * return-address argument: the interpreter's values in both cases. Guest state is written to env by the same stores in the same
 * order as when interpreted, so a helper that leaves by longjmp (a wasm
 * exception here) unwinds through the function and cpu_restore_state()
 * finds the guest instruction exactly as it does for interpreted code.
 *
 * Three things are inlined instead of calling a helper each time, each
 * with the helper as its slow path:
 *  - the exit-request test at the head of every block, and the block
 *    budget of an engine that registered one (TW_OPT_CHECKS);
 *  - the softmmu TLB fast path of guest loads and stores (TW_OPT_TLB).
 */

#include <emscripten.h>
#include "exec/exec-all.h"         /* TranslationBlock */
#include "exec/helper-adapter.h"
#include "uc_priv.h"

/* The adapters of the two helpers that generated code tests inline. */
GEN_ADAPTER_DECLARE(check_exit_request)
GEN_ADAPTER_DECLARE(uc_tracecode)
GEN_ADAPTER_DECLARE(uc_traceopcode)
#define TW_ADAPTER(name) ((uintptr_t)glue(adapter_helper_, name))

#define TW_OPT_CHAIN  1
#define TW_OPT_CHECKS 2
#define TW_OPT_TLB    4
#define TW_OPT_SHARE  8         /* blocks of the same guest code share one function */
#define TW_OPT_VERIFY 16        /* translate again at each reuse and compare: a check of the key */

unsigned tci_wasm_threshold;            /* block entries before queueing; 0 = off */
#define TW_BATCH 512                    /* most blocks a module can hold */
unsigned tci_wasm_batch = 32;           /* blocks per module */
unsigned tci_wasm_options = TW_OPT_CHAIN | TW_OPT_CHECKS | TW_OPT_TLB | TW_OPT_SHARE;
static unsigned tw_compiled, tw_rejected, tw_modules, tw_bytes_total;
static uint64_t tw_entries, tw_interp_cold, tw_interp_queued, tw_interp_never;
static double tw_emit_ms, tw_install_ms;
static unsigned tw_shared_n, tw_share_hits, tw_share_probes;   /* the shared-function table, below */
/* The store, below. */
#if defined(__has_include) && __has_include("tci-wasm-build.h")
#include "tci-wasm-build.h"     /* TCI_WASM_BUILD: what the sources of this build hash to */
#else
#define TCI_WASM_BUILD "dev"
#endif
static int tw_store = -1;       /* -1: not looked for yet, 0: none, 1: open */
/*
 * A pack is written once its code is this large. V8 hands the embedder a
 * module's optimized code for caching at once only when 1 MB of it is new;
 * packs of this size reach that during a launch.
 */
unsigned tci_wasm_pack_size = 8u << 20;

/* What the store is keyed on, for an embedder that prepares the store's modules before the first run. */
EMSCRIPTEN_KEEPALIVE const char *uc_tci_wasm_build(void)
{
    return TCI_WASM_BUILD;
}
static unsigned tw_npacks, tw_pack_functions, tw_packs_used, tw_pack_bytes, tw_pack_hits, tw_packs_written,
    tw_functions_written;
static unsigned tw_verified, tw_verify_differ, tw_unverified;
/* Wasm the tier may keep compiled, in bytes (0: no limit). Past it, everything
 * compiled is dropped at the next safe point and hot blocks compile again. */
unsigned tci_wasm_budget = 32u << 20;
static unsigned tw_live_bytes, tw_live_peak, tw_flushes;
static uint32_t tw_epoch;                /* counts the drops; an engine catches up when it next runs */
static unsigned tw_reject_op[256];      /* blocks rejected, by the op that could not be translated */
static TCGOpDef *tw_names;

unsigned uc_tci_wasm_tier(unsigned threshold);
void uc_tci_wasm_options(unsigned options);
void uc_tci_wasm_batch(unsigned blocks);
void uc_tci_wasm_pack(unsigned bytes);
unsigned uc_tci_wasm_memory(unsigned bytes);
void uc_tci_wasm_safepoint(void *uc, int idle);
void uc_tci_wasm_store_restart(void);
void uc_tci_wasm_block_budget(void *uc, int64_t *left);
unsigned uc_tci_wasm_stat(int which);
void uc_tci_wasm_report(void);
void tci_wasm_reset(void);

typedef uint64_t (*tci_wasm_fn)(uint32_t env, uint32_t sp, uint32_t base);

/* Set the threshold (0: off); returns the one it replaces. */
unsigned uc_tci_wasm_tier(unsigned threshold)
{
    unsigned old = tci_wasm_threshold;
    tci_wasm_threshold = threshold;
    return old;
}

void uc_tci_wasm_options(unsigned options)
{
    tci_wasm_options = options;
}

/* The size of the store's packs, from 64 KiB to 64 MiB; set it before the first block is compiled. */
void uc_tci_wasm_pack(unsigned bytes)
{
    tci_wasm_pack_size = bytes < (64u << 10) ? 64u << 10 : bytes > (64u << 20) ? 64u << 20 : bytes;
}

/* Blocks per module, up to 512. */
void uc_tci_wasm_batch(unsigned blocks)
{
    tci_wasm_batch = blocks < 1 ? 1 : blocks > TW_BATCH ? TW_BATCH : blocks;
}

/* Returns the previous budget. */
unsigned uc_tci_wasm_memory(unsigned bytes)
{
    unsigned before = tci_wasm_budget;
    tci_wasm_budget = bytes;
    return before;
}

/* 0 blocks given a function (compiled or shared), 1 blocks rejected, 2 entries from the dispatcher,
 * 3 modules, 4 module bytes, 5 microseconds translating, 6 instantiating. */
unsigned uc_tci_wasm_stat(int which)
{
    switch (which) {
    case 0: return tw_compiled + tw_share_hits;         /* blocks given a function */
    case 1: return tw_rejected;
    case 2: return (unsigned)tw_entries;
    case 3: return tw_modules;
    case 4: return tw_bytes_total;
    case 5: return (unsigned)(tw_emit_ms * 1000);
    case 6: return (unsigned)(tw_install_ms * 1000);
    case 7: return tw_share_hits;                       /* of those, blocks that reused one */
    case 8: return tw_verified;
    case 9: return tw_verify_differ;
    case 10: return tw_flushes;
    case 11: return tw_live_bytes;
    case 12: return tw_pack_hits;
    default: return tw_packs_written;
    }
}

/* What the tier did, on stderr (for measurements). */
void uc_tci_wasm_report(void)
{
    int i;
    fprintf(stderr, "TIER threshold %u options %u: %u functions in %u modules, %u bytes, %u rejected, "
            "%llu entries from the dispatcher, translate %.1f ms, instantiate %.1f ms\n",
            tci_wasm_threshold, tci_wasm_options, tw_compiled, tw_modules, tw_bytes_total, tw_rejected,
            (unsigned long long)tw_entries, tw_emit_ms, tw_install_ms);
    fprintf(stderr, "TIER memory: %u bytes of wasm live (peak %u), budget %u, dropped %u times\n", tw_live_bytes,
            tw_live_peak, tci_wasm_budget, tw_flushes);
    if (tw_store > 0) {
        fprintf(stderr, "TIER store %s: %u packs read with %u functions, %u instantiated (%u bytes), %u blocks "
                "took a function from one; %u packs written with %u functions\n", TCI_WASM_BUILD, tw_npacks,
                tw_pack_functions, tw_packs_used, tw_pack_bytes, tw_pack_hits, tw_packs_written,
                tw_functions_written);
    }
    fprintf(stderr, "TIER sharing: %u functions known, %u blocks reused one (%u probes)\n", tw_shared_n,
            tw_share_hits, tw_share_probes);
    if (tci_wasm_options & TW_OPT_VERIFY) {
        fprintf(stderr, "TIER verify: %u reuses translated again, %u differ; %u not checked\n", tw_verified,
                tw_verify_differ, tw_unverified);
    }
    fprintf(stderr, "TIER interpreted entries: %llu below the threshold, %llu queued, %llu untranslatable\n",
            (unsigned long long)tw_interp_cold, (unsigned long long)tw_interp_queued,
            (unsigned long long)tw_interp_never);
    for (i = 0; i < 256; i++) {
        if (tw_reject_op[i]) {
            fprintf(stderr, "TIER rejected %u blocks at %s\n", tw_reject_op[i],
                    i < NB_OPS && tw_names ? tw_names[i].name : "?");
        }
    }
}

/*
 * Block budgets: an engine whose only block hook subtracts the block's
 * instruction count from *left and stops the run when it is used up
 * registers the counter, and generated code does the subtraction itself,
 * finding the counter through env. The hook stays the slow path (*left <= 0,
 * or no counter). NULL unregisters.
 */
void uc_tci_wasm_block_budget(void *uc, int64_t *left)
{
    ((struct uc_struct *)uc)->cpu->wasm_budget = left;
}

/*
 * Instantiate a module of `count` functions: the bytes given, or pack
 * `pack` of the store (pack >= 0, `len` its size). Its element segment
 * writes the functions into the main table at env.base; `helpers` are the
 * table indices of the helpers it imports, in the order it imports them.
 * Returns 0 on failure.
 */
EM_JS_DEPS(tci_wasm_deps, "$wasmTable,$UTF8ToString");
EM_JS(int, tci_wasm_install, (const uint8_t *bytes, int len, int pack, int base, int count,
                              const uint32_t *helpers, int tbptr), {
    try {
        var module;
        if (pack >= 0) {
            module = Module['tierStore'].module(pack, len);
        } else {
            bytes >>>= 0;               /* a pointer above 2 GiB arrives negative */
            var code = HEAPU8.slice(bytes, bytes + len);
            if (Module['onTierModule']) Module['onTierModule'](code);      /* for inspection */
            module = new WebAssembly.Module(code);
        }
        var h = {}, k = helpers >>> 2, imports = WebAssembly.Module.imports(module);
        for (var i = 0; i < imports.length; i++) {
            if (imports[i].module === 'h') h[imports[i].name] = wasmTable.get(HEAPU32[k++]);
        }
        var konst = function(v) { return new WebAssembly.Global({ value: 'i32', mutable: false }, v); };
        new WebAssembly.Instance(module, { env: { memory: wasmMemory, table: wasmTable, base: konst(base),
            tbptr: konst(tbptr) }, h: h });
        return 1;
    } catch (e) {
        err('tci-wasm: ' + e);
        return 0;
    }
});
/* Grow the main table by `count` slots; returns the first, 0 on failure. */
EM_JS(int, tci_wasm_slots, (int count), {
    try {
        return wasmTable.grow(count);
    } catch (e) {
        err('tci-wasm: ' + e);
        return 0;
    }
});
/* Empty `count` slots from `first`: the modules behind them become garbage. */
EM_JS(void, tci_wasm_release, (int first, int count), {
    for (var i = 0; i < count; i++) wasmTable.set(first + i, null);
});
/* After a drop. Under Node's --expose-gc the modules are collected at once and the effect printed: for measurements. */
EM_JS(void, tci_wasm_dropped, (void), {
    if (typeof globalThis.gc === 'function') {
        var before = process.memoryUsage().rss;
        globalThis.gc();
        err('TIER drop: RSS ' + Math.round(before / 1048576) + ' -> ' +
            Math.round(process.memoryUsage().rss / 1048576) + ' MiB');
    }
});

/*
 * The tier's table slots, in chunks it grew the table by. Functions fill
 * them in order; dropping everything empties them and starts over.
 */
#define TW_CHUNK 4096
static uint32_t *tw_chunks;
static unsigned tw_nchunks, tw_chunk_cur, tw_chunk_used;

/* `count` adjacent slots (count <= TW_CHUNK); 0 if the table cannot grow. */
static uint32_t tw_slots(unsigned count)
{
    uint32_t first;

    if (tw_nchunks && tw_chunk_used + count > TW_CHUNK && tw_chunk_cur + 1 < tw_nchunks) {
        tw_chunk_cur++;
        tw_chunk_used = 0;
    }
    if (!tw_nchunks || tw_chunk_used + count > TW_CHUNK) {
        first = tci_wasm_slots(TW_CHUNK);
        if (!first) {
            return 0;
        }
        tw_chunks = g_realloc(tw_chunks, sizeof(uint32_t) * (tw_nchunks + 1));
        tw_chunks[tw_nchunks] = first;
        tw_chunk_cur = tw_nchunks++;
        tw_chunk_used = 0;
    }
    first = tw_chunks[tw_chunk_cur] + tw_chunk_used;
    tw_chunk_used += count;
    return first;
}

static void tw_slots_release(void)
{
    unsigned i;
    for (i = 0; i <= tw_chunk_cur && i < tw_nchunks; i++) {
        tci_wasm_release(tw_chunks[i], i < tw_chunk_cur ? TW_CHUNK : tw_chunk_used);
    }
    tw_chunk_cur = 0;
    tw_chunk_used = 0;
}

/* ---- per-block state: TranslationBlock.wasm_count and .wasm_fn ---- */

#define TW_QUEUED 0xfffffffeu   /* wasm_count of a block waiting for its batch */
#define TW_NEVER  0xffffffffu   /* not translatable */

/* Distance from a TranslationBlock to its bytecode (tcg_tb_alloc). */
static uintptr_t tw_hdr;

/* env-relative offsets of what generated code reads directly. */
#define TW_ICOUNT_OFS ((int)offsetof(ArchCPU, neg.icount_decr.u32) - (int)offsetof(ArchCPU, env))
#define TW_TLB_OFS(idx) ((int)offsetof(ArchCPU, neg.tlb.f[idx]) - (int)offsetof(ArchCPU, env))
#define TW_UC_OFS ((int)offsetof(ArchCPU, parent_obj.uc) - (int)offsetof(ArchCPU, env))
#define TW_BUDGET_OFS ((int)offsetof(ArchCPU, parent_obj.wasm_budget) - (int)offsetof(ArchCPU, env))

/* ---- wasm encoding ---- */

enum {
    W_unreachable = 0x00, W_block = 0x02, W_loop = 0x03, W_if = 0x04, W_end = 0x0b, W_br = 0x0c,
    W_br_if = 0x0d, W_return = 0x0f, W_call = 0x10, W_call_indirect = 0x11, W_return_call_indirect = 0x13, W_else = 0x05,
    W_global_get = 0x23,
    W_local_get = 0x20, W_local_set = 0x21, W_local_tee = 0x22,
    W_i32_load = 0x28, W_i64_load = 0x29, W_i64_load8_u = 0x31, W_i64_load16_u = 0x33,
    W_i64_load32_s = 0x34, W_i64_load32_u = 0x35, W_i32_store = 0x36, W_i64_store = 0x37,
    W_i64_store8 = 0x3c, W_i64_store16 = 0x3d, W_i64_store32 = 0x3e,
    W_i32_const = 0x41, W_i64_const = 0x42,
    W_i32_eq = 0x46, W_i32_ne = 0x47, W_i32_lt_s = 0x48, W_i32_lt_u = 0x49, W_i32_gt_s = 0x4a,
    W_i32_gt_u = 0x4b, W_i32_le_s = 0x4c, W_i32_le_u = 0x4d, W_i32_ge_s = 0x4e, W_i32_ge_u = 0x4f,
    W_i64_eq = 0x51, W_i64_ne = 0x52, W_i64_lt_s = 0x53, W_i64_lt_u = 0x54, W_i64_gt_s = 0x55,
    W_i64_gt_u = 0x56, W_i64_le_s = 0x57, W_i64_le_u = 0x58, W_i64_ge_s = 0x59, W_i64_ge_u = 0x5a,
    W_i32_add = 0x6a, W_i32_sub = 0x6b, W_i32_mul = 0x6c, W_i32_div_s = 0x6d, W_i32_div_u = 0x6e,
    W_i32_rem_s = 0x6f, W_i32_rem_u = 0x70, W_i32_and = 0x71, W_i32_or = 0x72, W_i32_xor = 0x73,
    W_i32_shl = 0x74, W_i32_shr_s = 0x75, W_i32_shr_u = 0x76, W_i32_rotl = 0x77, W_i32_rotr = 0x78,
    W_i64_add = 0x7c, W_i64_sub = 0x7d, W_i64_mul = 0x7e, W_i64_and = 0x83, W_i64_or = 0x84,
    W_i64_xor = 0x85, W_i64_shl = 0x86, W_i64_shr_s = 0x87, W_i64_shr_u = 0x88, W_i64_rotl = 0x89,
    W_i64_rotr = 0x8a,
    W_i32_wrap_i64 = 0xa7, W_i64_extend_i32_s = 0xac, W_i64_extend_i32_u = 0xad,
    W_i32_extend8_s = 0xc0, W_i32_extend16_s = 0xc1, W_i64_extend8_s = 0xc2, W_i64_extend16_s = 0xc3,
    W_i64_extend32_s = 0xc4,
    W_void = 0x40, W_i32 = 0x7f, W_i64 = 0x7e,
};

/* Function types of the module. */
enum { TY_F, TY_HELPER, TY_LD, TY_ST32, TY_ST64 };
/* Locals: env, sp, base (parameters), the 16 TCG registers, then scratch. */
#define L_ENV 0
#define L_SP 1
#define L_BASE 2
#define L_REG(r) (3 + (r))
#define L_T64 19
#define L_T32 20
#define L_T32B 21

#define TW_MAX_DEAD 8
/*
 * The helpers a module calls are its imports, by name: a module holds no
 * table index and no address of the build that made it. A call names the
 * import's position, which is its function index.
 */
#define TW_MAX_IMPORTS 512
typedef struct {
    uintptr_t fn[TW_MAX_IMPORTS];
    const char *name[TW_MAX_IMPORTS];
    uint8_t type[TW_MAX_IMPORTS];
    unsigned n;
} TwImports;
typedef struct {
    uint8_t *buf;
    size_t pos, cap;
    bool ok;                    /* false: unsupported bytecode or no room */
    TwImports *imp;             /* of the module the function is for */
    /* The block being translated, and its engine. */
    uint8_t *start;
    struct uc_struct *uc;
    /* Calls a helper with a host pointer that generated code cannot find
     * through env: the function is this engine's alone. */
    bool private;
    /* Registers holding a known constant at this point (set by movi). */
    uint32_t known;
    uint64_t kval[TCG_TARGET_NB_REGS];
    /* movi ops that load the engine pointer for a helper call: not emitted,
     * the call gets the pointer from env (tw_call_special). */
    uint8_t *dead[TW_MAX_DEAD];
    unsigned ndead;
} Tw;

static void tw8(Tw *w, uint8_t b)
{
    if (w->pos < w->cap) {
        w->buf[w->pos++] = b;
    } else {
        w->ok = false;
    }
}
static void tw_uleb(Tw *w, uint64_t v)
{
    do {
        uint8_t b = v & 0x7f;
        v >>= 7;
        tw8(w, b | (v ? 0x80 : 0));
    } while (v);
}
static void tw_sleb(Tw *w, int64_t v)
{
    for (;;) {
        uint8_t b = v & 0x7f;
        v >>= 7;
        if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40))) {
            tw8(w, b);
            return;
        }
        tw8(w, b | 0x80);
    }
}
static void tw_bytes(Tw *w, const uint8_t *p, size_t n)
{
    while (n--) {
        tw8(w, *p++);
    }
}
static void tw_k32(Tw *w, uint32_t v) { tw8(w, W_i32_const); tw_sleb(w, (int32_t)v); }
static void tw_k64(Tw *w, uint64_t v) { tw8(w, W_i64_const); tw_sleb(w, (int64_t)v); }
static void tw_get(Tw *w, unsigned l) { tw8(w, W_local_get); tw_uleb(w, l); }
static void tw_set(Tw *w, unsigned l) { tw8(w, W_local_set); tw_uleb(w, l); }
static void tw_tee(Tw *w, unsigned l) { tw8(w, W_local_tee); tw_uleb(w, l); }
static void tw_mem_ofs(Tw *w, uint8_t op, unsigned align, uint32_t ofs) { tw8(w, op); tw_uleb(w, align); tw_uleb(w, ofs); }
static void tw_mem(Tw *w, uint8_t op, unsigned align) { tw_mem_ofs(w, op, align, 0); }
/* Push a bytecode address of the block: base + offset, never an absolute constant. */
static void tw_base(Tw *w, uintptr_t addr)
{
    tw_get(w, L_BASE);
    if (addr != (uintptr_t)w->start) {
        tw_k32(w, addr - (uintptr_t)w->start);
        tw8(w, W_i32_add);
    }
}
/* The entry of tcg.c's helper table (TCGHelperInfo, private to it). */
typedef struct {
    void *func;
    const char *name;
} TwHelperInfo;

static const struct {
    const char *name;
    uint8_t type;
} tw_mmu_names[] = {
    { "mmu_ldub", TY_LD }, { "mmu_lduw", TY_LD }, { "mmu_ldul", TY_LD }, { "mmu_ldq", TY_LD },
    { "mmu_stb", TY_ST32 }, { "mmu_stw", TY_ST32 }, { "mmu_stl", TY_ST32 }, { "mmu_stq", TY_ST64 },
};
static uintptr_t tw_mmu_fn(unsigned i)
{
    switch (i) {
    case 0: return (uintptr_t)helper_ret_ldub_mmu;
    case 1: return (uintptr_t)helper_le_lduw_mmu;
    case 2: return (uintptr_t)helper_le_ldul_mmu;
    case 3: return (uintptr_t)helper_le_ldq_mmu;
    case 4: return (uintptr_t)helper_ret_stb_mmu;
    case 5: return (uintptr_t)helper_le_stw_mmu;
    case 6: return (uintptr_t)helper_le_stl_mmu;
    default: return (uintptr_t)helper_le_stq_mmu;
    }
}

/* The name a module imports a helper by; NULL if it has none. */
static const char *tw_helper_name(struct uc_struct *uc, uintptr_t fn)
{
    TwHelperInfo *info;
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(tw_mmu_names); i++) {
        if (tw_mmu_fn(i) == fn) {
            return tw_mmu_names[i].name;
        }
    }
    info = g_hash_table_lookup(uc->tcg_ctx->helper_table, (gpointer)fn);
    return info ? info->name : NULL;
}

static void tw_call(Tw *w, unsigned type, uintptr_t fn)
{
    TwImports *m = w->imp;
    unsigned i;

    for (i = 0; i < m->n && m->fn[i] != fn; i++) {
    }
    if (i == m->n) {
        const char *name = tw_helper_name(w->uc, fn);
        if (!name || m->n == TW_MAX_IMPORTS) {
            w->ok = false;
            return;
        }
        m->fn[i] = fn;
        m->name[i] = name;
        m->type[i] = type;
        m->n++;
    }
    tw8(w, W_call);
    tw_uleb(w, i);
}

/* ---- bytecode operands (the readers of tci.c, at translation time) ---- */

static bool tw_reg_ok(Tw *w, unsigned r)
{
    if (r >= TCG_TARGET_NB_REGS) {
        w->ok = false;
        return false;
    }
    return true;
}
/* Push a register operand as i64 / as its low 32 bits. */
static void tw_r64(Tw *w, uint8_t **p)
{
    unsigned r = *(*p)++;
    if (tw_reg_ok(w, r)) {
        tw_get(w, L_REG(r));
    }
}
static void tw_r32(Tw *w, uint8_t **p)
{
    tw_r64(w, p);
    tw8(w, W_i32_wrap_i64);
}
/* Register or constant. */
static void tw_ri64(Tw *w, uint8_t **p)
{
    if (**p == TCG_CONST) {
        ++*p;
        tw_k64(w, tci_read_i64(p));
    } else {
        tw_r64(w, p);
    }
}
static void tw_ri32(Tw *w, uint8_t **p)
{
    if (**p == TCG_CONST) {
        ++*p;
        tw_k32(w, tci_read_i32(p));
    } else {
        tw_r32(w, p);
    }
}
/* Pop into a register: an i64, or an i32 zero-extended (as tci_write_reg32 does). */
static void tw_w64(Tw *w, unsigned r)
{
    if (tw_reg_ok(w, r)) {
        tw_set(w, L_REG(r));
        w->known &= ~(1u << r);
    }
}
static void tw_const(Tw *w, unsigned r, uint64_t v)
{
    if (r < TCG_TARGET_NB_REGS) {
        w->known |= 1u << r;
        w->kval[r] = v;
    }
}
static void tw_w32(Tw *w, unsigned r) { tw8(w, W_i64_extend_i32_u); tw_w64(w, r); }

/*
 * Push the base of a host load or store and return the offset to give the
 * memory instruction. env and the spill frame, nearly every base there is,
 * are the function's own parameters.
 */
static uint32_t tw_host_addr(Tw *w, uint8_t **p)
{
    unsigned r = *(*p)++;
    int32_t ofs = tci_read_s32(p);

    if (r == TCG_AREG0) {
        tw_get(w, L_ENV);
    } else if (r == TCG_REG_CALL_STACK) {
        tw_get(w, L_SP);
    } else if (tw_reg_ok(w, r)) {
        tw_get(w, L_REG(r));
        tw8(w, W_i32_wrap_i64);
    }
    if (ofs >= 0) {
        return ofs;
    }
    tw_k32(w, ofs);
    tw8(w, W_i32_add);
    return 0;
}

static uint8_t tw_cond(Tw *w, TCGCond c, bool is64)
{
    static const uint8_t op32[16] = {
        [TCG_COND_EQ] = W_i32_eq, [TCG_COND_NE] = W_i32_ne, [TCG_COND_LT] = W_i32_lt_s,
        [TCG_COND_GE] = W_i32_ge_s, [TCG_COND_LE] = W_i32_le_s, [TCG_COND_GT] = W_i32_gt_s,
        [TCG_COND_LTU] = W_i32_lt_u, [TCG_COND_GEU] = W_i32_ge_u, [TCG_COND_LEU] = W_i32_le_u,
        [TCG_COND_GTU] = W_i32_gt_u,
    };
    uint8_t op = (unsigned)c < 16 ? op32[c] : 0;
    if (!op) {
        w->ok = false;
        return W_unreachable;
    }
    return is64 ? op + (W_i64_eq - W_i32_eq) : op;
}

/* Labels of a block: bytecode addresses that br and brcond jump to, ascending. */
#define TW_MAX_LABELS 64
typedef struct {
    uintptr_t at[TW_MAX_LABELS];
    int n;
    int closed;                 /* labels already passed while emitting */
} TwLabels;

static void tw_label_add(Tw *w, TwLabels *ls, uintptr_t at)
{
    int i, j;
    for (i = 0; i < ls->n && ls->at[i] < at; i++) {
    }
    if (i < ls->n && ls->at[i] == at) {
        return;
    }
    if (ls->n == TW_MAX_LABELS) {
        w->ok = false;
        return;
    }
    for (j = ls->n++; j > i; j--) {
        ls->at[j] = ls->at[j - 1];
    }
    ls->at[i] = at;
}
/* Branch (br or br_if) from top-level code to a label that is still ahead. */
static void tw_br_label(Tw *w, TwLabels *ls, uint8_t op, uintptr_t at)
{
    int i;
    for (i = ls->closed; i < ls->n; i++) {
        if (ls->at[i] == at) {
            tw8(w, op);
            tw_uleb(w, i - ls->closed);
            return;
        }
    }
    w->ok = false;              /* a backward branch inside a block: not compiled */
}

/* ---- one block ---- */

static void tw_op_3_32(Tw *w, uint8_t **p, uint8_t op)
{
    unsigned r = *(*p)++;
    tw_ri32(w, p);
    tw_ri32(w, p);
    tw8(w, op);
    tw_w32(w, r);
}
static void tw_op_3_64(Tw *w, uint8_t **p, uint8_t op)
{
    unsigned r = *(*p)++;
    tw_ri64(w, p);
    tw_ri64(w, p);
    tw8(w, op);
    tw_w64(w, r);
}

/*
 * The softmmu fast path, as the native back ends emit it: push whether the
 * TLB entry of the address in register `addr` allows the whole access, and
 * leave the entry's address in L_T32. False for the last byte on another
 * page, a flagged entry (MMIO, not dirty, invalid) or a miss.
 */
static bool tw_tlb_hit(Tw *w, unsigned addr, TCGMemOpIdx oi, bool is_write)
{
    MemOp op = get_memop(oi);
    unsigned size = 1u << (op & MO_SIZE);
    int fast = TW_TLB_OFS(get_mmuidx(oi));

    if (!(tci_wasm_options & TW_OPT_TLB) || get_alignment_bits(op) != 0 ||
        tcg_uc_has_hookmem(w->uc->tcg_ctx)) {
        return false;
    }
    tw_get(w, L_REG(addr));
    tw_k64(w, TARGET_PAGE_BITS - CPU_TLB_ENTRY_BITS);
    tw8(w, W_i64_shr_u);
    tw8(w, W_i32_wrap_i64);
    tw_get(w, L_ENV);
    tw_k32(w, fast + (int)offsetof(CPUTLBDescFast, mask));
    tw8(w, W_i32_add);
    tw_mem(w, W_i32_load, 2);
    tw8(w, W_i32_and);
    tw_get(w, L_ENV);
    tw_k32(w, fast + (int)offsetof(CPUTLBDescFast, table));
    tw8(w, W_i32_add);
    tw_mem(w, W_i32_load, 2);
    tw8(w, W_i32_add);
    tw_tee(w, L_T32);
    tw_mem_ofs(w, W_i64_load, 3, is_write ? offsetof(CPUTLBEntry, addr_write) : offsetof(CPUTLBEntry, addr_read));
    tw_get(w, L_REG(addr));
    if (size > 1) {
        tw_k64(w, size - 1);
        tw8(w, W_i64_add);
    }
    tw_k64(w, (uint64_t)TARGET_PAGE_MASK);
    tw8(w, W_i64_and);
    tw8(w, W_i64_eq);
    return true;
}
/* Push the host address of the access: the entry's addend + the guest address. */
static void tw_tlb_host(Tw *w, unsigned addr)
{
    tw_get(w, L_T32);
    tw_mem_ofs(w, W_i32_load, 2, offsetof(CPUTLBEntry, addend));
    tw_get(w, L_REG(addr));
    tw8(w, W_i32_wrap_i64);
    tw8(w, W_i32_add);
}

static void tw_qemu_ld(Tw *w, uint8_t **p, bool is64)
{
    unsigned r = *(*p)++;
    unsigned addr = *(*p)++;
    TCGMemOpIdx oi = tci_read_i(p);
    MemOp op = get_memop(oi) & (MO_BSWAP | MO_SSIZE);
    uintptr_t fn;
    uint8_t ext = 0;
    bool inline_tlb;

    switch (op) {
    case MO_UB:   fn = (uintptr_t)helper_ret_ldub_mmu; break;
    case MO_SB:   fn = (uintptr_t)helper_ret_ldub_mmu; ext = W_i64_extend8_s; break;
    case MO_LEUW: fn = (uintptr_t)helper_le_lduw_mmu; break;
    case MO_LESW: fn = (uintptr_t)helper_le_lduw_mmu; ext = W_i64_extend16_s; break;
    case MO_LEUL: fn = (uintptr_t)helper_le_ldul_mmu; break;
    case MO_LESL: fn = (uintptr_t)helper_le_ldul_mmu; ext = W_i64_extend32_s; break;
    case MO_LEQ:  fn = (uintptr_t)helper_le_ldq_mmu; break;
    default:
        w->ok = false;
        return;
    }
    if (!tw_reg_ok(w, addr) || (!is64 && (op == MO_LESL || op == MO_LEQ))) {
        w->ok = false;
        return;
    }
    inline_tlb = tw_tlb_hit(w, addr, oi, false);
    if (inline_tlb) {
        static const uint8_t load[4] = { W_i64_load8_u, W_i64_load16_u, W_i64_load32_u, W_i64_load };
        tw8(w, W_if);
        tw8(w, W_i64);
        tw_tlb_host(w, addr);
        tw_mem(w, load[op & MO_SIZE], 0);
        tw8(w, W_else);
    }
    tw_get(w, L_ENV);
    tw_get(w, L_REG(addr));
    tw_k32(w, oi);
    tw_base(w, (uintptr_t)*p);          /* the interpreter's return address for this op */
    tw_call(w, TY_LD, fn);
    if (inline_tlb) {
        tw8(w, W_end);
    }
    if (ext) {
        tw8(w, ext);
    }
    if (!is64) {                        /* a 32-bit result: the high half is zero */
        tw8(w, W_i32_wrap_i64);
        tw8(w, W_i64_extend_i32_u);
    }
    tw_w64(w, r);
}

static void tw_qemu_st(Tw *w, uint8_t **p, bool is64)
{
    unsigned val = *(*p)++;
    unsigned addr = *(*p)++;
    TCGMemOpIdx oi = tci_read_i(p);
    MemOp op = get_memop(oi) & (MO_BSWAP | MO_SIZE);
    bool inline_tlb;

    if (!tw_reg_ok(w, val) || !tw_reg_ok(w, addr) || (!is64 && op == MO_LEQ) ||
        (op != MO_UB && op != MO_LEUW && op != MO_LEUL && op != MO_LEQ)) {
        w->ok = false;
        return;
    }
    inline_tlb = tw_tlb_hit(w, addr, oi, true);
    if (inline_tlb) {
        static const uint8_t store[4] = { W_i64_store8, W_i64_store16, W_i64_store32, W_i64_store };
        tw8(w, W_if);
        tw8(w, W_void);
        tw_tlb_host(w, addr);
        tw_get(w, L_REG(val));
        tw_mem(w, store[op & MO_SIZE], 0);
        tw8(w, W_else);
    }
    tw_get(w, L_ENV);
    tw_get(w, L_REG(addr));
    tw_get(w, L_REG(val));
    if (op != MO_LEQ) {
        tw8(w, W_i32_wrap_i64);
        if (op != MO_LEUL) {            /* uint8_t and uint16_t arguments arrive zero-extended */
            tw_k32(w, op == MO_UB ? 0xff : 0xffff);
            tw8(w, W_i32_and);
        }
    }
    tw_k32(w, oi);
    tw_base(w, (uintptr_t)*p);          /* the interpreter's return address for this op */
    tw_call(w, op == MO_LEQ ? TY_ST64 : TY_ST32,
            op == MO_UB ? (uintptr_t)helper_ret_stb_mmu : op == MO_LEUW ? (uintptr_t)helper_le_stw_mmu :
            op == MO_LEUL ? (uintptr_t)helper_le_stl_mmu : (uintptr_t)helper_le_stq_mmu);
    if (inline_tlb) {
        tw8(w, W_end);
    }
}

/* Leave for the block whose bytecode address is in L_T32: its function if it has one, else the dispatcher. */
static void tw_goto(Tw *w)
{
    if (tci_wasm_options & TW_OPT_CHAIN) {
        tw_get(w, L_T32);
        tw_k32(w, (uint32_t)(offsetof(TranslationBlock, wasm_fn) - tw_hdr));
        tw8(w, W_i32_add);
        tw_mem(w, W_i32_load, 2);
        tw_tee(w, L_T32B);
        tw8(w, W_if);
        tw8(w, W_void);
        tw_get(w, L_ENV);
        tw_get(w, L_SP);
        tw_get(w, L_T32);
        tw_get(w, L_T32B);
        tw8(w, W_return_call_indirect);
        tw_uleb(w, TY_F);
        tw_uleb(w, 0);
        tw8(w, W_end);
    }
    tw_get(w, L_T32);
    tw8(w, W_i64_extend_i32_u);
    tw_k64(w, 1ull << 32);
    tw8(w, W_i64_or);
    tw8(w, W_return);
}

/* Call a helper through its adapter: GETPC() is this op, as tcg_qemu_tb_exec sets it. */
static void tw_call_helper(Tw *w, uintptr_t fn, uint8_t *op_start)
{
    tw8(w, W_global_get);               /* env.tbptr: &tci_tb_ptr */
    tw_uleb(w, 1);
    tw_base(w, (uintptr_t)op_start);
    tw_mem(w, W_i32_store, 2);
    tw_get(w, L_REG(TCG_REG_R0));
    tw_get(w, L_REG(TCG_REG_R1));
    tw_get(w, L_REG(TCG_REG_R2));
    tw_get(w, L_REG(TCG_REG_R3));
    tw_get(w, L_REG(TCG_REG_R5));
    tw_get(w, L_REG(TCG_REG_R6));
    tw_call(w, TY_HELPER, fn);
    tw_set(w, L_REG(TCG_REG_R0));
}

/* Set a register to this engine's uc, read through env: the bytecode's constant is one engine's. */
static void tw_uc(Tw *w, unsigned r)
{
    tw_get(w, L_ENV);
    tw_k32(w, TW_UC_OFS);
    tw8(w, W_i32_add);
    tw_mem(w, W_i32_load, 2);
    tw8(w, W_i64_extend_i32_u);
    tw_set(w, L_REG(r));
}

/*
 * Calls of the helpers that take the engine (uc) get it from env, so the
 * function serves any engine. The two that every block makes at its head
 * are also tested inline, with the call as the slow path.
 */
static bool tw_call_special(Tw *w, uintptr_t fn, uint8_t *op_start)
{
    bool k0 = w->known & (1u << TCG_REG_R0), k1 = w->known & (1u << TCG_REG_R1);
    bool inl = tci_wasm_options & TW_OPT_CHECKS;

    if (fn == TW_ADAPTER(check_exit_request)) {
        if (inl && k1 && (uint32_t)w->kval[TCG_REG_R1] == 0) {
            /* cpu_loop_exit_requested(): (int32_t)icount_decr.u32 < 0 */
            tw_get(w, L_ENV);
            tw_k32(w, TW_ICOUNT_OFS);
            tw8(w, W_i32_add);
            tw_mem(w, W_i32_load, 2);
            tw_k32(w, 0);
            tw8(w, W_i32_lt_s);
            tw8(w, W_if);
            tw8(w, W_void);
            tw_uc(w, TCG_REG_R0);
            tw_call_helper(w, fn, op_start);
            tw8(w, W_end);
        } else {
            tw_uc(w, TCG_REG_R0);
            tw_call_helper(w, fn, op_start);
        }
        return true;
    }
    if (fn == TW_ADAPTER(uc_tracecode)) {
        if (inl && k0 && k1 && (uint32_t)w->kval[TCG_REG_R1] == UC_HOOK_BLOCK_IDX &&
            w->uc->hooks_count[UC_HOOK_BLOCK_IDX] == 1 && w->uc->cpu->wasm_budget) {
            /* left = cpu->wasm_budget; if (!left || *left <= 0) hook(); else *left -= instructions; */
            tw_get(w, L_ENV);
            tw_k32(w, TW_BUDGET_OFS);
            tw8(w, W_i32_add);
            tw_mem(w, W_i32_load, 2);
            tw_tee(w, L_T32);
            tw8(w, W_if);
            tw8(w, W_i64);
            tw_get(w, L_T32);
            tw_mem(w, W_i64_load, 3);
            tw8(w, W_else);
            tw_k64(w, 0);
            tw8(w, W_end);
            tw_tee(w, L_T64);
            tw_k64(w, 0);
            tw8(w, W_i64_le_s);
            tw8(w, W_if);
            tw8(w, W_void);
            tw_uc(w, TCG_REG_R2);
            tw_call_helper(w, fn, op_start);
            tw8(w, W_else);
            tw_get(w, L_T32);
            tw_get(w, L_T64);
            tw_k64(w, (uint32_t)w->kval[TCG_REG_R0]);
            tw8(w, W_i64_sub);
            tw_mem(w, W_i64_store, 3);
            tw8(w, W_end);
        } else {
            tw_uc(w, TCG_REG_R2);
            tw_call_helper(w, fn, op_start);
        }
        return true;
    }
    if (fn == TW_ADAPTER(uc_traceopcode)) {
        w->private = true;              /* passes a hook pointer too */
    }
    return false;
}

static bool tw_dead(Tw *w, uint8_t *op)
{
    unsigned i;
    for (i = 0; i < w->ndead; i++) {
        if (w->dead[i] == op) {
            return true;
        }
    }
    return false;
}

/* Which argument register of a helper holds the engine pointer; -1 if none. */
static int tw_uc_arg(uintptr_t fn)
{
    return fn == TW_ADAPTER(check_exit_request) ? TCG_REG_R0 : fn == TW_ADAPTER(uc_tracecode) ? TCG_REG_R2 : -1;
}

/*
 * Translate the bytecode [start, end) into a function body. `scan` only
 * collects the labels and the movi ops that are not to be emitted.
 */
static void tw_block(Tw *w, uint8_t *start, uint8_t *end, TwLabels *ls, bool scan)
{
    uint8_t *p = start;
    uint8_t *movi[TCG_TARGET_NB_REGS] = { NULL };       /* scan: by register, in the movi ops just before */
    int i;

    if (!scan) {
        tw8(w, W_loop);
        tw8(w, W_void);
        for (i = 0; i < ls->n; i++) {
            tw8(w, W_block);
            tw8(w, W_void);
        }
    }
    while (p < end && w->ok) {
        uint8_t *op_start = p;
        TCGOpcode opc = p[0];
        uint8_t *op_end = p + p[1];
        unsigned r;
        uintptr_t label, slot;
        TCGCond cond;
        uint8_t shift, len;

        if (p[1] < 2 || op_end > end) {
            w->ok = false;
            break;
        }
        p += 2;
        if (scan) {
            /* Only the branches matter: their label is the last operand. */
            if (opc == INDEX_op_br || opc == INDEX_op_brcond_i32 || opc == INDEX_op_brcond_i64) {
                label = *(tcg_target_ulong *)(op_end - sizeof(tcg_target_ulong));
                if (label <= (uintptr_t)op_start || label >= (uintptr_t)end) {
                    w->ok = false;      /* backward or outside: not compiled */
                }
                tw_label_add(w, ls, label);
            }
            /*
             * The engine pointer a helper takes is loaded by a movi among
             * those that set up its arguments: one engine's constant. The
             * call replaces it, so that movi is left out.
             */
            for (i = 0; i < ls->n; i++) {
                if (ls->at[i] == (uintptr_t)op_start) {
                    memset(movi, 0, sizeof(movi));          /* a join */
                }
            }
            if ((opc == INDEX_op_movi_i64 || opc == INDEX_op_movi_i32) && *p < TCG_TARGET_NB_REGS) {
                movi[*p] = op_start;
            } else {
                if (opc == INDEX_op_call && *p == TCG_CONST) {
                    uint8_t *q = p + 1;
                    int arg = tw_uc_arg(tci_read_i(&q));
                    if (arg >= 0 && movi[arg] && w->ndead < TW_MAX_DEAD) {
                        w->dead[w->ndead++] = movi[arg];
                    }
                }
                memset(movi, 0, sizeof(movi));
            }
            p = op_end;
            continue;
        }
        while (ls->closed < ls->n && ls->at[ls->closed] <= (uintptr_t)op_start) {
            if (ls->at[ls->closed] != (uintptr_t)op_start) {
                w->ok = false;          /* a label inside an op */
            }
            tw8(w, W_end);
            ls->closed++;
            w->known = 0;               /* a join: nothing is known */
        }

        switch (opc) {
        case INDEX_op_call:
            if (*p++ != TCG_CONST) {
                w->ok = false;
                break;
            }
            label = tci_read_i(&p);
            if (!tw_call_special(w, label, op_start)) {
                tw_call_helper(w, label, op_start);
            }
            w->known = 0;
            break;
        case INDEX_op_br:
            label = tci_read_label(&p);
            tw_br_label(w, ls, W_br, label);
            break;
        case INDEX_op_brcond_i32:
            tw_r32(w, &p);
            tw_ri32(w, &p);
            cond = *p++;
            label = tci_read_label(&p);
            tw8(w, tw_cond(w, cond, false));
            tw_br_label(w, ls, W_br_if, label);
            break;
        case INDEX_op_brcond_i64:
            tw_r64(w, &p);
            tw_ri64(w, &p);
            cond = *p++;
            label = tci_read_label(&p);
            tw8(w, tw_cond(w, cond, true));
            tw_br_label(w, ls, W_br_if, label);
            break;
        case INDEX_op_setcond_i32:
            r = *p++;
            tw_r32(w, &p);
            tw_ri32(w, &p);
            tw8(w, tw_cond(w, *p++, false));
            tw_w32(w, r);
            break;
        case INDEX_op_setcond_i64:
            r = *p++;
            tw_r64(w, &p);
            tw_ri64(w, &p);
            tw8(w, tw_cond(w, *p++, true));
            tw_w32(w, r);
            break;

        case INDEX_op_mov_i32:
            r = *p++;
            tw_r32(w, &p);
            tw_w32(w, r);
            break;
        case INDEX_op_movi_i32:
            r = *p++;
            label = tci_read_i32(&p);
            if (!tw_dead(w, op_start)) {
                tw_k64(w, label);
                tw_w64(w, r);
            }
            tw_const(w, r, label);
            break;
        case INDEX_op_mov_i64:
            r = *p++;
            tw_r64(w, &p);
            tw_w64(w, r);
            break;
        case INDEX_op_movi_i64: {
            uint64_t v;
            r = *p++;
            v = tci_read_i64(&p);
            if (!tw_dead(w, op_start)) {
                tw_k64(w, v);
                tw_w64(w, r);
            }
            tw_const(w, r, v);
            break;
        }

        /* Host loads and stores (env, the spill frame). */
        case INDEX_op_ld8u_i32:
        case INDEX_op_ld8u_i64:
            r = *p++;
            tw_mem_ofs(w, W_i64_load8_u, 0, tw_host_addr(w, &p));
            tw_w64(w, r);
            break;
        case INDEX_op_ld16u_i64:
            r = *p++;
            tw_mem_ofs(w, W_i64_load16_u, 0, tw_host_addr(w, &p));
            tw_w64(w, r);
            break;
        case INDEX_op_ld_i32:
        case INDEX_op_ld32u_i64:
            r = *p++;
            tw_mem_ofs(w, W_i64_load32_u, 0, tw_host_addr(w, &p));
            tw_w64(w, r);
            break;
        case INDEX_op_ld32s_i64:
            r = *p++;
            tw_mem_ofs(w, W_i64_load32_s, 0, tw_host_addr(w, &p));
            tw_w64(w, r);
            break;
        case INDEX_op_ld_i64:
            r = *p++;
            tw_mem_ofs(w, W_i64_load, 0, tw_host_addr(w, &p));
            tw_w64(w, r);
            break;
        case INDEX_op_st8_i32:
        case INDEX_op_st8_i64:
        case INDEX_op_st16_i32:
        case INDEX_op_st16_i64:
        case INDEX_op_st_i32:
        case INDEX_op_st32_i64:
        case INDEX_op_st_i64:
            r = *p++;
            if (!tw_reg_ok(w, r)) {
                break;
            }
            slot = tw_host_addr(w, &p);
            tw_get(w, L_REG(r));
            tw_mem_ofs(w, opc == INDEX_op_st_i64 ? W_i64_store :
                          opc == INDEX_op_st_i32 || opc == INDEX_op_st32_i64 ? W_i64_store32 :
                          opc == INDEX_op_st8_i32 || opc == INDEX_op_st8_i64 ? W_i64_store8 : W_i64_store16, 0, slot);
            break;

        case INDEX_op_add_i32: tw_op_3_32(w, &p, W_i32_add); break;
        case INDEX_op_sub_i32: tw_op_3_32(w, &p, W_i32_sub); break;
        case INDEX_op_mul_i32: tw_op_3_32(w, &p, W_i32_mul); break;
        case INDEX_op_div_i32: tw_op_3_32(w, &p, W_i32_div_s); break;
        case INDEX_op_divu_i32: tw_op_3_32(w, &p, W_i32_div_u); break;
        case INDEX_op_rem_i32: tw_op_3_32(w, &p, W_i32_rem_s); break;
        case INDEX_op_remu_i32: tw_op_3_32(w, &p, W_i32_rem_u); break;
        case INDEX_op_and_i32: tw_op_3_32(w, &p, W_i32_and); break;
        case INDEX_op_or_i32: tw_op_3_32(w, &p, W_i32_or); break;
        case INDEX_op_xor_i32: tw_op_3_32(w, &p, W_i32_xor); break;
        case INDEX_op_shl_i32: tw_op_3_32(w, &p, W_i32_shl); break;
        case INDEX_op_shr_i32: tw_op_3_32(w, &p, W_i32_shr_u); break;
        case INDEX_op_sar_i32: tw_op_3_32(w, &p, W_i32_shr_s); break;
        case INDEX_op_rotl_i32: tw_op_3_32(w, &p, W_i32_rotl); break;
        case INDEX_op_rotr_i32: tw_op_3_32(w, &p, W_i32_rotr); break;
        case INDEX_op_add_i64: tw_op_3_64(w, &p, W_i64_add); break;
        case INDEX_op_sub_i64: tw_op_3_64(w, &p, W_i64_sub); break;
        case INDEX_op_mul_i64: tw_op_3_64(w, &p, W_i64_mul); break;
        case INDEX_op_and_i64: tw_op_3_64(w, &p, W_i64_and); break;
        case INDEX_op_or_i64: tw_op_3_64(w, &p, W_i64_or); break;
        case INDEX_op_xor_i64: tw_op_3_64(w, &p, W_i64_xor); break;
        case INDEX_op_shl_i64: tw_op_3_64(w, &p, W_i64_shl); break;
        case INDEX_op_shr_i64: tw_op_3_64(w, &p, W_i64_shr_u); break;
        case INDEX_op_sar_i64: tw_op_3_64(w, &p, W_i64_shr_s); break;
        case INDEX_op_rotl_i64: tw_op_3_64(w, &p, W_i64_rotl); break;
        case INDEX_op_rotr_i64: tw_op_3_64(w, &p, W_i64_rotr); break;

        case INDEX_op_deposit_i32:
        case INDEX_op_deposit_i64: {
            /* (a & ~mask) | ((b << shift) & mask) */
            unsigned a, b;
            uint64_t mask;
            r = *p++;
            a = *p++;
            b = *p++;
            shift = *p++;
            len = *p++;
            if (!tw_reg_ok(w, a) || !tw_reg_ok(w, b)) {
                break;
            }
            mask = (len >= 64 ? ~0ull : (1ull << len) - 1) << shift;
            if (opc == INDEX_op_deposit_i32) {
                mask = (uint32_t)mask;
            }
            tw_get(w, L_REG(a));
            tw_k64(w, ~mask);
            tw8(w, W_i64_and);
            tw_get(w, L_REG(b));
            tw_k64(w, shift);
            tw8(w, W_i64_shl);
            tw_k64(w, mask);
            tw8(w, W_i64_and);
            tw8(w, W_i64_or);
            if (opc == INDEX_op_deposit_i32) {
                tw8(w, W_i32_wrap_i64);
                tw8(w, W_i64_extend_i32_u);
            }
            tw_w64(w, r);
            break;
        }

        case INDEX_op_ext8s_i32:
            r = *p++; tw_r32(w, &p); tw8(w, W_i32_extend8_s); tw_w32(w, r);
            break;
        case INDEX_op_ext16s_i32:
            r = *p++; tw_r32(w, &p); tw8(w, W_i32_extend16_s); tw_w32(w, r);
            break;
        case INDEX_op_ext8u_i32:
        case INDEX_op_ext8u_i64:
            r = *p++; tw_r64(w, &p); tw_k64(w, 0xff); tw8(w, W_i64_and); tw_w64(w, r);
            break;
        case INDEX_op_ext16u_i32:
        case INDEX_op_ext16u_i64:
            r = *p++; tw_r64(w, &p); tw_k64(w, 0xffff); tw8(w, W_i64_and); tw_w64(w, r);
            break;
        case INDEX_op_ext8s_i64:
            r = *p++; tw_r64(w, &p); tw8(w, W_i64_extend8_s); tw_w64(w, r);
            break;
        case INDEX_op_ext16s_i64:
            r = *p++; tw_r64(w, &p); tw8(w, W_i64_extend16_s); tw_w64(w, r);
            break;
        case INDEX_op_ext32s_i64:
        case INDEX_op_ext_i32_i64:
            r = *p++; tw_r64(w, &p); tw8(w, W_i64_extend32_s); tw_w64(w, r);
            break;
        case INDEX_op_ext32u_i64:
        case INDEX_op_extu_i32_i64:
            r = *p++; tw_r32(w, &p); tw_w32(w, r);
            break;
        case INDEX_op_not_i32:
            r = *p++; tw_r32(w, &p); tw_k32(w, ~0u); tw8(w, W_i32_xor); tw_w32(w, r);
            break;
        case INDEX_op_neg_i32:
            r = *p++; tw_k32(w, 0); tw_r32(w, &p); tw8(w, W_i32_sub); tw_w32(w, r);
            break;
        case INDEX_op_not_i64:
            r = *p++; tw_r64(w, &p); tw_k64(w, ~0ull); tw8(w, W_i64_xor); tw_w64(w, r);
            break;
        case INDEX_op_neg_i64:
            r = *p++; tw_k64(w, 0); tw_r64(w, &p); tw8(w, W_i64_sub); tw_w64(w, r);
            break;
        case INDEX_op_bswap32_i32:
        case INDEX_op_bswap32_i64:
            /* rotl(x & 0x00ff00ff, 24) | rotl(x & 0xff00ff00, 8) */
            r = *p++;
            tw_r32(w, &p);
            tw_tee(w, L_T32);
            tw_k32(w, 0x00ff00ff); tw8(w, W_i32_and); tw_k32(w, 24); tw8(w, W_i32_rotl);
            tw_get(w, L_T32);
            tw_k32(w, 0xff00ff00); tw8(w, W_i32_and); tw_k32(w, 8); tw8(w, W_i32_rotl);
            tw8(w, W_i32_or);
            tw_w32(w, r);
            break;
        case INDEX_op_bswap64_i64:
            r = *p++;
            tw_r64(w, &p);
            tw_tee(w, L_T64);
            tw_k64(w, 0x00ff00ff00ff00ffull); tw8(w, W_i64_and); tw_k64(w, 8); tw8(w, W_i64_shl);
            tw_get(w, L_T64);
            tw_k64(w, 8); tw8(w, W_i64_shr_u); tw_k64(w, 0x00ff00ff00ff00ffull); tw8(w, W_i64_and);
            tw8(w, W_i64_or);
            tw_tee(w, L_T64);
            tw_k64(w, 0x0000ffff0000ffffull); tw8(w, W_i64_and); tw_k64(w, 16); tw8(w, W_i64_shl);
            tw_get(w, L_T64);
            tw_k64(w, 16); tw8(w, W_i64_shr_u); tw_k64(w, 0x0000ffff0000ffffull); tw8(w, W_i64_and);
            tw8(w, W_i64_or);
            tw_k64(w, 32); tw8(w, W_i64_rotl);
            tw_w64(w, r);
            break;

        case INDEX_op_exit_tb:
            /* 0, or this block's TranslationBlock | exit index: relative to base */
            if ((uint32_t)*(uint64_t *)p == 0) {
                tw_k64(w, 0);
            } else {
                tw_base(w, (uint32_t)*(uint64_t *)p);
                tw8(w, W_i64_extend_i32_u);
            }
            tw8(w, W_return);
            p += 8;
            break;
        case INDEX_op_goto_tb:
            /* The jump slot is read each time, as the interpreter reads it. */
            slot = (uintptr_t)QEMU_ALIGN_PTR_UP(p, 4);
            tw_get(w, L_BASE);
            tw_mem_ofs(w, W_i32_load, 2, slot - (uintptr_t)start);
            tw_tee(w, L_T32);
            tw8(w, W_if);
            tw8(w, W_void);
            /* chained to this block's own start: loop */
            tw_get(w, L_T32);
            tw_k32(w, (uintptr_t)start - (slot + 4));
            tw8(w, W_i32_eq);
            tw8(w, W_br_if);
            tw_uleb(w, 1 + (ls->n - ls->closed));
            /* chained elsewhere: T32 = the target's bytecode */
            tw_base(w, slot + 4);
            tw_get(w, L_T32);
            tw8(w, W_i32_add);
            tw_set(w, L_T32);
            tw_goto(w);
            tw8(w, W_end);
            p = (uint8_t *)slot + 4;
            break;
        case INDEX_op_qemu_ld_i32: tw_qemu_ld(w, &p, false); break;
        case INDEX_op_qemu_ld_i64: tw_qemu_ld(w, &p, true); break;
        case INDEX_op_qemu_st_i32: tw_qemu_st(w, &p, false); break;
        case INDEX_op_qemu_st_i64: tw_qemu_st(w, &p, true); break;
        case INDEX_op_mb:
            break;
        default:
            w->ok = false;              /* no translation: the block stays interpreted */
            break;
        }
        if (!w->ok) {
            tw_reject_op[opc & 0xff]++;
        }
        if (p != op_end) {
            w->ok = false;              /* operand layout not as assumed */
        }
    }
    if (scan) {
        return;
    }
    if (ls->closed != ls->n) {
        w->ok = false;
    }
    tw8(w, W_end);                      /* loop */
    tw8(w, W_unreachable);              /* every path left through exit_tb or goto_tb */
}

/* ---- one function per piece of guest code ---- */

/*
 * A block's function depends only on its guest code and how it was
 * translated, not on the engine or on where its bytecode sits (base is a
 * parameter, uc and the budget are found through env). So every block with
 * the same guest address, guest bytes, CPU flags and engine configuration
 * uses one function: the same library code in another process, or a block
 * translated again after an invalidation or a flush.
 */
typedef struct {
    uint64_t hash;              /* 0: free */
    target_ulong pc, cs_base;
    uint32_t flags, cflags, config;
    uint32_t size;
    uint32_t fn;                /* its table slot; of a pack's function, its number in the pack */
    uint32_t pack;              /* 0, or 1 + the pack of the store it is in */
    const uint8_t *bytes;       /* the guest code: the table's own, or in the pack's index */
    uint64_t body;              /* tw_solo_hash of the function, 0 if not taken */
} TwShared;
static TwShared *tw_shared;
static unsigned tw_shared_cap;
static uint8_t tw_guest[65536];
#define TW_PROBE 3              /* the entry at which a block first looks for a shared function */

/*
 * What a translation depends on besides the guest code: which hooks the
 * engine has (they add calls to the bytecode, and decide what is inlined),
 * the CPU features it models, and the tier's own options.
 */
static uint32_t tw_config(struct uc_struct *uc)
{
    uint32_t h = 2166136261u;
    int i;

    for (i = 0; i < UC_HOOK_MAX; i++) {
        h = (h ^ (uint32_t)uc->hooks_count[i]) * 16777619u;
    }
#ifdef TARGET_I386
    {
        CPUArchState *env = uc->cpu->env_ptr;
        for (i = 0; i < FEATURE_WORDS; i++) {
            h = (h ^ (uint32_t)env->features[i] ^ (uint32_t)(env->features[i] >> 32)) * 16777619u;
        }
    }
#endif
    h = (h ^ (uc->cpu->wasm_budget ? 1 : 0)) * 16777619u;
    return (h ^ (tci_wasm_options & ~TW_OPT_VERIFY)) * 16777619u;
}

/* The key of tb: its guest bytes in tw_guest, and their hash with the rest. 0 if unreadable. */
static uint64_t tw_share_key(TranslationBlock *tb, CPUArchState *env, uint32_t config)
{
    uint64_t h = 1469598103934665603ull;
    unsigned i;

    if (cpu_memory_rw_debug(env_cpu(env), tb->pc, tw_guest, tb->size, 0) != 0) {
        return 0;
    }
    for (i = 0; i < tb->size; i++) {
        h = (h ^ tw_guest[i]) * 1099511628211ull;
    }
    h = (h ^ tb->pc) * 1099511628211ull;
    h = (h ^ tb->flags ^ (uint64_t)(tb->cflags & CF_HASH_MASK) << 32) * 1099511628211ull;
    h = (h ^ tb->cs_base ^ (uint64_t)config << 20 ^ (uint64_t)tb->size << 48) * 1099511628211ull;
    return h ? h : 1;
}

/* The entry with k's key (its fn, pack and body are not looked at), or the free one where it would go. */
static TwShared *tw_share_slot(const TwShared *k)
{
    unsigned i = (unsigned)(k->hash >> 20) & (tw_shared_cap - 1);

    for (;; i = (i + 1) & (tw_shared_cap - 1)) {
        TwShared *e = &tw_shared[i];
        if (!e->hash || (e->hash == k->hash && e->pc == k->pc && e->cs_base == k->cs_base &&
                         e->flags == k->flags && e->cflags == k->cflags && e->config == k->config &&
                         e->size == k->size && memcmp(e->bytes, k->bytes, k->size) == 0)) {
            return e;
        }
    }
}

static void tw_key_of(TwShared *k, TranslationBlock *tb, uint64_t hash, uint32_t config, const uint8_t *bytes)
{
    k->hash = hash;
    k->pc = tb->pc;
    k->cs_base = tb->cs_base;
    k->flags = tb->flags;
    k->cflags = tb->cflags & CF_HASH_MASK;
    k->config = config;
    k->size = tb->size;
    k->bytes = bytes;
}

/* Add an entry; false if its key is there already. */
static bool tw_share_put(const TwShared *k)
{
    TwShared *e;

    if (tw_shared_n * 2 >= tw_shared_cap) {     /* grow: keep the table at most half full */
        TwShared *old = tw_shared;
        unsigned i, cap = tw_shared_cap;
        tw_shared_cap = cap ? cap * 2 : 1 << 15;
        tw_shared = g_malloc0(sizeof(TwShared) * tw_shared_cap);
        for (i = 0; i < cap; i++) {
            if (old[i].hash) {
                unsigned j = (unsigned)(old[i].hash >> 20) & (tw_shared_cap - 1);
                while (tw_shared[j].hash) {
                    j = (j + 1) & (tw_shared_cap - 1);
                }
                tw_shared[j] = old[i];
            }
        }
        g_free(old);
    }
    e = tw_share_slot(k);
    if (e->hash) {
        return false;
    }
    *e = *k;
    tw_shared_n++;
    return true;
}

static uint8_t tw_body[512 * 1024];      /* the largest blocks reach a few hundred KiB */
static bool tw_function(Tw *body, TranslationBlock *tb, CPUArchState *env);
static void tw_module_build(Tw *mod, const Tw *code, unsigned n, const TwImports *imp);

/* ---- the store: packs of functions that outlive the process ---- */

/*
 * A pack is a module of up to TW_PACK_MAX functions and an index: the
 * names of the helpers the module imports, then for each function the key
 * it is shared under. The embedder provides the store as Module.tierStore:
 *   open(build) -> number of packs      index(i) -> Uint8Array
 *   module(i, bytes) -> WebAssembly.Module (compiled however it likes)
 *   put(wasm, index)
 * Packs are read when the first block looks for a shared function, and a
 * pack is instantiated when one of its functions is first wanted.
 * Functions compiled in this process are also written to new packs.
 */
#define TW_PACK_MAGIC 0x324b5754u       /* the index format */
#define TW_PACK_MAX 32768               /* functions in a pack */
#define TW_RECORD 56                    /* bytes of an index record before the guest code */

typedef struct {
    uint32_t base;              /* its first table slot while instantiated, else 0 */
    uint32_t count;             /* functions; 0: unusable */
    uint32_t bytes;             /* size of the module */
    uint32_t *helpers;          /* table indices of its imports */
    uint8_t *index;
} TwPackIn;
static TwPackIn *tw_packs;

static struct {
    Tw code, index;
    TwImports imp;
    unsigned n;
    unsigned limit;             /* tci_wasm_pack_size when the buffers were made */
} tw_out;

EM_JS(int, tci_wasm_store_open, (const char *build), {
    var store = Module['tierStore'];
    if (!store) return -1;
    try {
        return store.open(UTF8ToString(build >>> 0));
    } catch (e) {
        err('tci-wasm: ' + e);
        return -1;
    }
});
EM_JS(int, tci_wasm_store_index, (int pack, uint8_t *to), {
    try {
        var store = Module['tierStore'];
        if (!to) return (store.read = store.index(pack)).length;
        HEAPU8.set(store.read, to >>> 0);
        store.read = null;
        return 1;
    } catch (e) {
        err('tci-wasm: ' + e);
        return 0;
    }
});
EM_JS(void, tci_wasm_store_put, (const uint8_t *wasm, int wasm_len, const uint8_t *index, int index_len), {
    try {
        wasm >>>= 0;                    /* pointers above 2 GiB arrive negative */
        index >>>= 0;
        Module['tierStore'].put(HEAPU8.slice(wasm, wasm + wasm_len), HEAPU8.slice(index, index + index_len));
    } catch (e) {
        err('tci-wasm: ' + e);
    }
});

static uint32_t tw_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t tw_rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void tw_wr32(Tw *w, uint32_t v) { tw_bytes(w, (const uint8_t *)&v, 4); }
static void tw_wr64(Tw *w, uint64_t v) { tw_bytes(w, (const uint8_t *)&v, 8); }

typedef struct {
    const char *name;
    TwHelperInfo *info;
} TwHelperSearch;

static void tw_helper_find(gpointer key, gpointer value, gpointer data)
{
    TwHelperInfo *info = value;
    TwHelperSearch *search = data;
    if (strcmp(info->name, search->name) == 0) {
        search->info = info;
    }
}

/* The table index of the helper a pack imports as `name` with type `type`; 0 if this build has none. */
static uint32_t tw_helper_fn(struct uc_struct *uc, const char *name, unsigned type)
{
    TwHelperSearch search = { name, NULL };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(tw_mmu_names); i++) {
        if (strcmp(tw_mmu_names[i].name, name) == 0) {
            return tw_mmu_names[i].type == type ? tw_mmu_fn(i) : 0;
        }
    }
    g_hash_table_foreach(uc->tcg_ctx->helper_table, tw_helper_find, &search);
    return search.info && type == TY_HELPER ? (uintptr_t)search.info->func : 0;
}

/* Read pack i's index: resolve its imports and enter its functions in the table. */
static void tw_pack_read(struct uc_struct *uc, unsigned i)
{
    TwPackIn *pk = &tw_packs[i];
    uint32_t len = tci_wasm_store_index(i, NULL), nimp, count, k;
    uint8_t *p, *end;

    if (len < 16) {
        return;
    }
    pk->index = p = g_malloc(len);
    end = p + len;
    if (!tci_wasm_store_index(i, p) || tw_rd32(p) != TW_PACK_MAGIC) {
        return;
    }
    nimp = tw_rd32(p + 4);
    count = tw_rd32(p + 8);
    pk->bytes = tw_rd32(p + 12);
    p += 16;
    if (nimp > TW_MAX_IMPORTS || count > TW_PACK_MAX) {
        return;
    }
    pk->helpers = g_malloc(sizeof(uint32_t) * (nimp ? nimp : 1));
    for (k = 0; k < nimp; k++) {
        uint8_t *nul = p < end ? memchr(p + 1, 0, end - p - 1) : NULL;
        if (!nul || !(pk->helpers[k] = tw_helper_fn(uc, (const char *)p + 1, p[0]))) {
            return;             /* a helper this build does not have: the pack is another build's */
        }
        p = nul + 1;
    }
    for (k = 0; k < count; k++) {
        TwShared e;
        if (end - p < TW_RECORD || (uint32_t)(end - p - TW_RECORD) < tw_rd32(p + 36)) {
            break;
        }
        e.hash = tw_rd64(p);
        e.pc = tw_rd64(p + 8);
        e.cs_base = tw_rd64(p + 16);
        e.flags = tw_rd32(p + 24);
        e.cflags = tw_rd32(p + 28);
        e.config = tw_rd32(p + 32);
        e.size = tw_rd32(p + 36);
        e.body = tw_rd64(p + 40);
        e.fn = k;
        e.pack = i + 1;
        e.bytes = p + TW_RECORD;
        p += TW_RECORD + e.size;
        if (e.hash && tw_share_put(&e)) {
            tw_pack_functions++;
        }
    }
    pk->count = count;
}

static void tw_out_write(void);

static void tw_store_open(struct uc_struct *uc)
{
    static bool registered;
    int n = tci_wasm_store_open(TCI_WASM_BUILD), i;

    tw_store = n >= 0;
    if (n > 0) {
        tw_packs = g_malloc0(sizeof(TwPackIn) * n);
        tw_npacks = n;
        for (i = 0; i < n; i++) {
            tw_pack_read(uc, i);
        }
    }
    if (tw_store && !registered) {
        registered = true;
        atexit(tw_out_write);
    }
}

/*
 * Instantiate the pack: its functions get slots of their own, which they
 * keep. The memory budget is for what this process compiles: a pack stays
 * through a drop, so a store larger than the budget cannot make the tier
 * drop and reload it over and over.
 */
static bool tw_pack_use(TwPackIn *pk)
{
    uint32_t base;
    double t0 = emscripten_get_now();

    if (!pk->count || !(base = tci_wasm_slots(pk->count))) {
        return false;
    }
    if (!tci_wasm_install(NULL, pk->bytes, pk - tw_packs, base, pk->count, pk->helpers, (uintptr_t)&tci_tb_ptr)) {
        pk->count = 0;
        return false;
    }
    tw_install_ms += emscripten_get_now() - t0;
    pk->base = base;
    tw_packs_used++;
    tw_pack_bytes += pk->bytes;
    return true;
}

/* Whether table slot fn holds a function of a pack. */
static bool tw_pack_slot(uint32_t fn)
{
    unsigned i;
    for (i = 0; i < tw_npacks; i++) {
        if (tw_packs[i].base && fn - tw_packs[i].base < tw_packs[i].count) {
            return true;
        }
    }
    return false;
}

/* Write the pack being filled, if it has functions, and start another. */
static void tw_out_write(void)
{
    Tw mod, index;
    unsigned i;

    if (!tw_out.n) {
        return;
    }
    mod.cap = tw_out.code.pos + 320 * 1024;
    mod.buf = g_malloc(mod.cap);
    mod.pos = 0;
    mod.ok = true;
    tw_module_build(&mod, &tw_out.code, tw_out.n, &tw_out.imp);
    index.cap = tw_out.index.pos + 16;
    for (i = 0; i < tw_out.imp.n; i++) {
        index.cap += strlen(tw_out.imp.name[i]) + 2;
    }
    index.buf = g_malloc(index.cap);
    index.pos = 0;
    index.ok = true;
    tw_wr32(&index, TW_PACK_MAGIC);
    tw_wr32(&index, tw_out.imp.n);
    tw_wr32(&index, tw_out.n);
    tw_wr32(&index, mod.pos);
    for (i = 0; i < tw_out.imp.n; i++) {
        tw8(&index, tw_out.imp.type[i]);
        tw_bytes(&index, (const uint8_t *)tw_out.imp.name[i], strlen(tw_out.imp.name[i]) + 1);
    }
    tw_bytes(&index, tw_out.index.buf, tw_out.index.pos);
    if (mod.ok && index.ok) {
        tci_wasm_store_put(mod.buf, mod.pos, index.buf, index.pos);
        tw_packs_written++;
        tw_functions_written += tw_out.n;
    }
    g_free(mod.buf);
    g_free(index.buf);
    tw_out.n = 0;
    tw_out.code.pos = 0;
    tw_out.index.pos = 0;
    tw_out.imp.n = 0;
}

/* Add tb's function, published under the key k, to the pack being filled. */
static void tw_out_add(TranslationBlock *tb, CPUArchState *env, const TwShared *k)
{
    Tw body = { tw_body, 0, sizeof(tw_body), true };

    if (!tw_out.code.buf) {
        tw_out.limit = tci_wasm_pack_size;
        tw_out.code.cap = tw_out.limit + sizeof(tw_body) + 16;
        tw_out.code.buf = g_malloc(tw_out.code.cap);
        tw_out.index.cap = tw_out.limit / 4 + (1u << 20);
        tw_out.index.buf = g_malloc(tw_out.index.cap);
    }
    tw_out.code.ok = tw_out.index.ok = true;
    body.imp = &tw_out.imp;
    if (!tw_function(&body, tb, env) || tw_out.index.pos + TW_RECORD + k->size > tw_out.index.cap) {
        return;
    }
    tw_uleb(&tw_out.code, body.pos);
    tw_bytes(&tw_out.code, body.buf, body.pos);
    tw_wr64(&tw_out.index, k->hash);
    tw_wr64(&tw_out.index, k->pc);
    tw_wr64(&tw_out.index, k->cs_base);
    tw_wr32(&tw_out.index, k->flags);
    tw_wr32(&tw_out.index, k->cflags);
    tw_wr32(&tw_out.index, k->config);
    tw_wr32(&tw_out.index, k->size);
    tw_wr64(&tw_out.index, k->body);
    tw_wr64(&tw_out.index, 0);
    tw_bytes(&tw_out.index, k->bytes, k->size);
    tw_out.n++;
    if (tw_out.n == TW_PACK_MAX || tw_out.code.pos >= tw_out.limit ||
        tw_out.index.pos + TW_RECORD + sizeof(tw_guest) > tw_out.index.cap) {
        tw_out_write();
    }
}

/*
 * What identifies a block's translation whatever module it is in: the hash
 * of its function translated alone, with the names of the helpers it
 * calls. 0 if it cannot be translated.
 */
static uint64_t tw_solo_hash(TranslationBlock *tb, CPUArchState *env)
{
    static TwImports solo;
    Tw body = { tw_body, 0, sizeof(tw_body), true };
    uint64_t h = 1469598103934665603ull;
    const char *c;
    size_t i;

    solo.n = 0;
    body.imp = &solo;
    if (!tw_function(&body, tb, env)) {
        return 0;
    }
    for (i = 0; i < body.pos; i++) {
        h = (h ^ body.buf[i]) * 1099511628211ull;
    }
    for (i = 0; i < solo.n; i++) {
        for (c = solo.name[i]; *c; c++) {
            h = (h ^ (uint8_t)*c) * 1099511628211ull;
        }
        h = (h ^ 0xff) * 1099511628211ull;
    }
    return h ? h : 1;
}

/*
 * The key of the block tw_share_find last looked for: 0 if its guest bytes
 * could not be read, otherwise they are in tw_guest. A block is looked for
 * when it is entered, so it is valid and these are the bytes it was
 * translated from; later the guest may have written over them.
 */
static uint64_t tw_key_hash;
static uint32_t tw_key_config;

/* Give tb, which is being entered, the function another block of the same guest code already has. */
static bool tw_share_find(TranslationBlock *tb, CPUArchState *env)
{
    TwShared k, *e;
    uint32_t fn;

    tw_share_probes++;
    if (unlikely(tw_store < 0)) {
        tw_store_open(env_cpu(env)->uc);
    }
    tw_key_config = tw_config(env_cpu(env)->uc);
    tw_key_hash = tw_share_key(tb, env, tw_key_config);
    if (!tw_shared_n || !tw_key_hash) {
        return false;
    }
    tw_key_of(&k, tb, tw_key_hash, tw_key_config, tw_guest);
    e = tw_share_slot(&k);
    if (!e->hash) {
        return false;
    }
    if ((tci_wasm_options & TW_OPT_VERIFY) && !e->body) {
        tw_unverified++;        /* published without the check on: nothing to compare with */
    } else if (tci_wasm_options & TW_OPT_VERIFY) {
        /* The key must determine the code: this block's own translation is the one it reuses. */
        tw_verified++;
        if (tw_solo_hash(tb, env) != e->body) {
            if (tw_verify_differ++ < 8) {
                fprintf(stderr, "tci-wasm: the block at %#" PRIx64 " translates differently from the one it would reuse\n",
                        (uint64_t)tb->pc);
            }
            return false;
        }
    }
    fn = e->fn;
    if (e->pack) {
        TwPackIn *pk = &tw_packs[e->pack - 1];
        if (!pk->base && !tw_pack_use(pk)) {
            return false;
        }
        fn += pk->base;
        tw_pack_hits++;
    }
    tb->wasm_fn = fn;
    tw_share_hits++;
    return true;
}

/*
 * Publish tb's function under the key taken when tb was queued, and add it
 * to the store; `bytes` becomes the table's or is freed.
 */
static void tw_share_add(TranslationBlock *tb, CPUArchState *env, uint64_t hash, uint32_t config, uint8_t *bytes,
                         uint32_t fn, uint64_t body)
{
    TwShared k;

    tw_key_of(&k, tb, hash, config, bytes);
    k.fn = fn;
    k.pack = 0;
    k.body = body;
    if (!hash || !tw_share_put(&k)) {
        g_free(bytes);          /* not shared, or two blocks of the same code in one batch: the first stays */
        return;
    }
    if (tw_store > 0) {
        tw_out_add(tb, env, &k);
    }
}

/* ---- batches ---- */

/* entries of queued blocks before a short batch is compiled */
#define TW_FLUSH_HITS (tci_wasm_batch * 8)
typedef struct {
    TranslationBlock *tb;
    CPUArchState *env;
    /* The key for sharing, taken when the block was queued; hash 0: not to be shared. */
    uint64_t hash;
    uint32_t config;
    uint8_t *bytes;
} TwPending;
static TwPending tw_pending[TW_BATCH];
static unsigned tw_npending, tw_pending_hits;

static uint8_t tw_payload[2 * 1024 * 1024];
static uint8_t tw_module[sizeof(tw_payload) + 1024];

/* Translate one block into a function body (locals and code). */
static bool tw_function(Tw *body, TranslationBlock *tb, CPUArchState *env)
{
    TwLabels labels = { .n = 0 };
    uint8_t *start = tb->tc.ptr;

    body->start = start;
    body->uc = env_cpu(env)->uc;
    tw_names = body->uc->tcg_ctx->tcg_op_defs;
    body->known = 0;
    /* locals: 16 registers and a scratch i64, two scratch i32 */
    tw_uleb(body, 2);
    tw_uleb(body, 17); tw8(body, W_i64);
    tw_uleb(body, 2); tw8(body, W_i32);
    tw_get(body, L_ENV); tw8(body, W_i64_extend_i32_u); tw_set(body, L_REG(TCG_AREG0));
    tw_get(body, L_SP); tw8(body, W_i64_extend_i32_u); tw_set(body, L_REG(TCG_REG_CALL_STACK));
    tw_block(body, start, start + tb->tc.size, &labels, true);
    if (body->ok) {
        tw_block(body, start, start + tb->tc.size, &labels, false);
    }
    tw8(body, W_end);
    return body->ok;
}

static void tw_name(Tw *w, const char *name)
{
    size_t n = strlen(name);
    tw_uleb(w, n);
    tw_bytes(w, (const uint8_t *)name, n);
}

static void tw_section(Tw *mod, uint8_t id, const Tw *sec)
{
    tw8(mod, id);
    tw_uleb(mod, sec->pos);
    tw_bytes(mod, sec->buf, sec->pos);
    if (!sec->ok) {
        mod->ok = false;
    }
}

/* Assemble the module of n functions whose bodies, each after its size, are in `code`. */
static void tw_module_build(Tw *mod, const Tw *code, unsigned n, const TwImports *imp)
{
    static const uint8_t head[] = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        /* types */
        0x01, 42, 0x05,
        0x60, 0x03, W_i32, W_i32, W_i32, 0x01, W_i64,                           /* TY_F */
        0x60, 0x06, W_i64, W_i64, W_i64, W_i64, W_i64, W_i64, 0x01, W_i64,       /* TY_HELPER */
        0x60, 0x04, W_i32, W_i64, W_i32, W_i32, 0x01, W_i64,                     /* TY_LD */
        0x60, 0x05, W_i32, W_i64, W_i32, W_i32, W_i32, 0x00,                     /* TY_ST32 */
        0x60, 0x05, W_i32, W_i64, W_i64, W_i32, W_i32, 0x00,                     /* TY_ST64 */
    };
    static uint8_t scratch[256 * 1024];         /* the largest section but the code: a pack's elements */
    Tw sec = { scratch, 0, sizeof(scratch), true };
    unsigned i;

    tw_bytes(mod, head, sizeof(head));
    /* imports: memory, table, two constants (the first table slot of this
     * module; the address of tci_tb_ptr), then the helpers */
    tw_uleb(&sec, 4 + imp->n);
    tw_name(&sec, "env"); tw_name(&sec, "memory"); tw_bytes(&sec, (const uint8_t[]){ 0x02, 0x00, 0x00 }, 3);
    tw_name(&sec, "env"); tw_name(&sec, "table"); tw_bytes(&sec, (const uint8_t[]){ 0x01, 0x70, 0x00, 0x00 }, 4);
    tw_name(&sec, "env"); tw_name(&sec, "base"); tw_bytes(&sec, (const uint8_t[]){ 0x03, W_i32, 0x00 }, 3);
    tw_name(&sec, "env"); tw_name(&sec, "tbptr"); tw_bytes(&sec, (const uint8_t[]){ 0x03, W_i32, 0x00 }, 3);
    for (i = 0; i < imp->n; i++) {
        tw_name(&sec, "h");
        tw_name(&sec, imp->name[i]);
        tw8(&sec, 0x00);
        tw_uleb(&sec, imp->type[i]);
    }
    tw_section(mod, 0x02, &sec);
    sec.pos = 0;                        /* functions: n of TY_F */
    tw_uleb(&sec, n);
    for (i = 0; i < n; i++) {
        tw8(&sec, TY_F);
    }
    tw_section(mod, 0x03, &sec);
    sec.pos = 0;                        /* one element segment: the functions, at env.base */
    tw_bytes(&sec, (const uint8_t[]){ 0x01, 0x00, 0x23, 0x00, 0x0b }, 5);
    tw_uleb(&sec, n);
    for (i = 0; i < n; i++) {
        tw_uleb(&sec, imp->n + i);
    }
    tw_section(mod, 0x09, &sec);
    sec.pos = 0;                        /* code */
    tw_uleb(&sec, n);
    tw8(mod, 0x0a);
    tw_uleb(mod, sec.pos + code->pos);
    tw_bytes(mod, sec.buf, sec.pos);
    tw_bytes(mod, code->buf, code->pos);
}

/* Translate the queued blocks into one module and install it. */
static void tw_compile_pending(void)
{
    static TwImports imp;
    static uint32_t helpers[TW_MAX_IMPORTS];
    TwPending done[TW_BATCH];
    uint64_t hashes[TW_BATCH];
    Tw code = { tw_payload, 0, sizeof(tw_payload), true };
    Tw mod = { tw_module, 0, sizeof(tw_module), true };
    unsigned i, n = 0, base;
    double t0 = emscripten_get_now(), t1;

    imp.n = 0;

    for (i = 0; i < tw_npending; i++) {
        TranslationBlock *tb = tw_pending[i].tb;
        Tw body = { tw_body, 0, sizeof(tw_body), true };
        size_t mark = code.pos;
        /* The store keeps the hash, so that a later process can check what it takes from it. */
        uint64_t solo = ((tci_wasm_options & TW_OPT_VERIFY) || tw_store > 0) ? tw_solo_hash(tb, tw_pending[i].env) : 0;

        body.imp = &imp;
        if (tw_function(&body, tb, tw_pending[i].env)) {
            tw_uleb(&code, body.pos);
            tw_bytes(&code, body.buf, body.pos);
        }
        if (!body.ok || !code.ok) {
            code.pos = mark;
            code.ok = true;
            tb->wasm_count = TW_NEVER;
            tw_rejected++;
            g_free(tw_pending[i].bytes);
            continue;
        }
        hashes[n] = solo;
        done[n] = tw_pending[i];
        if (body.private) {
            done[n].hash = 0;
        }
        n++;
    }
    tw_npending = 0;
    tw_pending_hits = 0;
    if (n == 0) {
        return;
    }
    tw_module_build(&mod, &code, n, &imp);
    for (i = 0; i < imp.n; i++) {
        helpers[i] = imp.fn[i];
    }
    t1 = emscripten_get_now();
    tw_emit_ms += t1 - t0;
    base = mod.ok ? tw_slots(n) : 0;
    if (base && !tci_wasm_install(mod.buf, mod.pos, -1, base, n, helpers, (uintptr_t)&tci_tb_ptr)) {
        tw_chunk_used -= n;             /* the slots are still empty */
        base = 0;
    }
    tw_install_ms += emscripten_get_now() - t1;
    if (!base && mod.ok && (tci_wasm_options & TW_OPT_CHAIN)) {
        /* Most likely an engine without tail calls: go on without chaining. */
        tci_wasm_options &= ~TW_OPT_CHAIN;
        fprintf(stderr, "tci-wasm: no tail calls? continuing without chaining\n");
        for (i = 0; i < n; i++) {
            done[i].tb->wasm_count = 0;         /* queue again */
            g_free(done[i].bytes);
        }
        return;
    }
    for (i = 0; i < n; i++) {
        if (base) {
            done[i].tb->wasm_fn = base + i;
            tw_share_add(done[i].tb, done[i].env, done[i].hash, done[i].config, done[i].bytes, base + i, hashes[i]);
        } else {
            done[i].tb->wasm_count = TW_NEVER;
            g_free(done[i].bytes);
        }
    }
    if (base) {
        tw_compiled += n;
        tw_modules++;
        tw_bytes_total += mod.pos;
        tw_live_bytes += mod.pos;
        if (tw_live_bytes > tw_live_peak) {
            tw_live_peak = tw_live_bytes;
        }
    } else {
        tw_rejected += n;
    }
}

/* A code buffer is being reset or released: its queued blocks are going away. */
void tci_wasm_reset(void)
{
    unsigned i;
    for (i = 0; i < tw_npending; i++) {
        tw_pending[i].tb->wasm_count = 0;       /* blocks of other engines queue again */
        g_free(tw_pending[i].bytes);
    }
    tw_npending = 0;
    tw_pending_hits = 0;
}

static gboolean tw_forget(gpointer key, gpointer value, gpointer data)
{
    TranslationBlock *tb = value;
    if (tb->wasm_fn && tw_pack_slot(tb->wasm_fn)) {
        return false;           /* a pack's function: still there */
    }
    tb->wasm_fn = 0;
    if (tb->wasm_count != TW_NEVER) {
        tb->wasm_count = 0;
    }
    return false;
}

/*
 * Drop every function. The caller guarantees that none is running. Blocks
 * still name them: each engine forgets its own before it next runs.
 */
static void tw_drop_all(void)
{
    TwShared *old = tw_shared;
    unsigned i, cap = tw_shared_cap;

    tci_wasm_reset();
    /* The table keeps what the store holds: those functions come back when wanted. */
    tw_shared = cap ? g_malloc0(sizeof(TwShared) * cap) : NULL;
    tw_shared_n = 0;
    for (i = 0; i < cap; i++) {
        if (old[i].hash && old[i].pack) {
            tw_share_put(&old[i]);
        } else {
            g_free((void *)old[i].bytes);
        }
    }
    g_free(old);
    tw_slots_release();
    tci_wasm_dropped();
    tw_live_bytes = 0;
    tw_flushes++;
    tw_epoch++;
}

/*
 * For tests: what ending the process and starting another does to the
 * tier. The pack being filled is written, every function dropped and the
 * store read again when a block next looks for a function.
 */
void uc_tci_wasm_store_restart(void)
{
    unsigned i;

    tw_out_write();
    for (i = 0; i < tw_shared_cap; i++) {
        if (tw_shared[i].hash && tw_shared[i].pack) {
            tw_shared[i].pack = 0;
            tw_shared[i].bytes = NULL;          /* in the pack's index, freed below */
        }
    }
    for (i = 0; i < tw_npacks; i++) {
        if (tw_packs[i].base) {
            tci_wasm_release(tw_packs[i].base, tw_packs[i].count);
        }
        g_free(tw_packs[i].helpers);
        g_free(tw_packs[i].index);
    }
    g_free(tw_packs);
    tw_packs = NULL;
    tw_npacks = 0;
    tw_drop_all();
    tw_store = -1;
}

/*
 * The embedder calls this before every uc_emu_start, with idle set when no
 * emulation is running anywhere (no compiled function is on the stack):
 * the only place functions are dropped, and where an engine learns of it.
 */
void uc_tci_wasm_safepoint(void *opaque, int idle)
{
    struct uc_struct *uc = opaque;

    if (idle && tci_wasm_budget && tw_live_bytes > tci_wasm_budget) {
        tw_drop_all();
    }
    if (uc->cpu->wasm_epoch != tw_epoch) {
        tcg_tb_foreach(uc->tcg_ctx, tw_forget, NULL);
        uc->cpu->wasm_epoch = tw_epoch;
    }
}

/*
 * A block is being entered at tb_ptr (from cpu_tb_exec or through a chained
 * goto_tb). If it has a function, run it: *result is then what it returned.
 * Otherwise count the entry, and queue the block once it is hot.
 */
static __attribute__((noinline)) bool tci_wasm_enter(CPUArchState *env, uint8_t *tb_ptr, uintptr_t sp,
                                                    uint64_t *result)
{
    TranslationBlock *tb;
    uint32_t count;

    if (unlikely(!tw_hdr)) {
        tw_hdr = ROUND_UP(sizeof(TranslationBlock), env_cpu(env)->uc->qemu_icache_linesize);
    }
    tb = (TranslationBlock *)(tb_ptr - tw_hdr);
    if (!tb->wasm_fn) {
        count = tb->wasm_count;
        if (count >= TW_QUEUED) {
            if (count == TW_NEVER) {
                tw_interp_never++;
                return false;
            }
            if (++tw_pending_hits < TW_FLUSH_HITS) {
                tw_interp_queued++;
                return false;
            }
        } else if (++count < tci_wasm_threshold) {
            tb->wasm_count = count;
            if (count != TW_PROBE || !(tci_wasm_options & TW_OPT_SHARE) || tb->tc.ptr != tb_ptr ||
                !tw_share_find(tb, env)) {
                tw_interp_cold++;
                return false;
            }
            goto run;                           /* another block's function serves this one */
        } else {
            if (tb->tc.ptr != tb_ptr) {         /* not where tcg_tb_alloc puts it: no tier */
                tci_wasm_threshold = 0;
                return false;
            }
            tw_pending[tw_npending].hash = 0;
            tw_pending[tw_npending].bytes = NULL;
            if (tci_wasm_options & TW_OPT_SHARE) {
                if (tw_share_find(tb, env)) {
                    goto run;
                }
                if (tw_key_hash) {
                    tw_pending[tw_npending].hash = tw_key_hash;
                    tw_pending[tw_npending].config = tw_key_config;
                    tw_pending[tw_npending].bytes = g_malloc(tb->size ? tb->size : 1);
                    memcpy(tw_pending[tw_npending].bytes, tw_guest, tb->size);
                }
            }
            tb->wasm_count = TW_QUEUED;
            tw_pending[tw_npending].tb = tb;
            tw_pending[tw_npending].env = env;
            /* a threshold of 1 compiles at once, alone: the tests rely on it */
            if (++tw_npending < tci_wasm_batch && tci_wasm_threshold > 1) {
                return false;
            }
        }
        tw_compile_pending();
        if (!tb->wasm_fn) {
            return false;
        }
    }
run:
    tw_entries++;
    *result = ((tci_wasm_fn)tb->wasm_fn)((uintptr_t)env, sp, (uintptr_t)tb_ptr);
    return true;
}
