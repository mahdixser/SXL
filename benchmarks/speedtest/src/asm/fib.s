# speedtest/fib - hand-written x86-64: naive recursive fib(35).
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    mov $35, %edi
    call fib
    mov %rax, %rsi
    lea fmt(%rip), %rdi
    xor %eax, %eax
    call printf
    xor %eax, %eax
    pop %rbp
    ret

    .globl fib
fib:
    cmp $2, %rdi
    jl .Lbase
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12                           # rsp 16-aligned before calls
    mov %rdi, %rbx
    lea -1(%rbx), %rdi
    call fib
    mov %rax, %r12
    lea -2(%rbx), %rdi
    call fib
    add %r12, %rax
    lea -16(%rbp), %rsp
    pop %r12
    pop %rbx
    pop %rbp
    ret
.Lbase:
    mov %rdi, %rax
    ret
