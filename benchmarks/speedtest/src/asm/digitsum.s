# speedtest/digitsum - hand-written x86-64: sum of decimal digits of
# every number from 1 to 2,000,000.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    xor %r9, %r9                        # total
    mov $1, %r10                        # i
    movabs $2000000, %r11
.Louter:
    mov %r10, %r8                       # m
.Linner:
    mov %r8, %rax
    xor %rdx, %rdx
    movabs $10, %rcx
    div %rcx
    add %rdx, %r9
    mov %rax, %r8
    test %r8, %r8
    jnz .Linner
    inc %r10
    cmp %r11, %r10
    jbe .Louter
    lea fmt(%rip), %rdi
    mov %r9, %rsi
    xor %eax, %eax
    call printf
    xor %eax, %eax
    pop %rbp
    ret
