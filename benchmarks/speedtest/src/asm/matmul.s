# speedtest/matmul - hand-written x86-64: 200x200 int64 matrix multiply.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .section .bss
    .align 16
ma:
    .space 320000
mb:
    .space 320000
mc:
    .space 320000
    .section .rodata

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    push %r13
    push %r14                                # 4 pushes + no call until pad fixed
    sub $8, %rsp                             # re-align for calls
    lea ma(%rip), %rbx
    lea mb(%rip), %r12
    lea mc(%rip), %r13
    movabs $1000, %rcx
    xor %r8, %r8                             # i
    xor %r10, %r10
    mov %r8, %rax
    imul $7, %rax, %r10                      # i*7
    mov %r8, %rax
    imul $11, %rax, %r11                     # i*11
    xor %r9, %r9                             # j
.Lfj:
    mov %r9, %rax
    imul $13, %rax, %rax
    add %r10, %rax                           # i*7 + j*13
    xor %rdx, %rdx
    div %rcx
    sub $500, %rdx                           # % 1000 - 500
    mov %r8, %rdi
    imul $200, %rdi, %rdi
    add %r9, %rdi
    shl $3, %rdi
    mov %rdx, (%rbx,%rdi,1)
    mov %r9, %rax
    imul $3, %rax, %rax
    add %r11, %rax                           # i*11 + j*3
    xor %rdx, %rdx
    div %rcx
    sub $500, %rdx
    mov %rdx, (%r12,%rdi,1)
    inc %r9
    cmp $200, %r9
    jb .Lfj
    inc %r8
    cmp $200, %r8
    je .Lfdone
    mov %r8, %rax
    imul $7, %rax, %r10
    mov %r8, %rax
    imul $11, %rax, %r11
    xor %r9, %r9
    jmp .Lfj
.Lfdone:
    # --- c = a x b
    xor %r8, %r8                             # i
.Lmi:
    mov %r8, %rdi
    imul $1600, %rdi, %rdi                   # i*200*8
    lea (%rbx,%rdi,1), %r14                  # row a[i]
    xor %r9, %r9                             # j
.Lmj:
    xor %r11, %r11                           # s
    xor %r10, %r10                           # k
    lea (%r12,%r9,8), %r15                   # &b[0][j]
.Lmk:
    mov (%r14,%r10,8), %rax
    mov %r10, %rdx
    imul $1600, %rdx, %rdx                   # k*1600 (row stride)
    mov (%r15,%rdx,1), %rcx                  # b[k][j]
    imul %rcx, %rax
    add %rax, %r11
    inc %r10
    cmp $200, %r10
    jb .Lmk
    lea (%r13,%rdi,1), %rax
    mov %r11, (%rax,%r9,8)
    inc %r9
    cmp $200, %r9
    jb .Lmj
    inc %r8
    cmp $200, %r8
    jb .Lmi
    # --- total sum of c, then safe_mod
    xor %r9, %r9
    xor %rdi, %rdi
.Ltot:
    mov (%r13,%r9,8), %rax
    add %rax, %rdi
    inc %r9
    cmp $40000, %r9
    jb .Ltot
    call .safe_mod
    mov %rax, %rsi
    lea fmt(%rip), %rdi
    xor %eax, %eax
    call printf
    xor %eax, %eax
    add $8, %rsp
    lea -32(%rbp), %rsp
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret

# safe_mod: rdi -> rax = ((v % BM) + BM) % BM   (no stack use)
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
