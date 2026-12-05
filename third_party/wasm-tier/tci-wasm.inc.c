/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A WebAssembly tier above the TCG interpreter: the first step, for the
 * emitter's kill gate (docs/wasm-emitter.md).
 *
 * Included at the end of tcg/tci.c in the Emscripten build. A translation
 * block that has been entered tci_wasm_threshold times is translated from its
 * interpreter bytecode into one wasm function, instantiated synchronously
 * and called instead of being interpreted. Off unless uc_tci_wasm_tier() sets
 * a threshold.
 *
 * The function has the semantics of interpreting the same bytecode:
 *   f(env: i32, sp: i32) -> i64
 * with the 16 TCG registers in wasm locals. No TCG temporary lives across
 * blocks, so nothing is loaded on entry or written back on exit. The result
 * is the value of exit_tb, or 1 << 32 | bytecode address when a chained
 * goto_tb leads to another block, where the interpreter (or that block's own
 * function) continues. A goto_tb back to the block's own start is a wasm
 * loop. Every goto_tb reads its jump slot when it runs, so chaining and
 * unchaining need no invalidation.
 *
 * Helpers are called through the main module's table with the adapters'
 * uniform signature, softmmu loads and stores through the softmmu helpers
 * with theirs. Before a call through an adapter the code stores the op's
 * bytecode address in tci_tb_ptr (GETPC()); a softmmu helper gets the address
 * after its op as its return-address argument: the interpreter's values in
 * both cases. Guest state is written to env by the same stores in the same
 * order as when interpreted, so a helper that leaves by longjmp (a wasm
 * exception here) unwinds through the function and cpu_restore_state() finds
 * the guest instruction exactly as it does for interpreted code.
 *
 * Not here yet: several blocks per module, chaining inside wasm, an inline
 * softmmu fast path, the budget charged in generated code, eviction.
 */

#include <emscripten.h>
#include "exec/exec-all.h"         /* TranslationBlock */

unsigned tci_wasm_threshold;            /* block entries before compiling; 0 = off */
unsigned tci_wasm_compiled;             /* statistics */
unsigned tci_wasm_rejected;
uint64_t tci_wasm_entries;

void uc_tci_wasm_tier(unsigned threshold);
unsigned uc_tci_wasm_stat(int which);
void tci_wasm_reset(void);

typedef uint64_t (*tci_wasm_fn)(uint32_t env, uint32_t sp);

/* ---- table slots: stub functions already in the table, replaced by table.set ---- */

#define TW_SLOTS 256
#define TW_UNSET (2ull << 32)     /* result of a slot nothing was installed in */
/* Each stub returns its own value, so no tool can fold two of them into one table entry. */
#define TW_STUB(i) static uint64_t tw_stub_##i(uint32_t env, uint32_t sp) { return TW_UNSET | i; }
#define TW_STUBS16(p) TW_STUB(p##0) TW_STUB(p##1) TW_STUB(p##2) TW_STUB(p##3) TW_STUB(p##4) TW_STUB(p##5) \
    TW_STUB(p##6) TW_STUB(p##7) TW_STUB(p##8) TW_STUB(p##9) TW_STUB(p##a) TW_STUB(p##b) TW_STUB(p##c) \
    TW_STUB(p##d) TW_STUB(p##e) TW_STUB(p##f)
#define TW_REF16(p) tw_stub_##p##0, tw_stub_##p##1, tw_stub_##p##2, tw_stub_##p##3, tw_stub_##p##4, \
    tw_stub_##p##5, tw_stub_##p##6, tw_stub_##p##7, tw_stub_##p##8, tw_stub_##p##9, tw_stub_##p##a, \
    tw_stub_##p##b, tw_stub_##p##c, tw_stub_##p##d, tw_stub_##p##e, tw_stub_##p##f,
#define TW_ALL(X) X(0x0) X(0x1) X(0x2) X(0x3) X(0x4) X(0x5) X(0x6) X(0x7) X(0x8) X(0x9) X(0xa) X(0xb) \
    X(0xc) X(0xd) X(0xe) X(0xf)
TW_ALL(TW_STUBS16)
static tci_wasm_fn const tw_slots[TW_SLOTS] = { TW_ALL(TW_REF16) };
static unsigned tw_slots_used;

EM_JS_DEPS(tci_wasm_deps, "$wasmTable");
EM_JS(int, tci_wasm_install, (const uint8_t *bytes, int len, int slot), {
    try {
        var module = new WebAssembly.Module(HEAPU8.slice(bytes, bytes + len));
        var instance = new WebAssembly.Instance(module, { env: { memory: wasmMemory, table: wasmTable } });
        wasmTable.set(slot, instance.exports.f);
        return 0;
    } catch (e) {
        err('tci-wasm: ' + e);
        return -1;
    }
});

/* ---- per-block state: a direct-mapped table keyed by the bytecode address ---- */

#define TW_BLOCKS 4096
#define TW_NEVER  0xffffffffu
typedef struct {
    uint8_t *tb_ptr;
    uint32_t count;             /* entries so far, or TW_NEVER */
    tci_wasm_fn fn;
} TwBlock;
static TwBlock tw_blocks[TW_BLOCKS];

void uc_tci_wasm_tier(unsigned threshold)
{
    tci_wasm_threshold = threshold;
}

unsigned uc_tci_wasm_stat(int which)
{
    return which == 0 ? tci_wasm_compiled : which == 1 ? tci_wasm_rejected : (unsigned)tci_wasm_entries;
}

/* The code buffer was reset or released: no bytecode address means what it did. */
void tci_wasm_reset(void)
{
    memset(tw_blocks, 0, sizeof(tw_blocks));
    tw_slots_used = 0;          /* a slot's old function is replaced when the slot is reused */
}

/* ---- wasm encoding ---- */

enum {
    W_unreachable = 0x00, W_block = 0x02, W_loop = 0x03, W_if = 0x04, W_end = 0x0b, W_br = 0x0c,
    W_br_if = 0x0d, W_return = 0x0f, W_call_indirect = 0x11,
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
/* Locals: 0 env, 1 sp (parameters), 2..17 the TCG registers, then scratch. */
#define L_ENV 0
#define L_SP 1
#define L_REG(r) (2 + (r))
#define L_T64 18
#define L_T32 19

typedef struct {
    uint8_t *buf;
    size_t pos, cap;
    bool ok;                    /* false: unsupported bytecode or no room */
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
static void tw_mem(Tw *w, uint8_t op, unsigned align) { tw8(w, op); tw_uleb(w, align); tw_uleb(w, 0); }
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
    }
}
static void tw_w32(Tw *w, unsigned r) { tw8(w, W_i64_extend_i32_u); tw_w64(w, r); }

/* Push the host address base + offset of a load or store (i32). */
static void tw_host_addr(Tw *w, uint8_t **p)
{
    tw_r32(w, p);
    tw_k32(w, tci_read_s32(p));
    tw8(w, W_i32_add);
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

static void tw_qemu_ld(Tw *w, uint8_t **p, bool is64)
{
    unsigned r = *(*p)++;
    unsigned addr = *(*p)++;
    TCGMemOpIdx oi = tci_read_i(p);
    MemOp op = get_memop(oi) & (MO_BSWAP | MO_SSIZE);
    uintptr_t fn;
    uint8_t ext = 0;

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
    tw_get(w, L_ENV);
    tw_get(w, L_REG(addr));
    tw_k32(w, oi);
    tw_k32(w, (uintptr_t)*p);           /* the interpreter's return address for this op */
    tw_call(w, TY_LD, fn);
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

    if (!tw_reg_ok(w, val) || !tw_reg_ok(w, addr) || (!is64 && op == MO_LEQ)) {
        w->ok = false;
        return;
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
    tw_k32(w, (uintptr_t)*p);
    switch (op) {
    case MO_UB:   tw_call(w, TY_ST32, (uintptr_t)helper_ret_stb_mmu); break;
    case MO_LEUW: tw_call(w, TY_ST32, (uintptr_t)helper_le_stw_mmu); break;
    case MO_LEUL: tw_call(w, TY_ST32, (uintptr_t)helper_le_stl_mmu); break;
    case MO_LEQ:  tw_call(w, TY_ST64, (uintptr_t)helper_le_stq_mmu); break;
    default:
        w->ok = false;
    }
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
        }

        switch (opc) {
        case INDEX_op_call:
            if (*p++ != TCG_CONST) {
                w->ok = false;
                break;
            }
            label = tci_read_i(&p);
            /* GETPC() of the helper: this op, as tcg_qemu_tb_exec sets it. */
            tw_k32(w, (uintptr_t)&tci_tb_ptr);
            tw_k32(w, (uintptr_t)op_start);
            tw_mem(w, W_i32_store, 2);
            tw_get(w, L_REG(TCG_REG_R0));
            tw_get(w, L_REG(TCG_REG_R1));
            tw_get(w, L_REG(TCG_REG_R2));
            tw_get(w, L_REG(TCG_REG_R3));
            tw_get(w, L_REG(TCG_REG_R5));
            tw_get(w, L_REG(TCG_REG_R6));
            tw_call(w, TY_HELPER, label);
            tw_set(w, L_REG(TCG_REG_R0));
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
            tw_k64(w, tci_read_i32(&p));
            tw_w64(w, r);
            break;
        case INDEX_op_mov_i64:
            r = *p++;
            tw_r64(w, &p);
            tw_w64(w, r);
            break;
        case INDEX_op_movi_i64:
            r = *p++;
            tw_k64(w, tci_read_i64(&p));
            tw_w64(w, r);
            break;

        /* Host loads and stores (env, the spill frame). */
        case INDEX_op_ld8u_i32:
        case INDEX_op_ld8u_i64:
            r = *p++;
            tw_host_addr(w, &p);
            tw_mem(w, W_i64_load8_u, 0);
            tw_w64(w, r);
            break;
        case INDEX_op_ld16u_i64:
            r = *p++;
            tw_host_addr(w, &p);
            tw_mem(w, W_i64_load16_u, 0);
            tw_w64(w, r);
            break;
        case INDEX_op_ld_i32:
        case INDEX_op_ld32u_i64:
            r = *p++;
            tw_host_addr(w, &p);
            tw_mem(w, W_i64_load32_u, 0);
            tw_w64(w, r);
            break;
        case INDEX_op_ld32s_i64:
            r = *p++;
            tw_host_addr(w, &p);
            tw_mem(w, W_i64_load32_s, 0);
            tw_w64(w, r);
            break;
        case INDEX_op_ld_i64:
            r = *p++;
            tw_host_addr(w, &p);
            tw_mem(w, W_i64_load, 0);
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
            tw_host_addr(w, &p);
            tw_get(w, L_REG(r));
            tw_mem(w, opc == INDEX_op_st_i64 ? W_i64_store :
                      opc == INDEX_op_st_i32 || opc == INDEX_op_st32_i64 ? W_i64_store32 :
                      opc == INDEX_op_st8_i32 || opc == INDEX_op_st8_i64 ? W_i64_store8 : W_i64_store16, 0);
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
            tw_k64(w, (uint32_t)*(uint64_t *)p);
            tw8(w, W_return);
            p += 8;
            break;
        case INDEX_op_goto_tb:
            /* The jump slot is read each time, as the interpreter reads it. */
            slot = (uintptr_t)QEMU_ALIGN_PTR_UP(p, 4);
            tw_k32(w, slot);
            tw_mem(w, W_i32_load, 2);
            tw_tee(w, L_T32);
            tw8(w, W_if);
            tw8(w, W_void);
            /* chained to this block's own start: loop */
            tw_get(w, L_T32);
            tw_k32(w, (uintptr_t)start - (slot + 4));
            tw8(w, W_i32_eq);
            tw8(w, W_br_if);
            tw_uleb(w, 1 + (ls->n - ls->closed));
            /* chained elsewhere: continue there */
            tw_get(w, L_T32);
            tw_k32(w, slot + 4);
            tw8(w, W_i32_add);
            tw8(w, W_i64_extend_i32_u);
            tw_k64(w, 1ull << 32);
            tw8(w, W_i64_or);
            tw8(w, W_return);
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

static uint8_t tw_code[64 * 1024];

/* Translate and install the block whose bytecode starts at tb_ptr. */
static tci_wasm_fn tw_compile(CPUArchState *env, uint8_t *tb_ptr)
{
    static const uint8_t head[] = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        /* types */
        0x01, 41, 0x05,
        0x60, 0x02, W_i32, W_i32, 0x01, W_i64,                                  /* TY_F */
        0x60, 0x06, W_i64, W_i64, W_i64, W_i64, W_i64, W_i64, 0x01, W_i64,       /* TY_HELPER */
        0x60, 0x04, W_i32, W_i64, W_i32, W_i32, 0x01, W_i64,                     /* TY_LD */
        0x60, 0x05, W_i32, W_i64, W_i32, W_i32, W_i32, 0x00,                     /* TY_ST32 */
        0x60, 0x05, W_i32, W_i64, W_i64, W_i32, W_i32, 0x00,                     /* TY_ST64 */
        /* imports: env.memory, env.table */
        0x02, 29, 0x02,
        0x03, 'e', 'n', 'v', 0x06, 'm', 'e', 'm', 'o', 'r', 'y', 0x02, 0x00, 0x00,
        0x03, 'e', 'n', 'v', 0x05, 't', 'a', 'b', 'l', 'e', 0x01, 0x70, 0x00, 0x00,
        /* one function of TY_F, exported as "f" */
        0x03, 0x02, 0x01, TY_F,
        0x07, 0x05, 0x01, 0x01, 'f', 0x00, 0x00,
    };
    TranslationBlock *tb = tcg_tb_lookup(env_cpu(env)->uc->tcg_ctx, (uintptr_t)tb_ptr);
    Tw body = { tw_code + 1024, 0, sizeof(tw_code) - 1024, true };
    Tw mod = { tw_code, 0, 1024, true };
    TwLabels labels = { .n = 0 };
    unsigned slot;

    if (!tb || tb->tc.ptr != tb_ptr || tw_slots_used == TW_SLOTS) {
        return NULL;
    }
    /* locals: 16 registers and a scratch i64, a scratch i32 */
    tw_uleb(&body, 2);
    tw_uleb(&body, 17); tw8(&body, W_i64);
    tw_uleb(&body, 1); tw8(&body, W_i32);
    tw_get(&body, L_ENV); tw8(&body, W_i64_extend_i32_u); tw_set(&body, L_REG(TCG_AREG0));
    tw_get(&body, L_SP); tw8(&body, W_i64_extend_i32_u); tw_set(&body, L_REG(TCG_REG_CALL_STACK));
    tw_block(&body, tb_ptr, tb_ptr + tb->tc.size, &labels, true);
    if (body.ok) {
        tw_block(&body, tb_ptr, tb_ptr + tb->tc.size, &labels, false);
    }
    tw8(&body, W_end);
    if (!body.ok) {
        return NULL;
    }
    tw_bytes(&mod, head, sizeof(head));
    tw8(&mod, 0x0a);                                    /* code section */
    {
        Tw size = { (uint8_t[8]){ 0 }, 0, 8, true };
        tw_uleb(&size, body.pos);
        tw_uleb(&mod, 1 + size.pos + body.pos);
        tw_uleb(&mod, 1);
        tw_uleb(&mod, body.pos);
    }
    if (!mod.ok) {
        return NULL;
    }
    memmove(tw_code + mod.pos, body.buf, body.pos);
    slot = tw_slots_used;
    if (tci_wasm_install(tw_code, mod.pos + body.pos, (uintptr_t)tw_slots[slot]) != 0) {
        return NULL;
    }
    tw_slots_used++;
    tci_wasm_compiled++;
    return tw_slots[slot];
}

/*
 * A block is being entered at tb_ptr (from cpu_tb_exec or through a chained
 * goto_tb). If it has compiled code, or becomes hot now, run it: *result is
 * then what the function returned. Otherwise count the entry.
 */
static __attribute__((noinline)) bool tci_wasm_enter(CPUArchState *env, uint8_t *tb_ptr, uintptr_t sp,
                                                    uint64_t *result)
{
    TwBlock *b = &tw_blocks[((uintptr_t)tb_ptr >> 4) & (TW_BLOCKS - 1)];

    if (b->tb_ptr != tb_ptr) {
        if (b->fn) {
            return false;       /* a compiled block keeps its place (no eviction yet) */
        }
        b->tb_ptr = tb_ptr;
        b->count = 0;
    }
    if (!b->fn) {
        if (b->count == TW_NEVER || ++b->count < tci_wasm_threshold) {
            return false;
        }
        b->fn = tw_compile(env, tb_ptr);
        if (!b->fn) {
            b->count = TW_NEVER;
            tci_wasm_rejected++;
            return false;
        }
    }
    tci_wasm_entries++;
    *result = b->fn((uintptr_t)env, sp);
    return true;
}
