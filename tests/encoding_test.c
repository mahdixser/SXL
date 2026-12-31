#include "../compiler/jit/jit.c"
#include <assert.h>

static void expect(const char *what, const unsigned char *got, size_t n,
                   const unsigned char *want, size_t wn) {
    if (n != wn || memcmp(got, want, wn) != 0) {
        fprintf(stderr, "FAIL %s: got %zu bytes:", what, n);
        for (size_t i = 0; i < n; i++) fprintf(stderr, " %02X", got[i]);
        fprintf(stderr, " | want %zu:", wn);
        for (size_t i = 0; i < wn; i++) fprintf(stderr, " %02X", want[i]);
        fprintf(stderr, "\n");
        exit(1);
    }
    printf("[PASS] %s\n", what);
}

int main(void) {
    EmitBuf e;

    eb_init(&e);
    mov_imm64_or32(&e, RAX, 5);
    {
        const unsigned char want[] = { 0x48, 0xC7, 0xC0, 0x05, 0x00, 0x00, 0x00 };
        expect("mov_imm64_or32 rax,5 (C7/0)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    mov_imm64_or32(&e, RAX, (uint64_t)(int64_t)-1);
    {
        const unsigned char want[] = { 0x48, 0xC7, 0xC0, 0xFF, 0xFF, 0xFF, 0xFF };
        expect("mov_imm64_or32 rax,-1 (sign-extended)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    mov_imm64_or32(&e, R8, 7);
    {
        const unsigned char want[] = { 0x49, 0xC7, 0xC0, 0x07, 0x00, 0x00, 0x00 };
        expect("mov_imm64_or32 r8,7 (REX.B)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    mov_imm64_or32(&e, RAX, 0x4000000000000000ULL);
    {
        const unsigned char want[] = { 0x48, 0xB8, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x40 };
        expect("mov_imm64_or32 big -> movabs", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    ld_frame(&e, R8, 24);
    {
        const unsigned char want[] = { 0x4D, 0x8B, 0x84, 0x24, 0x18, 0x00, 0x00, 0x00 };
        expect("ld_frame r8,[r12+24] (REX 4D, SIB+disp32)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    ld_frame(&e, RCX, 32);
    {
        const unsigned char want[] = { 0x49, 0x8B, 0x8C, 0x24, 0x20, 0x00, 0x00, 0x00 };
        expect("ld_frame rcx,[r12+32] (REX 49, SIB+disp32)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    mov_rr(&e, RAX, RAX);
    expect("mov_rr rax,rax eliminated", e.buf, e.len, (const unsigned char *)"", 0);
    eb_free(&e);

    eb_init(&e);
    mov_rr(&e, RDI, R12);
    {
        const unsigned char want[] = { 0x4C, 0x89, 0xE7 };
        expect("mov_rr rdi,r12 (89 /r)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);


    eb_init(&e);
    vec_movq_to_xmm(&e, 0, RAX);
    {
        const unsigned char want[] = { 0x66, 0x48, 0x0F, 0x6E, 0xC0 };
        expect("vec_movq_to_xmm xmm0,rax (66 48 0F 6E)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    vec_punpcklqdq(&e, 0, 1);
    {
        const unsigned char want[] = { 0x66, 0x0F, 0x6C, 0xC1 };
        expect("vec_punpcklqdq xmm0,xmm1 (66 0F 6C)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    vec_movdqu_load(&e, 1, RDX, RCX);
    {
        const unsigned char want[] = { 0xF3, 0x40, 0x0F, 0x6F, 0x8C, 0xCA,
                                       0x00, 0x00, 0x00, 0x00 };
        expect("vec_movdqu_load xmm1,[rdx+rcx*8] (F3 0F 6F SIB)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    eb_init(&e);
    vec_paddq(&e, 0, 1);
    {
        const unsigned char want[] = { 0x66, 0x40, 0x0F, 0xD4, 0xC1 };
        expect("vec_paddq xmm0,xmm1 (66 0F D4)", e.buf, e.len, want, sizeof(want));
    }
    eb_free(&e);

    printf("ALL ENCODING TESTS PASSED\n");
    return 0;
}
