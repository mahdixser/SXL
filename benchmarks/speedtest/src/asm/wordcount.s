# speedtest/wordcount - hand-written x86-64: build ~16MB text from 2.5M
# LCG-picked words, then a single-pass token/char/longest scan.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

s0:  .string "alpha"
s1:  .string "beta"
s2:  .string "gamma"
s3:  .string "delta"
s4:  .string "epsilon"
s5:  .string "zeta"
s6:  .string "eta"
s7:  .string "theta"
s8:  .string "iota"
s9:  .string "kappa"
s10: .string "lambda"
s11: .string "mu"
s12: .string "nu"
s13: .string "xi"
s14: .string "omicron"
s15: .string "pi"
s16: .string "rho"
s17: .string "sigma"
s18: .string "tau"
s19: .string "upsilon"

words:
    .quad s0, s1, s2, s3, s4, s5, s6, s7, s8, s9
    .quad s10, s11, s12, s13, s14, s15, s16, s17, s18, s19

wlens:
    .quad 5, 4, 5, 5, 7, 4, 3, 5, 4, 5, 6, 2, 2, 2, 7, 2, 3, 5, 3, 7

    .section .bss
    .align 16
picks:
    .space 2500000
    .section .rodata

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    sub $16, %rsp                            # 4 pushes + 16: calls stay 16-aligned
    lea words(%rip), %rbx
    lea wlens(%rip), %r12
    lea picks(%rip), %r13
    # --- fill picks with LCG % 20
    movabs $88172645463325252, %r8           # state
    movabs $20, %r11
    xor %r9, %r9
.Lpf:
    movabs $6364136223846793005, %rax
    imul %r8, %rax
    movabs $1442695040888963407, %rdx
    add %rdx, %rax
    movabs $9223372036854775807, %rdx
    and %rdx, %rax
    mov %rax, %r8
    xor %rdx, %rdx
    div %r11                                 # rdx = state % 20
    movb %dl, (%r13,%r9,1)
    inc %r9
    cmp $2500000, %r9
    jb .Lpf
    # --- total capacity = sum(len + 1)
    xor %r9, %r9
    xor %r10, %r10                           # cap
.Lcap:
    movzbl (%r13,%r9,1), %eax
    add (%r12,%rax,8), %r10
    inc %r10                                 # +1 for the space
    inc %r9
    cmp $2500000, %r9
    jb .Lcap
    mov %r10, %rdi                           # malloc(cap)
    call malloc
    mov %rax, %r14
    # --- fill the text
    xor %r9, %r9
    xor %r15, %r15                           # offset
.Ltf:
    movzbl (%r13,%r9,1), %eax
    mov (%rbx,%rax,8), %rsi                  # word ptr
    mov (%r12,%rax,8), %rcx                  # word len
    lea (%r14,%r15,1), %rdi
    rep movsb
    movb $32, (%rdi)                         # trailing space
    lea 1(%rdi), %r15
    sub %r14, %r15                           # offset += len + 1
    inc %r9
    cmp $2500000, %r9
    jb .Ltf
    movb $0, -1(%r14,%r15,1)                 # last space -> NUL
    mov %r15, %rax
    dec %rax
    mov %rax, (%rsp)                         # m = cap - 1
    # --- scan pass
    xor %r15, %r15                           # i
    xor %r8, %r8                             # cur
    xor %r9, %r9                             # n_tokens
    xor %r10, %r10                           # n_chars
    xor %r11, %r11                           # longest
.Lscan:
    movzbl (%r14,%r15,1), %eax
    cmp $32, %eax
    je .Lspace
    inc %r8
    jmp .Lnext
.Lspace:
    test %r8, %r8
    jz .Lnext
    inc %r9
    add %r8, %r10
    cmp %r11, %r8
    jle .Lnoswap
    mov %r8, %r11
.Lnoswap:
    xor %r8, %r8
.Lnext:
    inc %r15
    cmp (%rsp), %r15
    jb .Lscan
    test %r8, %r8
    jz .Ltrail_done
    inc %r9
    add %r8, %r10
    cmp %r11, %r8
    jle .Ltrail_done
    mov %r8, %r11
.Ltrail_done:
    # checksum = tokens * 1000003 + chars + longest
    movabs $1000003, %rax
    imul %r9, %rax
    add %r10, %rax
    add %r11, %rax
    mov %rax, %rsi
    lea fmt(%rip), %rdi
    xor %eax, %eax
    call printf
    mov %r14, %rdi
    call free
    xor %eax, %eax
    add $16, %rsp
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret
