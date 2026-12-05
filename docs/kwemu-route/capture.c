/* Runs work.bin on native Unicorn (AArch64 TCG backend), then dumps everything a
 * standalone AArch64 emulator needs to replay the warm, chained code buffer:
 * the CPU object (env + TLB descriptors), the TLB tables, the code buffer and
 * guest RAM, all at their native addresses. Built against Unicorn internals. */
#include "qemu/osdep.h"
#include "hw/core/cpu.h"
#include "exec/exec-all.h"
#include "tcg/tcg.h"
#include "uc_priv.h"
#include "cpu.h"
#include <sys/resource.h>
#include <time.h>

#define BASE 0x100000ULL
#define SIZE 0x100000ULL
#define DATA 0x110000ULL
#define STACK 0x1f0000ULL
#define UNTIL 0x100ff0ULL

extern void helper_check_exit_request_x86_64(void);
extern void helper_lookup_tb_ptr_x86_64(void);
static FILE *man, *blob;
static size_t blob_off;

static void region(const char *name, const void *p, size_t n) {
    fprintf(man, "region %s %p %zu %zu\n", name, p, n, blob_off);
    fwrite(p, 1, n, blob);
    blob_off += n;
}
static gboolean each_tb(gpointer key, gpointer value, gpointer arg) {
    TranslationBlock *tb = value;
    fprintf(man, "tb %llx %p %zu %u %x\n", (unsigned long long)tb->pc, tb->tc.ptr, (size_t)tb->tc.size, tb->icount, tb->flags);
    return false;
}
static double cpu_s(void) {
    struct rusage u; getrusage(RUSAGE_SELF, &u);
    return u.ru_utime.tv_sec + u.ru_stime.tv_sec + 1e-6 * (u.ru_utime.tv_usec + u.ru_stime.tv_usec);
}
static uint8_t *ram, *image;
static uint64_t rounds;
static void reset(uc_engine *u) {
    memcpy(ram, image, SIZE);
    uint64_t rdi = DATA, rsp = STACK, zero = 0;
    *(uint64_t *)(ram + (STACK - BASE)) = UNTIL;
    uc_reg_write(u, UC_X86_REG_RDI, &rdi); uc_reg_write(u, UC_X86_REG_RSI, &rounds);
    uc_reg_write(u, UC_X86_REG_RSP, &rsp); uc_reg_write(u, UC_X86_REG_RAX, &zero);
    uc_reg_write(u, UC_X86_REG_RBP, &zero);
}
static uint64_t n_insn, n_block;
static void on_code(uc_engine *u, uint64_t a, uint32_t s, void *d) { n_insn++; }
static void on_block(uc_engine *u, uint64_t a, uint32_t s, void *d) { n_block++; }

int main(int argc, char **argv) {
    rounds = argc > 1 ? strtoull(argv[1], 0, 0) : 20;
    int counting = argc > 2;
    if (posix_memalign((void **)&ram, 16384, SIZE)) return 1;
    image = calloc(1, SIZE);
    FILE *f = fopen("work.text", "rb");
    if (!f || fread(image, 1, 4096 - 16, f) <= 0) return 1;
    fclose(f);
    uc_engine *u; uint64_t rax = 0;
    if (uc_open(UC_ARCH_X86, UC_MODE_64, &u) || uc_mem_map_ptr(u, BASE, SIZE, 7, ram)) return 2;
    if (counting) {
        uc_hook h1, h2;
        uc_hook_add(u, &h1, UC_HOOK_CODE, on_code, 0, 1, 0);
        uc_hook_add(u, &h2, UC_HOOK_BLOCK, on_block, 0, 1, 0);
        reset(u);
        if (uc_emu_start(u, BASE, UNTIL, 0, 0)) return 3;
        uc_reg_read(u, UC_X86_REG_RAX, &rax);
        printf("{\"rounds\":%llu,\"x86\":%llu,\"blocks\":%llu,\"result\":\"%llu\"}\n", (unsigned long long)rounds,
               (unsigned long long)n_insn, (unsigned long long)n_block, (unsigned long long)rax);
        return 0;
    }
    reset(u);
    if (uc_emu_start(u, BASE, UNTIL, 0, 0)) return 3;      /* warm: translate, chain, fill the TLB */
    uc_reg_read(u, UC_X86_REG_RAX, &rax);
    uint64_t expect = rax;

    reset(u);                                               /* start state, warm caches */
    X86CPU *cpu = X86_CPU(u->cpu);
    CPUX86State *env = &cpu->env;
    TCGContext *s = u->tcg_ctx;
    man = fopen("replay.txt", "w"); blob = fopen("replay.bin", "wb");
    fprintf(man, "rounds %llu\nresult %llu\nentry %llx\nuntil %llx\n", (unsigned long long)rounds, (unsigned long long)expect,
            (unsigned long long)BASE, (unsigned long long)UNTIL);
    fprintf(man, "env %p\nuc %p\nepilogue %p\nret %p\nprologue %p\n", (void *)env, (void *)u, s->code_gen_epilogue, s->tb_ret_addr, s->code_gen_prologue);
    fprintf(man, "helper_check_exit_request %p\nhelper_lookup_tb_ptr %p\nanchor_main %p\n", (void *)helper_check_exit_request_x86_64,
            (void *)helper_lookup_tb_ptr_x86_64, (void *)main);
    fprintf(man, "helper_stq %p\nhelper_stl %p\nhelper_stw %p\nhelper_stb %p\n", (void *)helper_le_stq_mmu, (void *)helper_le_stl_mmu, (void *)helper_le_stw_mmu, (void *)helper_ret_stb_mmu);
    fprintf(man, "off_eip %zu\noff_rax %zu\noff_rsp %zu\noff_cc_op %zu\n", offsetof(CPUX86State, eip), offsetof(CPUX86State, regs[R_EAX]),
            offsetof(CPUX86State, regs[R_ESP]), offsetof(CPUX86State, cc_op));
    fprintf(man, "ram_guest %llx\nram_host %p\n", (unsigned long long)BASE, (void *)ram);
    region("cpu", cpu, sizeof *cpu);
    for (int i = 0; i < NB_MMU_MODES; i++) {
        CPUTLBDescFast *fast = &env_tlb(env)->f[i];
        size_t n = fast->mask + (1 << CPU_TLB_ENTRY_BITS), valid = 0;
        for (size_t k = 0; k < n / sizeof(CPUTLBEntry); k++) valid += fast->table[k].addr_read != -1;
        fprintf(man, "tlb %d %p %zu valid %zu\n", i, (void *)fast->table, n, valid);
        char name[16]; snprintf(name, sizeof name, "tlb%d", i);
        region(name, fast->table, n);
    }
    region("code", s->code_gen_buffer, (char *)s->code_gen_ptr - (char *)s->code_gen_buffer);
    region("ram", ram, SIZE);
    tcg_tb_foreach(s, each_tb, NULL);
    fclose(man); fclose(blob);

    double c = cpu_s(); uint64_t w = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    if (uc_emu_start(u, BASE, UNTIL, 0, 0)) return 4;      /* timed native run from the dumped state */
    double use = cpu_s() - c, wall = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - w) * 1e-9;
    uc_reg_read(u, UC_X86_REG_RAX, &rax);
    double load[3]; getloadavg(load, 3);
    printf("{\"mode\":\"native\",\"rounds\":%llu,\"load\":%.2f,\"cpu\":%.6f,\"wall\":%.6f,\"ok\":%d,\"result\":\"%llu\"}\n",
           (unsigned long long)rounds, load[0], use, wall, rax == expect, (unsigned long long)rax);
    return rax != expect;
}
