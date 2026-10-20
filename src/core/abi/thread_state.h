// Darwin's x86-64 thread state (mach/i386/_structs.h): the one format every
// guest thread is stored in, shared by the CPU backends, thread_get_state /
// thread_set_state, signal frames and crash reports.
#pragma once

#include <cstddef>
#include <cstdint>

namespace champagne::abi {

struct x86_thread_state64 {             // x86_THREAD_STATE64 (flavor 4), 21 words
    uint64_t rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, rflags, cs, fs, gs;
};
static_assert(sizeof(x86_thread_state64) == 168);

struct mmst_reg {
    uint8_t mmst_reg[10];
    uint8_t mmst_rsrv[6];
};
struct xmm_reg {
    uint8_t xmm_reg[16];
};

struct x86_float_state64 {              // x86_FLOAT_STATE64 (flavor 5): an FXSAVE image
    int32_t fpu_reserved[2];
    uint16_t fpu_fcw;
    uint16_t fpu_fsw;
    uint8_t fpu_ftw;
    uint8_t fpu_rsrv1;
    uint16_t fpu_fop;
    uint32_t fpu_ip;
    uint16_t fpu_cs;
    uint16_t fpu_rsrv2;
    uint32_t fpu_dp;
    uint16_t fpu_ds;
    uint16_t fpu_rsrv3;
    uint32_t fpu_mxcsr;
    uint32_t fpu_mxcsrmask;
    mmst_reg fpu_stmm[8];
    xmm_reg fpu_xmm[16];
    uint8_t fpu_rsrv4[6 * 16];
    int32_t fpu_reserved1;
};
static_assert(sizeof(x86_float_state64) == 524);
static_assert(offsetof(x86_float_state64, fpu_stmm) == 40);
static_assert(offsetof(x86_float_state64, fpu_xmm) == 168);

struct x86_exception_state64 {          // x86_EXCEPTION_STATE64 (flavor 6)
    uint16_t trapno;
    uint16_t cpu;
    uint32_t err;
    uint64_t faultvaddr;
};

enum ThreadStateFlavor : int {
    x86_THREAD_STATE32 = 1, x86_FLOAT_STATE32 = 2, x86_EXCEPTION_STATE32 = 3,
    x86_THREAD_STATE64 = 4, x86_FLOAT_STATE64 = 5, x86_EXCEPTION_STATE64 = 6,
    x86_THREAD_STATE = 7, x86_FLOAT_STATE = 8, x86_EXCEPTION_STATE = 9,
    x86_DEBUG_STATE32 = 10, x86_DEBUG_STATE64 = 11, x86_DEBUG_STATE = 12,
};

constexpr uint64_t kRflagsCarry = 1;
constexpr uint64_t kRflagsZero = 1 << 6;
constexpr uint64_t kRflagsDefault = 0x202;     // IF and the reserved bit

}  // namespace champagne::abi
