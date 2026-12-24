# speedtest/movavg - hand-written x86-64: naive 16-window moving average
# over 3M doubles (strict add order, no running-sum shortcut).
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"
d1000:
    .double 1000.0

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    push %r15
    movabs $24000000, %rdi                   # 3M * 8
    call malloc
    mov %rax, %rbx                           # xs
    movabs $88172645463325252, %r8
    movabs $2000000, %r11
    xor %r9, %r9
.Lfill:
    movabs $6364136223846793005, %rax
    imul %r8, %rax
    movabs $1442695040888963407, %rdx
    add %rdx, %rax
    movabs $9223372036854775807, %rdx
    and %rdx, %rax
    mov %rax, %r8
    xor %rdx, %rdx
    div %r11
    cvtsi2sd %rdx, %xmm0
    movsd d1000(%rip), %xmm3
    divsd %xmm3, %xmm0
    subsd %xmm3, %xmm0
    movsd %xmm0, (%rbx,%r9,8)
    inc %r9
    cmp $3000000, %r9
    jb .Lfill
    # --- moving average, window 16
    xorpd %xmm2, %xmm2                       # acc
    movabs $16, %r12
    cvtsi2sd %r12, %xmm3                     # fw = 16.0
    movabs $16, %r10                         # i
.Louter:
    xorpd %xmm1, %xmm1                       # s
    mov %r10, %r15
    sub $16, %r15                            # kk = i - 16
.Linner:
    addsd (%rbx,%r15,8), %xmm1
    inc %r15
    cmp %r10, %r15
    jb .Linner
    divsd %xmm3, %xmm1
    addsd %xmm1, %xmm2
    inc %r10
    cmp $3000000, %r10
    jb .Louter
    mulsd d1000(%rip), %xmm2
    cvttsd2si %xmm2, %rdi
    call .safe_mod
    mov %rax, %rsi
    lea fmt(%rip), %rdi
    xor %eax, %eax
    call printf
    xor %eax, %eax
    lea -24(%rbp), %rsp
    pop %r15
    pop %r12
    pop %rbx
    pop %rbp
    ret

.safe_mod:
    mov %rdi, %rax
    cqo
    movabs $1000000007, %rcx
    idiv %rcx
    mov %rdx, %rax
    add $1000000007, %rax
    movabs $1000000007, %rcx
    cmp %rcx, %rax
    jl .smd
    sub %rcx, %rax
.smd:
    ret
