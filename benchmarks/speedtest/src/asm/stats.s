# speedtest/stats - hand-written x86-64: mean/population-variance/min/max
# over 5M doubles, two strict-order passes.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"
d1e6:
    .double 1000000.0

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    push %r15
    movabs $40000000, %rdi                   # 5M * 8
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
    movsd d1e6(%rip), %xmm3
    movabs $1000, %rdi
    cvtsi2sd %rdi, %xmm4
    divsd %xmm4, %xmm0                       # / 1000.0
    movabs $1000, %rdi
    cvtsi2sd %rdi, %xmm4
    subsd %xmm4, %xmm0                       # - 1000.0
    movsd %xmm0, (%rbx,%r9,8)
    inc %r9
    movabs $5000000, %rdi
    cmp %rdi, %r9
    jb .Lfill
    # --- pass 1: sum
    xorpd %xmm0, %xmm0                       # s
    mov %rbx, %rdi
    movabs $5000000, %rcx
.Lp1:
    addsd (%rdi), %xmm0
    add $8, %rdi
    dec %rcx
    jnz .Lp1
    movabs $5000000, %rdi
    cvtsi2sd %rdi, %xmm3
    divsd %xmm3, %xmm0                       # mean
    movapd %xmm0, %xmm3                      # xmm3 = mean
    # --- pass 2: variance + min/max
    xorpd %xmm1, %xmm1                       # v
    movsd (%rbx), %xmm4                      # mn
    movsd (%rbx), %xmm5                      # mx
    mov %rbx, %rdi
    movabs $5000000, %rcx
.Lp2:
    movsd (%rdi), %xmm6                      # x
    movapd %xmm6, %xmm7
    subsd %xmm3, %xmm7                       # d = x - mean
    mulsd %xmm7, %xmm7                       # d*d
    addsd %xmm7, %xmm1
    ucomisd %xmm4, %xmm6
    jae .Lnmin                               # x >= mn -> not smaller
    movapd %xmm6, %xmm4
.Lnmin:
    ucomisd %xmm5, %xmm6
    jbe .Lnmax                               # x <= mx -> not larger
    movapd %xmm6, %xmm5
.Lnmax:
    add $8, %rdi
    dec %rcx
    jnz .Lp2
    # var = v / n  (n as double, not mean)
    movabs $5000000, %rdi
    cvtsi2sd %rdi, %xmm0
    divsd %xmm0, %xmm1
    # a = safe(int(mean*1e6)); b = safe(int(var*1e6)); print a^b
    movapd %xmm3, %xmm0
    mulsd d1e6(%rip), %xmm0
    cvttsd2si %xmm0, %rdi
    call .safe_mod
    mov %rax, %rbx
    movapd %xmm1, %xmm0
    mulsd d1e6(%rip), %xmm0
    cvttsd2si %xmm0, %rdi
    call .safe_mod
    xor %rbx, %rax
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
