# speedtest/primes_trial - hand-written x86-64: trial-division prime
# count below 250,000 (6k+-1 wheel, same algorithm as the other ports).
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    xor %r9, %r9                        # count
    xor %r10, %r10                      # i
    movabs $250000, %r11
.Lloop:
    mov %r10, %rdi
    call isprime
    test %al, %al
    jz .Lskip
    inc %r9
.Lskip:
    inc %r10
    cmp %r11, %r10
    jb .Lloop
    lea fmt(%rip), %rdi
    mov %r9, %rsi
    xor %eax, %eax
    call printf
    xor %eax, %eax
    lea -16(%rbp), %rsp
    pop %r12
    pop %rbx
    pop %rbp
    ret

# isprime: n in %rdi -> %al = 1/0
isprime:
    cmp $2, %rdi
    jl .Lno
    test $1, %dil
    jz .Leven
    jmp .Lchk3
.Leven:
    cmp $2, %rdi
    je .Lyes
    jmp .Lno
.Lchk3:
    mov %rdi, %rax
    xor %rdx, %rdx
    movabs $3, %rcx
    div %rcx
    test %rdx, %rdx
    jnz .Lchk5
    cmp $3, %rdi
    je .Lyes
    jmp .Lno
.Lchk5:
    movabs $5, %r8                      # d
.Ldloop:
    mov %r8, %rax
    mul %r8                             # d*d (low 64 bits, d < 500)
    cmp %rdi, %rax
    ja .Lyes
    mov %rdi, %rax
    xor %rdx, %rdx
    div %r8
    test %rdx, %rdx
    jz .Lno
    add $2, %r8
    mov %rdi, %rax
    xor %rdx, %rdx
    div %r8
    test %rdx, %rdx
    jz .Lno
    add $4, %r8
    jmp .Ldloop
.Lyes:
    mov $1, %eax
    ret
.Lno:
    xor %eax, %eax
    ret
