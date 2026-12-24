# speedtest/crc32 - hand-written x86-64: table-driven CRC32 (0xEDB88320)
# over 32MB built from a 4096-byte LCG block.
    .section .rodata
fmt:
    .string "CHECKSUM %lld\n"

    .section .bss
    .align 16
tbl:
    .space 1024
    .section .rodata

    .text
    .globl main
main:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    push %r15                               # 3 pushes: rsp 16-aligned for calls
    lea tbl(%rip), %rbx
    # --- build the 256-entry table
    xor %r8d, %r8d
.Lti:
    mov %r8d, %eax                          # c = i
    mov $8, %ecx
.Ltb:
    mov %eax, %edx
    and $1, %edx
    jz .Lnoshr
    shr $1, %eax
    xor $0xEDB88320, %eax
    jmp .Lnxt
.Lnoshr:
    shr $1, %eax
.Lnxt:
    dec %ecx
    jnz .Ltb
    mov %eax, (%rbx,%r8,4)
    inc %r8d
    cmp $256, %r8d
    jb .Lti
    # --- 4096-byte LCG block on the stack
    sub $4096, %rsp                         # keeps 16-byte alignment
    mov %rsp, %r15                          # block ptr
    movabs $88172645463325252, %r13
    xor %r9, %r9
.Lbf:
    movabs $6364136223846793005, %rax
    imul %r13, %rax
    movabs $1442695040888963407, %rdx
    add %rdx, %rax
    movabs $9223372036854775807, %rdx
    and %rdx, %rax
    mov %rax, %r13
    movb %al, (%r15,%r9,1)                  # state % 256 == low byte (positive)
    inc %r9
    cmp $4096, %r9
    jb .Lbf
    # --- 32MB data buffer, block repeated 8192 times
    movabs $33554432, %rdi
    call malloc
    mov %rax, %r12
    movabs $33554432, %r14                  # len
    xor %r9, %r9                            # offset
.Lfill:
    mov %r15, %rsi
    lea (%r12,%r9,1), %rdi
    mov $4096, %ecx
    rep movsb
    add $4096, %r9
    cmp %r14, %r9
    jb .Lfill
    # --- CRC over the whole buffer
    mov $0xFFFFFFFF, %r10d
    xor %r9, %r9
.Lcrc:
    movzbl (%r12,%r9,1), %eax
    movzbl %r10b, %edx                      # crc & 0xFF
    xor %eax, %edx                          # index
    mov (%rbx,%rdx,4), %eax
    shr $8, %r10d
    xor %eax, %r10d
    inc %r9
    cmp %r14, %r9
    jb .Lcrc
    xor $0xFFFFFFFF, %r10d
    # --- report
    mov %r12, %rdi
    mov %r10d, %esi                         # zero-extends to 64
    mov %rdi, %r13
    lea fmt(%rip), %rdi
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
