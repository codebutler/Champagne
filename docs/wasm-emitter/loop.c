/* Kill-gate fixture: add rax,3; sub rcx,1; jnz, 2,000,003 times, one block chained to itself. */
#include <unicorn/unicorn.h>
#include <stdint.h>

static uc_engine *u;
static const uint8_t code[] = {0x48, 0x83, 0xc0, 3, 0x48, 0x83, 0xe9, 1, 0x75, 0xf6};

int prepare(void) {
    uint64_t n = 2000003;
    return uc_open(UC_ARCH_X86, UC_MODE_64, &u) || uc_mem_map(u, 0x100000, 4096, 7) ||
           uc_mem_write(u, 0x100000, code, sizeof code) || uc_reg_write(u, UC_X86_REG_RCX, &n);
}
int runloop(void) { return uc_emu_start(u, 0x100000, 0x100000 + sizeof code, 0, 0); }
int verify(void) {
    uint64_t x = 0, n = 1;
    uc_reg_read(u, UC_X86_REG_RAX, &x);
    uc_reg_read(u, UC_X86_REG_RCX, &n);
    uc_close(u);
    return n || x != 6000009ULL;
}
