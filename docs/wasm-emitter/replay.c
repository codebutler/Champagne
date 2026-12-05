/* The guest workload of work.c (hash table, list walk, quicksort, byte loops, calls) on Unicorn, public API only. */
#include <unicorn/unicorn.h>
#include <stdint.h>
#include <string.h>
#include "work_text.h"
static uc_engine *u;
static void reset(uint64_t rounds) {
    static uint8_t zero[0x2a000];
    uint64_t rdi = 0x110000, rsp = 0x1f0000, until = 0x100ff0, z = 0;
    uc_mem_write(u, 0x110000, zero, sizeof zero);
    uc_mem_write(u, rsp, &until, 8);
    uc_reg_write(u, UC_X86_REG_RDI, &rdi); uc_reg_write(u, UC_X86_REG_RSI, &rounds);
    uc_reg_write(u, UC_X86_REG_RSP, &rsp); uc_reg_write(u, UC_X86_REG_RAX, &z); uc_reg_write(u, UC_X86_REG_RBP, &z);
}
int prepare(uint32_t rounds) {
    if (uc_open(UC_ARCH_X86, UC_MODE_64, &u) || uc_mem_map(u, 0x100000, 0x100000, 7) || uc_mem_write(u, 0x100000, work_text, work_text_len)) return 1;
    reset(rounds);
    if (uc_emu_start(u, 0x100000, 0x100ff0, 0, 0)) return 2;   /* warm, as the capture does */
    reset(rounds);
    return 0;
}
int runloop(void) { return uc_emu_start(u, 0x100000, 0x100ff0, 0, 0); }
double result(void) { uint64_t x = 0; uc_reg_read(u, UC_X86_REG_RAX, &x); return (double)(x >> 32) * 4294967296.0 + (double)(uint32_t)x; }
uint32_t result_lo(void) { uint64_t x = 0; uc_reg_read(u, UC_X86_REG_RAX, &x); return (uint32_t)x; }
uint32_t result_hi(void) { uint64_t x = 0; uc_reg_read(u, UC_X86_REG_RAX, &x); return (uint32_t)(x >> 32); }
