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
 * sits at a fixed distance before its bytecode. When the slot holds, as it
 * did at translation, a block of the same module, the tail call is direct
 * (TW_OPT_DIRECT).
 *
 * Helpers are called through the main module's table with the adapters'
 * uniform signature. Before such a call the code stores the op's bytecode
 * address in tci_tb_ptr (GETPC()); a softmmu helper gets the address after
 * its op as its return-address argument: the interpreter's values in both
 * cases. Guest state is written to env by the same stores in the same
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
#define TW_ADAPTER(name) ((uintptr_t)glue(adapter_helper_, name))

#define TW_OPT_CHAIN  1
#define TW_OPT_CHECKS 2
#define TW_OPT_TLB    4
#define TW_OPT_DIRECT 8         /* a jump to a block of the same module is a direct tail call */

unsigned tci_wasm_threshold;            /* block entries before queueing; 0 = off */
unsigned tci_wasm_options = TW_OPT_CHAIN | TW_OPT_CHECKS | TW_OPT_TLB | TW_OPT_DIRECT;
static unsigned tw_compiled, tw_rejected, tw_modules, tw_bytes_total;
static uint64_t tw_entries, tw_interp_cold, tw_interp_queued, tw_interp_never;
static double tw_emit_ms, tw_install_ms;
static unsigned tw_reject_op[256];      /* blocks rejected, by the op that could not be translated */
static TCGOpDef *tw_names;

unsigned uc_tci_wasm_tier(unsigned threshold);
void uc_tci_wasm_options(unsigned options);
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

/* 0 functions compiled, 1 blocks rejected, 2 entries from the dispatcher,
 * 3 modules, 4 module bytes, 5 microseconds translating, 6 instantiating. */
unsigned uc_tci_wasm_stat(int which)
{
    switch (which) {
    case 0: return tw_compiled;
    case 1: return tw_rejected;
    case 2: return (unsigned)tw_entries;
    case 3: return tw_modules;
    case 4: return tw_bytes_total;
    case 5: return (unsigned)(tw_emit_ms * 1000);
    default: return (unsigned)(tw_install_ms * 1000);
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
 * registers the counter, and generated code does the subtraction itself.
 * The hook stays the slow path (*left <= 0).
 */
#define TW_BUDGETS 32
static struct {
    void *uc;
    int64_t *left;
} tw_budgets[TW_BUDGETS];

void uc_tci_wasm_block_budget(void *uc, int64_t *left)
{
    int i, free = -1;
    for (i = 0; i < TW_BUDGETS; i++) {
        if (tw_budgets[i].uc == uc) {
            free = i;
            break;
        }
        if (!tw_budgets[i].uc && free < 0) {
            free = i;
        }
    }
    if (free >= 0) {
        tw_budgets[free].uc = left ? uc : NULL;
        tw_budgets[free].left = left;
    }
}

static int64_t *tw_budget_of(void *uc)
{
    int i;
    for (i = 0; i < TW_BUDGETS; i++) {
        if (tw_budgets[i].uc == uc) {
            return tw_budgets[i].left;
        }
    }
    return NULL;
}

/*
 * Instantiate a module of `count` functions. Its element segment writes
 * them into the main table at env.base, in slots this grows the table by;
 * returns that base, 0 on failure. Slots are never reused: compiled code of
 * a flushed code buffer stays in the table until the instance dies.
 */
EM_JS_DEPS(tci_wasm_deps, "$wasmTable");
EM_JS(int, tci_wasm_install, (const uint8_t *bytes, int len, int count), {
    try {
        var base = wasmTable.length;
        wasmTable.grow(count);
        var code = HEAPU8.slice(bytes, bytes + len);
        if (Module['onTierModule']) Module['onTierModule'](code);      /* for inspection */
        var module = new WebAssembly.Module(code);
        new WebAssembly.Instance(module, { env: { memory: wasmMemory, table: wasmTable,
            base: new WebAssembly.Global({ value: 'i32', mutable: false }, base) } });
        return base;
    } catch (e) {
        err('tci-wasm: ' + e);
        return 0;
    }
});

/* ---- per-block state: TranslationBlock.wasm_count and .wasm_fn ---- */

#define TW_QUEUED 0xfffffffeu   /* wasm_count of a block waiting for its batch */
#define TW_NEVER  0xffffffffu   /* not translatable */

/* Distance from a TranslationBlock to its bytecode (tcg_tb_alloc). */
static uintptr_t tw_hdr;

/* env-relative offsets of what generated code reads directly. */
#define TW_ICOUNT_OFS ((int)offsetof(ArchCPU, neg.icount_decr.u32) - (int)offsetof(ArchCPU, env))
#define TW_TLB_OFS(idx) ((int)offsetof(ArchCPU, neg.tlb.f[idx]) - (int)offsetof(ArchCPU, env))

/* ---- wasm encoding ---- */

enum {
    W_unreachable = 0x00, W_block = 0x02, W_loop = 0x03, W_if = 0x04, W_end = 0x0b, W_br = 0x0c,
    W_br_if = 0x0d, W_return = 0x0f, W_call_indirect = 0x11, W_return_call = 0x12, W_return_call_indirect = 0x13, W_else = 0x05,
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

typedef struct {
    uint8_t *buf;
    size_t pos, cap;
    bool ok;                    /* false: unsupported bytecode or no room */
    /* The block being translated, and its engine. */
    uint8_t *start;
    struct uc_struct *uc;
    /* The blocks of the module being built, in function order (for direct calls). */
    uint8_t *member[64];
    unsigned nmembers;
    /* Registers holding a known constant at this point (set by movi). */
    uint32_t known;
    uint64_t kval[TCG_TARGET_NB_REGS];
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
static void tw_call(Tw *w, unsigned type, uintptr_t fn)
{
    tw_k32(w, fn);
    tw8(w, W_call_indirect);
    tw_uleb(w, type);
    tw_uleb(w, 0);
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
    tw_k32(w, (uintptr_t)&tci_tb_ptr);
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

/* The two helpers every block calls at its head, tested inline; the call is the slow path. */
static bool tw_call_inline(Tw *w, uintptr_t fn, uint8_t *op_start)
{
    bool k0 = w->known & (1u << TCG_REG_R0), k1 = w->known & (1u << TCG_REG_R1);
    bool k2 = w->known & (1u << TCG_REG_R2);

    if (fn == TW_ADAPTER(check_exit_request) && k1 && (uint32_t)w->kval[TCG_REG_R1] == 0) {
        /* cpu_loop_exit_requested(): (int32_t)icount_decr.u32 < 0 */
        tw_get(w, L_ENV);
        tw_k32(w, TW_ICOUNT_OFS);
        tw8(w, W_i32_add);
        tw_mem(w, W_i32_load, 2);
        tw_k32(w, 0);
        tw8(w, W_i32_lt_s);
        tw8(w, W_if);
        tw8(w, W_void);
        tw_call_helper(w, fn, op_start);
        tw8(w, W_end);
        return true;
    }
    if (fn == TW_ADAPTER(uc_tracecode) && k0 && k1 && k2 &&
        (uint32_t)w->kval[TCG_REG_R1] == UC_HOOK_BLOCK_IDX &&
        (uintptr_t)w->kval[TCG_REG_R2] == (uintptr_t)w->uc && w->uc->hooks_count[UC_HOOK_BLOCK_IDX] == 1) {
        int64_t *left = tw_budget_of(w->uc);
        if (!left) {
            return false;
        }
        /* if (*left <= 0) hook(); else *left -= instructions; */
        tw_k32(w, (uintptr_t)left);
        tw_mem(w, W_i64_load, 3);
        tw_tee(w, L_T64);
        tw_k64(w, 0);
        tw8(w, W_i64_le_s);
        tw8(w, W_if);
        tw8(w, W_void);
        tw_call_helper(w, fn, op_start);
        tw8(w, W_else);
        tw_k32(w, (uintptr_t)left);
        tw_get(w, L_T64);
        tw_k64(w, (uint32_t)w->kval[TCG_REG_R0]);
        tw8(w, W_i64_sub);
        tw_mem(w, W_i64_store, 3);
        tw8(w, W_end);
        return true;
    }
    return false;
}

/* Translate the bytecode [start, end) into a function body. `scan` only collects labels. */
static void tw_block(Tw *w, uint8_t *start, uint8_t *end, TwLabels *ls, bool scan)
{
    uint8_t *p = start;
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
            if (!(tci_wasm_options & TW_OPT_CHECKS) || !tw_call_inline(w, label, op_start)) {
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
            tw_k64(w, label);
            tw_w64(w, r);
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
            tw_k64(w, v);
            tw_w64(w, r);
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
            /* chained, as it is now, to a block of this module: call that function */
            {
                int32_t now = *(int32_t *)slot;
                unsigned m;
                for (m = 0; now != 0 && m < w->nmembers; m++) {
                    if (w->member[m] == (uint8_t *)slot + 4 + now) {
                        tw_get(w, L_T32);
                        tw_k32(w, now);
                        tw8(w, W_i32_eq);
                        tw8(w, W_if);
                        tw8(w, W_void);
                        tw_get(w, L_ENV);
                        tw_get(w, L_SP);
                        tw_base(w, slot + 4);
                        tw_k32(w, now);
                        tw8(w, W_i32_add);
                        tw8(w, W_return_call);
                        tw_uleb(w, m);
                        tw8(w, W_end);
                        break;
                    }
                }
            }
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

/* ---- batches ---- */

#define TW_BATCH 32             /* blocks per module */
#define TW_FLUSH_HITS 256       /* entries of queued blocks before a short batch is compiled */
typedef struct {
    TranslationBlock *tb;
    CPUArchState *env;
} TwPending;
static TwPending tw_pending[TW_BATCH];
static unsigned tw_npending, tw_pending_hits;

static uint8_t tw_body[512 * 1024];      /* the largest blocks reach a few hundred KiB */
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

/* Translate the queued blocks into one module and install it. */
static void tw_compile_pending(void)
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
        /* imports: env.memory, env.table, env.base (the first table slot of this module) */
        0x02, 41, 0x03,
        0x03, 'e', 'n', 'v', 0x06, 'm', 'e', 'm', 'o', 'r', 'y', 0x02, 0x00, 0x00,
        0x03, 'e', 'n', 'v', 0x05, 't', 'a', 'b', 'l', 'e', 0x01, 0x70, 0x00, 0x00,
        0x03, 'e', 'n', 'v', 0x04, 'b', 'a', 's', 'e', 0x03, W_i32, 0x00,
    };
    TranslationBlock *done[TW_BATCH];
    Tw code = { tw_payload, 0, sizeof(tw_payload), true };
    Tw mod = { tw_module, 0, sizeof(tw_module), true };
    unsigned i, n = 0, base;
    double t0 = emscripten_get_now(), t1;

    /* Function i is pending block i. A block that cannot be translated leaves
     * the batch, and the functions before it are translated again: their
     * direct calls name function numbers. That is rare. */
    for (i = 0; i < tw_npending; i++) {
        TranslationBlock *tb = tw_pending[i].tb;
        Tw body = { tw_body, 0, sizeof(tw_body), true };
        unsigned m;

        if (tci_wasm_options & TW_OPT_DIRECT) {
            for (m = 0; m < tw_npending; m++) {
                body.member[m] = tw_pending[m].tb->tc.ptr;
            }
            body.nmembers = tw_npending;
        }
        if (tw_function(&body, tb, tw_pending[i].env)) {
            tw_uleb(&code, body.pos);
            tw_bytes(&code, body.buf, body.pos);
        }
        if (!body.ok || !code.ok) {
            tb->wasm_count = TW_NEVER;
            tw_rejected++;
            tw_pending[i] = tw_pending[--tw_npending];
            code.pos = 0;
            code.ok = true;
            n = 0;
            i = (unsigned)-1;
            continue;
        }
        done[n++] = tb;
    }
    tw_npending = 0;
    tw_pending_hits = 0;
    if (n == 0) {
        return;
    }
    tw_bytes(&mod, head, sizeof(head));
    tw8(&mod, 0x03);                    /* functions: n of TY_F */
    tw_uleb(&mod, 1 + n);
    tw_uleb(&mod, n);
    for (i = 0; i < n; i++) {
        tw8(&mod, TY_F);
    }
    tw8(&mod, 0x09);                    /* one element segment: the functions, at env.base */
    tw_uleb(&mod, 6 + n);
    tw_bytes(&mod, (const uint8_t[]){ 0x01, 0x00, 0x23, 0x00, 0x0b }, 5);
    tw_uleb(&mod, n);
    for (i = 0; i < n; i++) {
        tw8(&mod, i);
    }
    tw8(&mod, 0x0a);                    /* code */
    tw_uleb(&mod, 1 + code.pos);
    tw_uleb(&mod, n);
    tw_bytes(&mod, code.buf, code.pos);
    t1 = emscripten_get_now();
    tw_emit_ms += t1 - t0;
    base = mod.ok ? tci_wasm_install(mod.buf, mod.pos, n) : 0;
    tw_install_ms += emscripten_get_now() - t1;
    if (!base && mod.ok && (tci_wasm_options & (TW_OPT_CHAIN | TW_OPT_DIRECT))) {
        /* Most likely an engine without tail calls: go on without chaining. */
        tci_wasm_options &= ~(TW_OPT_CHAIN | TW_OPT_DIRECT);
        fprintf(stderr, "tci-wasm: no tail calls? continuing without chaining\n");
        for (i = 0; i < n; i++) {
            done[i]->wasm_count = 0;            /* queue again */
        }
        return;
    }
    for (i = 0; i < n; i++) {
        if (base) {
            done[i]->wasm_fn = base + i;
        } else {
            done[i]->wasm_count = TW_NEVER;
        }
    }
    if (base) {
        tw_compiled += n;
        tw_modules++;
        tw_bytes_total += mod.pos;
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
    }
    tw_npending = 0;
    tw_pending_hits = 0;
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
            tw_interp_cold++;
            return false;
        } else {
            if (tb->tc.ptr != tb_ptr) {         /* not where tcg_tb_alloc puts it: no tier */
                tci_wasm_threshold = 0;
                return false;
            }
            tb->wasm_count = TW_QUEUED;
            tw_pending[tw_npending].tb = tb;
            tw_pending[tw_npending].env = env;
            /* a threshold of 1 compiles at once, alone: the tests rely on it */
            if (++tw_npending < TW_BATCH && tci_wasm_threshold > 1) {
                return false;
            }
        }
        tw_compile_pending();
        if (!tb->wasm_fn) {
            return false;
        }
    }
    tw_entries++;
    *result = ((tci_wasm_fn)tb->wasm_fn)((uintptr_t)env, sp, (uintptr_t)tb_ptr);
    return true;
}
