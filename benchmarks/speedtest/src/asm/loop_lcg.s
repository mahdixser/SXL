# speedtest/loop_lcg - hand-written x86-64 (System V ABI).
# 30M iterations of the masked 63-bit LCG plus a sum of ((s>>33)&127).
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    movabs $88172645463325252, %r8      # state
    xor %r9, %r9                        # total
    movabs $30000000, %rcx
.Lloop:
    movabs $6364136223846793005, %rax
    imul %r8, %rax
    movabs $1442695040888963407, %rdx
    add %rdx, %rax
    movabs $9223372036854775807, %rdx
    and %rdx, %rax                      # state = (state*A + C) & mask
    mov %rax, %r8
    shr $33, %rax
    and $127, %rax
    add %rax, %r9
    dec %rcx
    jnz .Lloop
    lea fmt(%rip), %rdi
    mov %r9, %rsi
    xor %eax, %eax
    call printf
    xor %eax, %eax
    pop %rbp
    ret
