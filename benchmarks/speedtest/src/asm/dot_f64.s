# speedtest/dot_f64 - hand-written x86-64: scalar double dot product,
# 1M-element vectors, 50 passes (no FMA, strict IEEE order).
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
    movabs $8000000, %rdi
    call malloc
    mov %rax, %rbx                           # xs
    movabs $8000000, %rdi
    call malloc
    mov %rax, %r12                           # ys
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
    div %r11                                 # rdx = state % 2000000
    cvtsi2sd %rdx, %xmm0
    divsd d1000(%rip), %xmm0
    subsd d1000(%rip), %xmm0
    movsd %xmm0, (%rbx,%r9,8)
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
    divsd d1000(%rip), %xmm0
    subsd d1000(%rip), %xmm0
    movsd %xmm0, (%r12,%r9,8)
    inc %r9
    cmp $1000000, %r9
    jb .Lfill
    # --- 50 passes of the dot product
    xorpd %xmm2, %xmm2                       # acc
    movabs $50, %r10
.Lpass:
    xorpd %xmm1, %xmm1                       # dot
    mov %rbx, %rdi
    mov %r12, %rsi
    movabs $1000000, %rcx
.Ldot:
    movsd (%rdi), %xmm0
    mulsd (%rsi), %xmm0
    addsd %xmm0, %xmm1
    add $8, %rdi
    add $8, %rsi
    dec %rcx
    jnz .Ldot
    addsd %xmm1, %xmm2
    dec %r10
    jnz .Lpass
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
