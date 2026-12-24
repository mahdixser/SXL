# speedtest/histogram - hand-written x86-64: 64-bin histogram over 6M
# masked-LCG values.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .section .bss
    .align 16
bins:
    .space 512
    .section .rodata

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    push %r15
    lea bins(%rip), %rbx
    xor %r8, %r8
.Lz:
    movq $0, (%rbx,%r8,8)
    inc %r8
    cmp $64, %r8
    jb .Lz
    movabs $88172645463325252, %r8          # state
    xor %r9, %r9                            # i
    movabs $6000000, %r10
    movabs $1000000, %r11
.Lloop:
    movabs $6364136223846793005, %rax
    imul %r8, %rax
    movabs $1442695040888963407, %rdx
    add %rdx, %rax
    movabs $9223372036854775807, %rdx
    and %rdx, %rax
    mov %rax, %r8
    xor %rdx, %rdx
    div %r11                                # rdx = state % 1000000
    and $63, %rdx                           # % 64 (positive value)
    incq (%rbx,%rdx,8)
    inc %r9
    cmp %r10, %r9
    jb .Lloop
    # checksum: sum bins[i] * (i*i + 3)
    xor %r9, %r9
    xor %r12, %r12
.Lsum:
    mov (%rbx,%r9,8), %rax
    mov %r9, %rdx
    imul %r9, %rdx
    add $3, %rdx
    imul %rdx, %rax
    add %rax, %r12
    inc %r9
    cmp $64, %r9
    jb .Lsum
    lea fmt(%rip), %rdi
    mov %r12, %rsi
    xor %eax, %eax
    call printf
    xor %eax, %eax
    lea -24(%rbp), %rsp
    pop %r15
    pop %r12
    pop %rbx
    pop %rbp
    ret
