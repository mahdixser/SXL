# speedtest/charfreq - hand-written x86-64: 128-bin character frequency
# over 20MB built from a 4096-byte printable-ASCII LCG block.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .section .bss
    .align 16
bins:
    .space 1024
    .section .rodata

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    push %r15                               # 3 pushes: calls stay 16-aligned
    lea bins(%rip), %rbx
    xor %r8, %r8
.Lz:
    movq $0, (%rbx,%r8,8)
    inc %r8
    cmp $128, %r8
    jb .Lz
    sub $4096, %rsp                         # block buffer, alignment kept
    mov %rsp, %r15
    movabs $88172645463325252, %r13         # state
    movabs $96, %r11
    xor %r9, %r9
.Lbf:
    movabs $6364136223846793005, %rax
    imul %r13, %rax
    movabs $1442695040888963407, %rdx
    add %rdx, %rax
    movabs $9223372036854775807, %rdx
    and %rdx, %rax
    mov %rax, %r13
    xor %rdx, %rdx
    mov %rax, %rax
    div %r11                                # rdx = state % 96
    lea 32(%rdx), %rax                      # 32 + state % 96
    movb %al, (%r15,%r9,1)
    inc %r9
    cmp $4096, %r9
    jb .Lbf
    # --- 20MB text buffer, block repeated 5120 times
    movabs $20971520, %rdi
    call malloc
    mov %rax, %r12
    movabs $20971520, %r14
    xor %r9, %r9
.Lfill:
    mov %r15, %rsi
    lea (%r12,%r9,1), %rdi
    mov $4096, %ecx
    rep movsb
    add $4096, %r9
    cmp %r14, %r9
    jb .Lfill
    # --- frequency scan
    xor %r9, %r9
.Lscan:
    movzbl (%r12,%r9,1), %eax
    incq (%rbx,%rax,8)
    inc %r9
    cmp %r14, %r9
    jb .Lscan
    # --- checksum: sum bins[i] * (i*i + 3)
    xor %r9, %r9
    xor %r10, %r10
.Lsum:
    mov (%rbx,%r9,8), %rax
    mov %r9, %rdx
    imul %r9, %rdx
    add $3, %rdx
    imul %rdx, %rax
    add %rax, %r10
    inc %r9
    cmp $128, %r9
    jb .Lsum
    lea fmt(%rip), %rdi
    mov %r10, %rsi
    mov %r12, %r13
    xor %eax, %eax
    call printf
    mov %r13, %rdi
    call free
    xor %eax, %eax
    lea -24(%rbp), %rsp
    pop %r15
    pop %r12
    pop %rbx
    pop %rbp
    ret
