/*
 * Loop fixtures: 2,000,003 iterations of a three-instruction loop.
 *   0  add rax,3; sub rcx,1; jnz           one block chained to itself (the kill gate)
 *   1  add rax,3; jmp +0; sub rcx,1; jnz    two blocks chained to each other: the same work
 *                                           plus two block transfers per iteration
 */
#include <unicorn/unicorn.h>
#include <stdint.h>

static uc_engine *u;
static const uint8_t one[] = {0x48, 0x83, 0xc0, 3, 0x48, 0x83, 0xe9, 1, 0x75, 0xf6};
static const uint8_t two[] = {0x48, 0x83, 0xc0, 3, 0xeb, 0x00, 0x48, 0x83, 0xe9, 1, 0x75, 0xf4};
static unsigned size;

int prepare(int variant) {
    uint64_t n = 2000003;
    const uint8_t *code = variant ? two : one;
    size = variant ? sizeof two : sizeof one;
    return uc_open(UC_ARCH_X86, UC_MODE_64, &u) || uc_mem_map(u, 0x100000, 4096, 7) ||
           uc_mem_write(u, 0x100000, code, size) || uc_reg_write(u, UC_X86_REG_RCX, &n);
}
int runloop(void) { return uc_emu_start(u, 0x100000, 0x100000 + size, 0, 0); }
int verify(void) {
    uint64_t x = 0, n = 1;
    uc_reg_read(u, UC_X86_REG_RAX, &x);
    uc_reg_read(u, UC_X86_REG_RCX, &n);
    uc_close(u);
    return n || x != 6000009ULL;
}
