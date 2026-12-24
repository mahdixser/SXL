# speedtest/popcount - hand-written x86-64: multiply-free SWAR popcount
# over 5M masked-LCG values.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12                           # 3 pushes after entry: rsp stays 16-aligned
    movabs $88172645463325252, %r8      # state
    xor %r9, %r9                        # total
    movabs $5000000, %r12               # loop counter
.Lloop:
    movabs $6364136223846793005, %rax
    imul %r8, %rax
    movabs $1442695040888963407, %rdx
    add %rdx, %rax
    movabs $9223372036854775807, %rdx
    and %rdx, %rax
    mov %rax, %r8                       # new state
    mov %rax, %r10                      # v
    # v = v - ((v >> 1) & 0x5555555555555555)
    mov %r10, %rcx
    shr $1, %rcx
    movabs $6148914691236517205, %rdx
    and %rdx, %rcx
    sub %rcx, %r10
    # v = (v & 0x3333...) + ((v >> 2) & 0x3333...)
    movabs $3689348814741910323, %rdx
    mov %r10, %rcx
    and %rdx, %rcx
    mov %r10, %rax
    shr $2, %rax
    and %rdx, %rax
    add %rax, %rcx
    # v = (v + (v >> 4)) & 0x0f0f...
    mov %rcx, %rax
    shr $4, %rax
    add %rax, %rcx
    movabs $1085102592524099072, %rdx
    and %rdx, %rcx
    # c = sum of the 8 bytes of v
    mov %rcx, %rbx
    and $255, %ebx
    mov %rcx, %rax
    shr $8, %rax
    and $255, %eax
    add %rax, %rbx
    mov %rcx, %rax
    shr $16, %rax
    and $255, %eax
    add %rax, %rbx
    mov %rcx, %rax
    shr $24, %rax
    and $255, %eax
    add %rax, %rbx
    mov %rcx, %rax
    shr $32, %rax
    and $255, %eax
    add %rax, %rbx
    mov %rcx, %rax
    shr $40, %rax
    and $255, %eax
    add %rax, %rbx
    mov %rcx, %rax
    shr $48, %rax
    and $255, %eax
    add %rax, %rbx
    mov %rcx, %rax
    shr $56, %rax
    and $255, %eax
    add %rax, %rbx
    add %rbx, %r9
    dec %r12
    jnz .Lloop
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
