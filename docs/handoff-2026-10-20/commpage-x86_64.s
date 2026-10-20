    .intel_syntax noprefix
    .text
# placeholders: 0x7FAA00nn = trap for slow path nn (patched at install)
_cas32: mov eax, edi
    lock cmpxchg dword ptr [rdx], esi
    ret
_cas64: mov rax, rdi
    lock cmpxchg qword ptr [rdx], rsi
    ret
_add32: mov eax, edi
    lock xadd dword ptr [rsi], eax
    ret
_add64: mov rax, rdi
    lock xadd qword ptr [rsi], rax
    ret
_cpu_number: xor eax, eax
    ret
_spin_try: mov edx, -1
    xor eax, eax
    lock cmpxchg dword ptr [rdi], edx
    sete al
    movzx eax, al
    ret
_spin_lock:
1:  mov edx, -1
    xor eax, eax
    lock cmpxchg dword ptr [rdi], edx
    je 2f
    mov eax, 0x7FAA0001
    syscall
    jmp 1b
2:  ret
_spin_unlock: mov dword ptr [rdi], 0
    ret
_getspecific: mov rax, qword ptr gs:[0x60 + rdi*8]
    ret
_pthread_self: mov rax, qword ptr gs:[0x60]
    ret
_bts: lock bts dword ptr [rsi], edi
    ret
_btc: lock btr dword ptr [rsi], edi
    ret
_bzero: cmp rsi, 0x2000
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
3:  mov eax, 0x7FAA0002
    syscall
    ret
_bcopy: xchg rdi, rsi
    .byte 0xeb, 0x00
_memmove: mov rax, rdi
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
5:  mov eax, 0x7FAA0003
    syscall
    ret
_mutex_lock:
6:  mov eax, dword ptr [rdi]
    test eax, ecx
    jnz 7f
    lea r10d, [rax + 0x100]
    or r10d, 1
    lock cmpxchg dword ptr [rdi], r10d
    jnz 6b
    mov qword ptr [r8], rdx
    xor eax, eax
    ret
7:  mov eax, 0x7FAA0004
    syscall
    jmp 6b
