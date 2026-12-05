/* Stand-in for helper_lookup_tb_ptr as guest AArch64 code: env->eip -> tb->tc.ptr
 * through a direct-mapped table at a fixed address; a miss returns the epilogue. */
typedef unsigned long u64;
struct ent { u64 pc; u64 ptr; };
#define TABLE ((struct ent *)0x400000000000UL)
u64 lookup(char *env) {
    u64 pc = *(u64 *)(env + 128);
    struct ent *e = &TABLE[pc & 4095];
    return e->pc == pc ? e->ptr : TABLE[4096].ptr;
}
