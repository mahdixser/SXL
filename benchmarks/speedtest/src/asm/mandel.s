# speedtest/mandel - hand-written x86-64: Mandelbrot escape-time sum,
# 500x400, max 100 iterations, no sqrt, exact statement order as C/SXL.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"
    .align 16
cw7:
    .double 7.0
cw4:
    .double 4.0
cw2:
    .double 2.0
cw500:
    .double 500.0
cw400:
    .double 400.0
cw3_5:
    .double 3.5
cbound:
    .double 4.0

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    xor %rbx, %rbx                           # total
    xor %r9, %r9                             # py
.Lrow:
    cvtsi2sd %r9, %xmm4
    mulsd cw4(%rip), %xmm4                   # py * 4.0
    divsd cw400(%rip), %xmm4                 # / 400.0
    subsd cw2(%rip), %xmm4                   # - 2.0   -> y0
    xor %r8, %r8                             # px
.Lcol:
    cvtsi2sd %r8, %xmm5
    mulsd cw7(%rip), %xmm5                   # px * 7.0
    divsd cw500(%rip), %xmm5                 # / 500.0
    subsd cw3_5(%rip), %xmm5                 # - 3.5   -> x0
    xorpd %xmm6, %xmm6                       # x
    xorpd %xmm7, %xmm7                       # y
    xor %r10, %r10                           # it
.Liter:
    movapd %xmm6, %xmm0
    mulsd %xmm6, %xmm0                       # x*x
    movapd %xmm7, %xmm1
    mulsd %xmm7, %xmm1                       # y*y
    addsd %xmm1, %xmm0                       # x*x + y*y
    ucomisd cbound(%rip), %xmm0
    ja .Lesc                                 # > 4.0
    jp .Lesc                                 # unordered
    cmp $100, %r10
    jge .Lesc                                # it >= maxit
    # body: xt = x*x - y*y + x0
    movapd %xmm6, %xmm2
    mulsd %xmm6, %xmm2
    movapd %xmm7, %xmm3
    mulsd %xmm7, %xmm3
    subsd %xmm3, %xmm2
    addsd %xmm5, %xmm2
    # y = 2.0 * x * y + y0 ; x = xt
    movapd %xmm6, %xmm0
    mulsd cw2(%rip), %xmm0
    mulsd %xmm7, %xmm0
    addsd %xmm4, %xmm0
    movapd %xmm0, %xmm7
    movapd %xmm2, %xmm6
    inc %r10
    jmp .Liter
.Lesc:
    add %r10, %rbx
    inc %r8
    cmp $500, %r8
    jb .Lcol
    inc %r9
    cmp $400, %r9
    jb .Lrow
    lea fmt(%rip), %rdi
    mov %rbx, %rsi
    xor %eax, %eax
    call printf
    xor %eax, %eax
    lea -8(%rbp), %rsp
    pop %rbx
    pop %rbp
    ret
