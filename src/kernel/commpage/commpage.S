# The 64-bit commpage (0x7fffffe00000, two pages), as native x86-64 code.
#
# Assembled once by tools/codegen/commpage.py into src/gen/commpage_image.inc;
# the .org directives put each routine at its 10.6 offset
# (xnu-1504.9.37 osfmk/i386/cpu_capabilities.h). Header fields (signature,
# version, capabilities) are filled in at run time.
#
# Hot routines run natively. They are atomic under emulation because guest
# threads switch only at traps or translation-block boundaries. Slow paths
# trap with Champagne's private trap class 0x7F: `mov eax, 0x7F0000nn;
# syscall`. The trap handler does not clobber rcx or r11 (the paths below
# rely on that); see src/kernel/commpage/commpage.h for the numbers.

    .intel_syntax noprefix
    .text

#define TRAP(n) mov eax, 0x7F000000 + n; syscall

    .org 0x000
    .ascii "commpage 64-bit"
    .byte 0

    .org 0x080          # compare_and_swap32: ZF reports the swap; eax holds the current value on failure
    mov eax, edi
    lock cmpxchg dword ptr [rdx], esi
    ret

    .org 0x0c0          # compare_and_swap64
    mov rax, rdi
    lock cmpxchg qword ptr [rdx], rsi
    ret

    .org 0x100          # enqueue(list, new, offset)
    TRAP(5)
    ret

    .org 0x140          # dequeue(list, offset)
    TRAP(6)
    ret

    .org 0x180          # memory barrier
    ret

    .org 0x1a0          # atomic_add32: lock xadd, returns the old value (Libc adds the amount)
    mov eax, edi
    lock xadd dword ptr [rsi], eax
    ret

    .org 0x1c0          # atomic_add64
    mov rax, rdi
    lock xadd qword ptr [rsi], rax
    ret

    .org 0x1e0          # cpu_number
    xor eax, eax
    ret

    .org 0x200          # mach_absolute_time (nanoseconds: the timebase is 1/1)
    TRAP(7)
    ret

    .org 0x220          # spin_lock_try: x86 spinlocks hold -1 when locked (CoreFoundation checks)
    mov edx, -1
    xor eax, eax
    lock cmpxchg dword ptr [rdi], edx
    sete al
    movzx eax, al
    ret

    .org 0x260          # spin_lock
1:  mov edx, -1
    xor eax, eax
    lock cmpxchg dword ptr [rdi], edx
    je 2f
    TRAP(1)             # spin_wait: park until the lock word changes
    jmp 1b
2:  ret

    .org 0x2a0          # spin_unlock
    mov dword ptr [rdi], 0
    ret

    .org 0x2c0          # pthread_getspecific: gs holds the pthread_t, tsd[] starts at 0x60
    mov rax, qword ptr gs:[0x60 + rdi*8]
    ret

    .org 0x2e0          # gettimeofday(tv): 0 on success
    TRAP(8)
    ret

    .org 0x4e0          # sys_dcache_flush
    ret

    .org 0x520          # sys_icache_invalidate
    ret

    .org 0x580          # pthread_self
    mov rax, qword ptr gs:[0x60]
    ret

    .org 0x5a0          # preempt (PFZ)
    ret

    .org 0x5c0          # relinquish
    TRAP(9)
    ret

    .org 0x5e0          # bit test-and-set: lock bts, old bit in CF
    lock bts dword ptr [rsi], edi
    ret

    .org 0x5f0          # bit test-and-clear
    lock btr dword ptr [rsi], edi
    ret

    .org 0x600          # bzero(p, n): up to 8 KB inline, larger in the kernel
    cmp rsi, 0x2000
    ja 3f
    mov rdx, rsi
    mov rcx, rsi
    shr rcx, 3
    xor eax, eax
    rep stosq
    mov rcx, rdx
    and ecx, 7
    rep stosb
    ret
3:  TRAP(2)
    ret

    .org 0x780          # bcopy(s, d, n)
    xchg rdi, rsi
    jmp Lmemmove        # L: assembler-local, so no relocation is left for a linker

    .org 0x7a0          # memmove(d, s, n) -> d: over 8 KB, or a backward overlap, in the kernel
Lmemmove:
    mov rax, rdi
    cmp rdx, 0x2000
    ja 5f
    mov r8, rdi
    sub r8, rsi
    cmp r8, rdx
    jb 5f
    mov rcx, rdx
    shr rcx, 3
    rep movsq
    mov rcx, rdx
    and ecx, 7
    rep movsb
    ret
5:  TRAP(3)
    ret

    .org 0x1000         # memset_pattern16/8/4 (pattern in xmm0)
    TRAP(10)
    ret

    .org 0x1200         # longcopy
    jmp Lmemmove

    .org 0x1600         # backoff (PFZ)
    ret

    .org 0x1680         # OSAtomicFifoEnqueue(list, new, offset)
    TRAP(11)
    ret

    .org 0x16c0         # OSAtomicFifoDequeue(list, offset)
    TRAP(12)
    ret

    .org 0x1700         # nanotime
    TRAP(7)
    ret

    .org 0x1780         # mutex_lock(lvalp, flags, mtid, mask, tidp, sysret): uncontended:
6:  mov eax, dword ptr [rdi]        # *lvalp = (lval + 0x100) | 1, *tidp = mtid, return 0
    test eax, ecx
    jnz 7f
    lea r10d, [rax + 0x100]
    or r10d, 1
    lock cmpxchg dword ptr [rdi], r10d
    jnz 6b
    mov qword ptr [r8], rdx
    xor eax, eax
    ret
7:  TRAP(4)             # mutex_wait: park until the lock bits clear
    jmp 6b

    .org 0x1fff
    .byte 0
