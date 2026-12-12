/*
 * SXL - x86-64 JIT backend implementation (Phase 3, v1.8.0).
 *
 * See jit.h for the design. This file is a self-contained IR-to-x86-64
 * compiler. It emits machine bytes into a growable buffer, fixes up jump
 * targets in a second pass, then copies the result into mmap'd executable
 * memory (RW while writing, then mprotect'd to R-X for W^X safety).
 *
 * Register allocation is deliberately trivial: every IR register lives at
 * a fixed offset in the VmFrame the caller passes in. We load the three
 * frame pointers (ri, rf, ro) into r13/r14/r15 at entry and use them as
 * base registers for all register accesses. rbx holds the globals pointer.
 * No spilling, no live ranges - the VmFrame IS the register file.
 *
 * Calling convention (System V AMD64):
 *   entry args: rdi=frame, rsi=globals, rdx=loc(ptr), rcx=ok(ptr)
 *   we move:    frame's ri -> r13, rf -> r14, ro -> r15
 *               globals -> rbx
 *               ok -> [rsp+0] (stack slot, read by fallback path)
 *               loc -> [rsp+8] (stack slot)
 *   return:     rax = boxed SxlValue (the kind is in the low byte of rax,
 *               the value in rdx - matching the SxlValue struct layout
 *               { kind; union { i, f, obj }; } which is 16 bytes, returned
 *               in rax:rdx per the struct-return ABI).
 *
 * Fallback: any op we don't lower natively is emitted as a `call` to a
 * per-op C helper (jit_helper_*). The helper runs the single op via the
 * interpreter logic and returns. This keeps the JIT correct for the full
 * IR while still running the hot numeric inner loop natively.
 */
#include "jit.h"
#include "../semantic/rt_bridge.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---- emit buffer ---- */

typedef struct {
    uint8_t *buf;
    size_t   len, cap;
} EmitBuf;

static void eb_init(EmitBuf *e) { e->buf = NULL; e->len = e->cap = 0; }
static void eb_free(EmitBuf *e) { free(e->buf); e->buf = NULL; e->len = e->cap = 0; }

static void eb_reserve(EmitBuf *e, size_t extra) {
    if (e->len + extra <= e->cap) return;
    size_t nc = e->cap ? e->cap * 2 : 4096;
    while (nc < e->len + extra) nc *= 2;
    e->buf = realloc(e->buf, nc);
    e->cap = nc;
}

static void eb_byte(EmitBuf *e, uint8_t b) { eb_reserve(e, 1); e->buf[e->len++] = b; }
static void eb_dword(EmitBuf *e, uint32_t d) {
    eb_reserve(e, 4);
    e->buf[e->len++] = d & 0xff;
    e->buf[e->len++] = (d >> 8) & 0xff;
    e->buf[e->len++] = (d >> 16) & 0xff;
    e->buf[e->len++] = (d >> 24) & 0xff;
}
static void eb_qword(EmitBuf *e, uint64_t q) {
    eb_dword(e, (uint32_t)q);
    eb_dword(e, (uint32_t)(q >> 32));
}
static size_t eb_pos(EmitBuf *e) { return e->len; }

/* ---- x86-64 register constants ----
 * Low 3 bits go in the ModRM byte; bit 3 selects REX.B / REX.R. */
enum {
    RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7,
    R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15,
};

/* REX prefix: W=64-bit, R=extend reg, X=extend index, B=extend rm/base. */
static void rex(EmitBuf *e, bool w, bool r, bool x, bool b) {
    eb_byte(e, 0x40 | (w?8:0) | (r?4:0) | (x?2:0) | (b?1:0));
}
static void modrm(EmitBuf *e, uint8_t mod, uint8_t reg, uint8_t rm) {
    eb_byte(e, (mod << 6) | ((reg & 7) << 3) | (rm & 7));
}
/* SIB is required whenever rm == 4 (RSP/R12) in ModRM, even if there's no
 * index. scale: 0=>1,1=>2,2=>4,3=>8. index 4 (RSP) with that scale means
 * "no index". base is the base register. */
static void sib(EmitBuf *e, uint8_t scale, uint8_t index, uint8_t base) {
    eb_byte(e, (scale << 6) | ((index & 7) << 3) | (base & 7));
}

/* ---- load/store helpers ----
 * Frame pointers live in r13(ri), r14(rf), r15(ro). A register access is
 * [ptr + idx*8]. We use mod=2 (disp32) with the displacement = idx*8.
 * This avoids the r13-in-mod=0 trap (rm=5 means [RIP+disp32] there) and
 * lets us address any register by its index without loading idx into a
 * register first. */
static void ld_i64(EmitBuf *e, int dst, int idx) {
    /* mov r64, [r13 + disp32]  where disp32 = idx*8 */
    rex(e, true, dst >= 8, false, true);
    eb_byte(e, 0x8B);
    modrm(e, 2, dst, 4);                       /* mod=2, rm=4 -> SIB, disp32 follows */
    sib(e, 3, 4, R13);                          /* scale=3(*8), index=RSP(none), base=r13 */
    eb_dword(e, (uint32_t)(idx * 8));           /* disp32 = idx * 8 */
}
static void st_i64(EmitBuf *e, int idx, int src) {
    rex(e, true, src >= 8, false, true);
    eb_byte(e, 0x89);
    modrm(e, 2, src, 4);
    sib(e, 3, 4, R13);
    eb_dword(e, (uint32_t)(idx * 8));
}
/* movsd xmm, [r14 + idx*8]  -- load f64 from rf[idx]. */
static void ld_f64(EmitBuf *e, int dst_xmm, int idx) {
    eb_byte(e, 0xF2); rex(e, false, dst_xmm >= 8, false, true);
    eb_byte(e, 0x0F); eb_byte(e, 0x10);
    modrm(e, 2, dst_xmm, 4);
    sib(e, 3, 4, R14);
    eb_dword(e, (uint32_t)(idx * 8));
}
static void st_f64(EmitBuf *e, int idx, int src_xmm) {
    eb_byte(e, 0xF2); rex(e, false, src_xmm >= 8, false, true);
    eb_byte(e, 0x0F); eb_byte(e, 0x11);
    modrm(e, 2, src_xmm, 4);
    sib(e, 3, 4, R14);
    eb_dword(e, (uint32_t)(idx * 8));
}

/* mov r64, imm64 */
static void mov_imm64(EmitBuf *e, int dst, uint64_t imm) {
    rex(e, true, false, false, dst >= 8);
    eb_byte(e, 0xB8 + (dst & 7));
    eb_qword(e, imm);
}

/* ---- arithmetic helpers ----
 * We do all i64 arithmetic in RAX (load operands, op, store result). This
 * is the simplest correct scheme; the register pressure is fine because
 * we only need one accumulator for these straight-line ops. */

static void emit_prologue(EmitBuf *e) {
    /* push callee-saved: rbp, rbx, r12, r13, r14, r15 (6 pushes) */
    eb_byte(e, 0x55);                                  /* push rbp */
    eb_byte(e, 0x53);                                  /* push rbx */
    rex(e, false, false, false, true); eb_byte(e, 0x54); /* push r12 */
    rex(e, false, false, false, true); eb_byte(e, 0x55); /* push r13 */
    rex(e, false, false, false, true); eb_byte(e, 0x56); /* push r14 */
    rex(e, false, false, false, true); eb_byte(e, 0x57); /* push r15 */
    /* mov rbx, rsi   ; globals  (dst=rbx<8, src=rsi<8; no REX.R/B needed) */
    rex(e, true, false, false, false); eb_byte(e, 0x89); modrm(e, 3, RSI, RBX);
    /* mov rax, rcx   ; save ok ptr temporarily (dst=rax, src=rcx) */
    rex(e, true, false, false, false); eb_byte(e, 0x89); modrm(e, 3, RCX, RAX);
    /* mov r12, rdx   ; save loc ptr (dst=r12>=8 so B=1; src=rdx<8) */
    rex(e, true, false, false, true); eb_byte(e, 0x89); modrm(e, 3, RDX, R12 & 7);
    /* r13 = [rdi+0]  (ri)   dst=r13>=8 so R=1; base rdi<8 so B=0.
     * rdi as rm=7 in mod=0 means [rdi] directly - no SIB needed (only
     * rm=4 RSP and rm=5 RBP need SIB/disp trickery in mod=0). */
    rex(e, true, true, false, false); eb_byte(e, 0x8B); modrm(e, 0, R13 & 7, RDI);
    /* r14 = [rdi+8]  (rf)   dst=r14>=8 so R=1. mod=1 disp8=8. */
    rex(e, true, true, false, false); eb_byte(e, 0x8B);
    modrm(e, 1, R14 & 7, RDI); eb_byte(e, 8);
    /* r15 = [rdi+16] (ro)   dst=r15>=8 so R=1. mod=1 disp8=16. */
    rex(e, true, true, false, false); eb_byte(e, 0x8B);
    modrm(e, 1, R15 & 7, RDI); eb_byte(e, 16);
    /* Push ok (rax) and loc (r12) onto the stack for the fallback path. */
    rex(e, true, false, false, false); eb_byte(e, 0x50); /* push rax (ok) */
    rex(e, true, false, false, true);  eb_byte(e, 0x54); /* push r12 (loc) */
}

static void emit_epilogue(EmitBuf *e) {
    /* Discard the two stack slots (ok, loc) we pushed in the prologue,
     * WITHOUT clobbering the return value (rax). `add rsp, 16` is safe.
     * Encoding: REX.W 83 /0  ModRM(3, 0, 4=RSP)  imm8=16
     * Note: mod=3 (register-direct) does NOT take a SIB byte even when
     * rm=4 (RSP); SIB is only for the memory addressing modes (mod=0/1/2). */
    rex(e, true, false, false, false); eb_byte(e, 0x83);
    modrm(e, 3, 0, RSP); eb_byte(e, 16); /* add rsp, 16 */
    rex(e, false, false, false, true); eb_byte(e, 0x5F); /* pop r15 */
    rex(e, false, false, false, true); eb_byte(e, 0x5E); /* pop r14 */
    rex(e, false, false, false, true); eb_byte(e, 0x5D); /* pop r13 */
    rex(e, false, false, false, true); eb_byte(e, 0x5C); /* pop r12 */
    eb_byte(e, 0x5B);                                    /* pop rbx */
    eb_byte(e, 0x5D);                                    /* pop rbp */
    eb_byte(e, 0xC3);                                    /* ret */
}

/* ---- jump fixup ----
 * We emit rel32 jumps with a placeholder 0 displacement, then in a second
 * pass walk the patch list and write the real displacement (target_offset
 * - (jump_end_offset)). */
typedef struct { size_t patch_pos; size_t target_pos; int32_t target_pc; } Patch;
typedef struct {
    Patch *items; size_t count, cap;
} PatchList;

static void pl_add(PatchList *p, size_t patch_pos, int32_t target_pc) {
    if (p->count >= p->cap) { p->cap = p->cap ? p->cap * 2 : 16; p->items = realloc(p->items, p->cap * sizeof(Patch)); }
    p->items[p->count].patch_pos = patch_pos;
    p->items[p->count].target_pc = target_pc;
    p->count++;
}

/* Map IR pc -> emitted byte offset. Built as we emit. */
typedef struct { int32_t pc; size_t off; } PcOff;
typedef struct { PcOff *items; size_t count, cap; } PcOffMap;
static void pom_add(PcOffMap *m, int32_t pc, size_t off) {
    if (m->count >= m->cap) { m->cap = m->cap ? m->cap * 2 : 64; m->items = realloc(m->items, m->cap * sizeof(PcOff)); }
    m->items[m->count].pc = pc;
    m->items[m->count].off = off;
    m->count++;
}
static size_t pom_lookup(PcOffMap *m, int32_t pc) {
    for (size_t i = 0; i < m->count; i++) if (m->items[i].pc == pc) return m->items[i].off;
    return 0;
}

/* ---- the compiler ---- */

typedef struct {
    EmitBuf code;
    PcOffMap pc_off;
    PatchList patches;
    IrFunc *fn;
    bool failed;
} JitCompiler;

/* Emit a 5-byte rel32 jmp/jcc. opcode is 0xE9 (jmp) or 0x0F 8x (jcc near). */
static void emit_jmp_rel32(JitCompiler *c, uint8_t opc1, uint8_t opc2, int32_t target_pc) {
    if (opc1) eb_byte(&c->code, opc1);
    if (opc2) eb_byte(&c->code, opc2);
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);   /* placeholder */
    pl_add(&c->patches, patch, target_pc);
}

/* ---- return helpers ----
 * Rather than try to manually match the SXL ABI for returning a 16-byte
 * SxlValue { kind; union{ i, f, obj } } (which the SysV ABI classifies as
 * INTEGER + SSE because the union contains an f64, so it returns in
 * rax:xmm0, not rax:rdx), we call a small C helper that builds the SxlValue
 * and returns it. The helper is one `call` per return; the cost is
 * negligible compared to the loop body we just ran natively. */

/* Implemented in jit.c (below the compile function). */
SxlValue sxl_jit_box_i(s64 v);
SxlValue sxl_jit_box_f(f64 v);
SxlValue sxl_jit_box_none(void);

static void emit_ret_i64(JitCompiler *c, int reg_with_value) {
    /* mov rdi, <value> ; mov rax, box_i_addr ; call rax ; epilogue.
     * box_i returns SxlValue in the ABI's return regs; we just leave them
     * there and return. */
    if (reg_with_value != RDI) {
        rex(&c->code, true, reg_with_value >= 8, false, false);
        eb_byte(&c->code, 0x89); modrm(&c->code, 3, reg_with_value, RDI);
    }
    mov_imm64(&c->code, RAX, (uint64_t)(uintptr_t)sxl_jit_box_i);
    /* call rax: FF /2 with ModRM(3, 2, 0=RAX). No REX needed (rax<8). */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xFF); modrm(&c->code, 3, 2, RAX);
    emit_epilogue(&c->code);
}
static void emit_ret_none(JitCompiler *c) {
    /* mov rax, box_none_addr ; call rax ; epilogue */
    mov_imm64(&c->code, RAX, (uint64_t)(uintptr_t)sxl_jit_box_none);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xFF); modrm(&c->code, 3, 2, RAX);
    emit_epilogue(&c->code);
}

/* Emit a comparison: load b,c into rax,rcx; cmp; setcc al; movzx eax, al;
 * store eax to ri[a]. cc is the SETcc opcode low byte (e.g. 0x94=SETE). */
static void emit_icmp(JitCompiler *c, uint8_t setcc, IrInstr *in) {
    ld_i64(&c->code, RAX, in->b);
    ld_i64(&c->code, RCX, in->c);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x39); modrm(&c->code, 3, RCX, RAX); /* cmp rax, rcx */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x90 | (setcc & 0xf)); modrm(&c->code, 3, 0, RAX); /* setcc al */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX); /* movzx eax, al */
    st_i64(&c->code, in->a, RAX);
}

/* Emit a 2-operand i64 op: ld b->rax, ld c->rcx, op, st rax->a.
 * The op is emitted by a callback to keep this compact. We use RAX as
 * accumulator. */
typedef enum {
    AI_ADD, AI_SUB, AI_MUL, AI_AND, AI_OR, AI_XOR,
} ArithOp;

static void emit_iarith(JitCompiler *c, ArithOp op, IrInstr *in) {
    ld_i64(&c->code, RAX, in->b);
    ld_i64(&c->code, RCX, in->c);
    /* All these are 0x01/0x29/0x.. forms: op rax, rcx.
     * ADD: 01 c8 (add eax,ecx) -> REX.W 01 /r with rm=rax,reg=rcx => 01 C8
     * We want "OP rax, rcx" which is encoded as REX.W <opcode> ModRM(3, rcx, rax).
     * ADD=01, SUB=29, MUL=F7 /4 (but that's unary; for 2-operand imul use 0F AF),
     * AND=21, OR=09, XOR=31. */
    rex(&c->code, true, false, false, false);
    switch (op) {
        case AI_ADD: eb_byte(&c->code, 0x01); modrm(&c->code, 3, RCX, RAX); break;
        case AI_SUB: eb_byte(&c->code, 0x29); modrm(&c->code, 3, RCX, RAX); break;
        case AI_MUL: eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xAF); modrm(&c->code, 3, RAX, RCX); break; /* imul rax, rcx */
        case AI_AND: eb_byte(&c->code, 0x21); modrm(&c->code, 3, RCX, RAX); break;
        case AI_OR:  eb_byte(&c->code, 0x09); modrm(&c->code, 3, RCX, RAX); break;
        case AI_XOR: eb_byte(&c->code, 0x31); modrm(&c->code, 3, RCX, RAX); break;
    }
    st_i64(&c->code, in->a, RAX);
}

/* ---- fallback helpers (C) ----
 * These implement the ops the JIT doesn't lower natively. Each takes the
 * frame, fn, globals, ok ptr, loc ptr, and the current pc; it runs exactly
 * one interpreter instruction and returns the next pc (or -1 on error).
 * The JIT emits a call to the right helper for each unsupported op. */

extern int sxl_jit_step(SxlVmFrame *f, IrFunc *fn, SxlScope *globals,
                        SxlLoc loc, bool *ok, int pc);

/* Emit a call to sxl_jit_step with pc in the last arg register (r8).
 * args: rdi=frame, rsi=fn, rdx=globals, rcx=ok, r8=loc, r9=pc
 * But we need fn and globals too. We have globals in rbx, fn is a constant.
 * frame: we can reconstruct from r13 (ri) - but ri is a pointer, not the
 * frame. We need the original frame pointer. Solution: stash it.
 *
 * Simplest: keep the original frame pointer (rdi at entry) in a callee-saved
 * register we haven't used. We used rbx(globals), r13(ri), r14(rf), r15(ro).
 * r12 is free (we used it for loc temporarily but popped). Let's keep frame
 * in r12 instead of discarding it.
 *
 * Actually, re-examining: SxlVmFrame is { ri, rf, ro }. We can RECONSTRUCT
 * a SxlVmFrame on the stack for the helper call. That's cleanest. */
static void emit_fallback(JitCompiler *c, int pc) {
    /* Build a SxlVmFrame on the stack: push ro, push rf, push ri -> but we
     * need them in order ri, rf, ro at low addresses. Stack grows down, so
     * push in reverse: ro, rf, ri. Then rsp points to ri. */
    /* sub rsp, 24 */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 24);
    /* mov [rsp+16], r15 (ro) */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
    modrm(&c->code, 1, R15, RSP); eb_byte(&c->code, 16);
    /* mov [rsp+8], r14 (rf) */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
    modrm(&c->code, 1, R14, RSP); eb_byte(&c->code, 8);
    /* mov [rsp], r13 (ri) */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
    modrm(&c->code, 0, R13, RSP);
    /* mov rdi, rsp   ; frame arg */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
    modrm(&c->code, 3, RSP, RDI);
    /* mov rsi, fn_imm64  ; fn arg */
    mov_imm64(&c->code, RSI, (uint64_t)c->fn);
    /* mov rdx, rbx   ; globals arg */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
    modrm(&c->code, 3, RBX, RDX);
    /* mov rcx, [rsp+24+0]  ; ok (it's at [rsp+24] after the 24-byte frame,
     *                      ; because we pushed ok then loc in prologue)
     * Stack layout right now (top to bottom):
     *   [rsp+0]   ri      (our built frame)
     *   [rsp+8]   rf
     *   [rsp+16]  ro
     *   [rsp+24]  loc     (pushed in prologue, last)
     *   [rsp+32]  ok      (pushed in prologue, before loc)
     * So ok is at [rsp+32], loc at [rsp+24]. */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x8B);
    modrm(&c->code, 1, RCX, RSP); eb_byte(&c->code, 32);
    /* mov r8, [rsp+24]  ; loc arg */
    rex(&c->code, true, true, false, false); eb_byte(&c->code, 0x8B);
    modrm(&c->code, 1, R8, RSP); eb_byte(&c->code, 24);
    /* mov r9, pc_imm32  ; pc arg */
    rex(&c->code, true, false, false, true); eb_byte(&c->code, 0xB8 + (R9 & 7));
    eb_dword(&c->code, (uint32_t)pc); eb_dword(&c->code, 0);
    /* align stack to 16 (we pushed 24 bytes, plus 2x8 from prologue = 40,
     * plus 6x8 callee-saved = 88; total 128, already 16-aligned). We need
     * rsp 16-aligned at the call. 40+88=128 (aligned). Our 24-byte sub
     * breaks it. So sub another 8 to realign. */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 8);
    /* mov rax, step_addr ; call rax */
    mov_imm64(&c->code, RAX, (uint64_t)(uintptr_t)sxl_jit_step);
    rex(&c->code, true, false, false, true); eb_byte(&c->code, 0xFF); modrm(&c->code, 3, 2, RAX); /* call rax */
    /* pop the 8 alignment + 24 frame = add rsp, 32 */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 0, RSP); eb_byte(&c->code, 32);
}

/* Emit a float comparison: ucomisd xmm0(b), xmm1(c); then setcc with
 * the right condition, handling the unordered (NaN) case per IEEE-754.
 * setcc codes: LT=0xC (setl), GT=0xF (setg), LE=0xE (setle), GE=0xD (setge).
 * For floats these need care: ucomisd sets CF=1/ZF=1/PF=1 on unordered,
 * so we must avoid setting the result true on NaN. The signed conditions
 * (setl/setg/setle/setge) already give 0 on unordered, which is what we
 * want for <, >, <=, >=. For == and != we handle NaN explicitly above. */
static void emit_fcmp(JitCompiler *c, uint8_t setcc, IrInstr *in) {
    ld_f64(&c->code, 0, in->b);
    ld_f64(&c->code, 1, in->c);
    eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
    modrm(&c->code, 3, 1, 0);   /* ucomisd xmm0, xmm1 */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x90 | (setcc & 0xf));
    modrm(&c->code, 3, 0, RAX);  /* setcc al */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX); /* movzx eax, al */
    st_i64(&c->code, in->a, RAX);
}

/* ---- the main compile loop ---- */

static bool op_is_jit_supported(u8 op) {
    switch (op) {
        case OP_LDC_I: case OP_LDC_F: case OP_MOV:
        case OP_ADD_I: case OP_SUB_I: case OP_MUL_I:
        case OP_AND_I: case OP_OR_I: case OP_XOR_I:
        case OP_SHL_I: case OP_SHR_I:
        case OP_NEG_I: case OP_BITNOT_I:
        case OP_ADD_F: case OP_SUB_F: case OP_MUL_F:
        case OP_NEG_F:
        case OP_I2F: case OP_F2I:
        case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I:
        case OP_LE_I: case OP_GE_I:
        case OP_EQ_F: case OP_NE_F: case OP_LT_F: case OP_GT_F:
        case OP_LE_F: case OP_GE_F:
        case OP_JMP: case OP_JMPIF: case OP_JMPIFNOT:
        case OP_RET:
            return true;
        default:
            return false;
    }
}

static void compile_instr(JitCompiler *c, IrInstr *in, int pc) {
    pom_add(&c->pc_off, pc, eb_pos(&c->code));
    switch (in->op) {
        case OP_LDC_I: {
            mov_imm64(&c->code, RAX, (uint64_t)in->imm);
            st_i64(&c->code, in->a, RAX);
            return;
        }
        case OP_LDC_F: {
            /* Load the 64-bit bit pattern of the double into rax, then
             * movq xmm0, rax (via movq rax->xmm using 66 0F 6E). */
            mov_imm64(&c->code, RAX, *(uint64_t*)&in->fimm);
            eb_byte(&c->code, 0x66); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x6E);
            modrm(&c->code, 3, 0, RAX);   /* movd xmm0, rax */
            st_f64(&c->code, in->a, 0);
            return;
        }
        case OP_MOV: {
            if (in->k == RK_I64) { ld_i64(&c->code, RAX, in->b); st_i64(&c->code, in->a, RAX); }
            else if (in->k == RK_F64) { ld_f64(&c->code, 0, in->b); st_f64(&c->code, in->a, 0); }
            else { emit_fallback(c, pc); }
            return;
        }
        case OP_ADD_I: emit_iarith(c, AI_ADD, in); return;
        case OP_SUB_I: emit_iarith(c, AI_SUB, in); return;
        case OP_MUL_I: emit_iarith(c, AI_MUL, in); return;
        case OP_AND_I: emit_iarith(c, AI_AND, in); return;
        case OP_OR_I:  emit_iarith(c, AI_OR,  in); return;
        case OP_XOR_I: emit_iarith(c, AI_XOR, in); return;
        case OP_SHL_I: {
            ld_i64(&c->code, RAX, in->b);
            ld_i64(&c->code, RCX, in->c);
            /* shl rax, cl: REX.W D3 /4 ModRM(3,4,RAX) */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xD3); modrm(&c->code, 3, 4, RAX);
            st_i64(&c->code, in->a, RAX);
            return;
        }
        case OP_SHR_I: {
            ld_i64(&c->code, RAX, in->b);
            ld_i64(&c->code, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xD3); modrm(&c->code, 3, 5, RAX); /* sar rax, cl */
            st_i64(&c->code, in->a, RAX);
            return;
        }
        case OP_NEG_I: {
            ld_i64(&c->code, RAX, in->b);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7); modrm(&c->code, 3, 3, RAX); /* neg rax */
            st_i64(&c->code, in->a, RAX);
            return;
        }
        case OP_BITNOT_I: {
            ld_i64(&c->code, RAX, in->b);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7); modrm(&c->code, 3, 2, RAX); /* not rax */
            st_i64(&c->code, in->a, RAX);
            return;
        }
        case OP_ADD_F: {
            ld_f64(&c->code, 0, in->b); ld_f64(&c->code, 1, in->c);
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x58); modrm(&c->code, 3, 1, 0); /* addsd xmm0, xmm1 */
            st_f64(&c->code, in->a, 0);
            return;
        }
        case OP_SUB_F: {
            ld_f64(&c->code, 0, in->b); ld_f64(&c->code, 1, in->c);
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x5C); modrm(&c->code, 3, 1, 0);
            st_f64(&c->code, in->a, 0);
            return;
        }
        case OP_MUL_F: {
            ld_f64(&c->code, 0, in->b); ld_f64(&c->code, 1, in->c);
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x59); modrm(&c->code, 3, 1, 0);
            st_f64(&c->code, in->a, 0);
            return;
        }
        case OP_NEG_F: {
            ld_f64(&c->code, 0, in->b);
            /* xorpd xmm1, xmm1; subsd xmm0, xmm1 */
            eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x57); modrm(&c->code, 3, 1, 1);
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x5C); modrm(&c->code, 3, 1, 0);
            st_f64(&c->code, in->a, 0);
            return;
        }
        case OP_I2F: {
            ld_i64(&c->code, RAX, in->b);
            /* cvtsi2sd xmm0, rax: REX.W F2 0F 2A /r */
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A); modrm(&c->code, 3, 0, RAX);
            st_f64(&c->code, in->a, 0);
            return;
        }
        case OP_F2I: {
            ld_f64(&c->code, 0, in->b);
            /* cvttsd2si rax, xmm0: REX.W F2 0F 2C /r */
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2C); modrm(&c->code, 3, RAX, 0);
            st_i64(&c->code, in->a, RAX);
            return;
        }
        case OP_EQ_I: emit_icmp(c, 0x4, in); return;  /* sete */
        case OP_NE_I: emit_icmp(c, 0x5, in); return;  /* setne */
        case OP_LT_I: emit_icmp(c, 0xC, in); return;  /* setl */
        case OP_GT_I: emit_icmp(c, 0xF, in); return;  /* setg */
        case OP_LE_I: emit_icmp(c, 0xE, in); return;  /* setle */
        case OP_GE_I: emit_icmp(c, 0xD, in); return;  /* setge */
        case OP_EQ_F: {
            ld_f64(&c->code, 0, in->b); ld_f64(&c->code, 1, in->c);
            eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E); modrm(&c->code, 3, 1, 0); /* ucomisd xmm0, xmm1 */
            eb_byte(&c->code, 0x7A); eb_byte(&c->code, 0x06); /* jp +6 (skip to 0 if unordered) */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x94); modrm(&c->code, 3, 0, RAX); /* sete al */
            eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x02); /* jmp +2 */
            eb_byte(&c->code, 0x31); eb_byte(&c->code, 0xC0); /* xor eax, eax (unordered -> 0) */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX); /* movzx eax, al */
            st_i64(&c->code, in->a, RAX);
            return;
        }
        case OP_NE_F: {
            ld_f64(&c->code, 0, in->b); ld_f64(&c->code, 1, in->c);
            eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E); modrm(&c->code, 3, 1, 0);
            eb_byte(&c->code, 0x7A); eb_byte(&c->code, 0x07); /* jp +7 -> set al=1 (unordered !=) */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x95); modrm(&c->code, 3, 0, RAX); /* setne al */
            eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x03); /* jmp +3 */
            eb_byte(&c->code, 0xB0); eb_byte(&c->code, 0x01); /* mov al, 1 */
            eb_byte(&c->code, 0x90); /* nop (pad to match jmp +3) */
            eb_byte(&c->code, 0x90);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX);
            st_i64(&c->code, in->a, RAX);
            return;
        }
        case OP_LT_F: emit_fcmp(c, 0xC, in); return;  /* setl (0 on unordered) */
        case OP_GT_F: emit_fcmp(c, 0xF, in); return;  /* setg */
        case OP_LE_F: emit_fcmp(c, 0xE, in); return;  /* setle */
        case OP_GE_F: emit_fcmp(c, 0xD, in); return;  /* setge */
        case OP_JMP: {
            emit_jmp_rel32(c, 0xE9, 0, (int32_t)in->imm);
            return;
        }
        case OP_JMPIF: {
            ld_i64(&c->code, RAX, in->a);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX); /* test rax, rax */
            emit_jmp_rel32(c, 0x0F, 0x85, (int32_t)in->imm); /* jne rel32 */
            return;
        }
        case OP_JMPIFNOT: {
            ld_i64(&c->code, RAX, in->a);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);
            emit_jmp_rel32(c, 0x0F, 0x84, (int32_t)in->imm); /* je rel32 */
            return;
        }
        case OP_RET: {
            if (in->k == IR_RET_NONE) { emit_ret_none(c); return; }
            if (in->k == RK_I64) { ld_i64(&c->code, RAX, in->a); emit_ret_i64(c, RAX); return; }
            if (in->k == RK_F64) {
                /* Box the float via a helper. For now, fall back. */
                emit_fallback(c, pc);
                return;
            }
            /* OBJ return - fall back to the interpreter for now. */
            emit_fallback(c, pc);
            return;
        }
        default:
            emit_fallback(c, pc);
            return;
    }
}

/* ---- public API ---- */

struct SxlJitCtx {
    /* Pool of mmap'd executable regions. We keep them all alive for the
     * program's run; they're freed on ctx destroy. */
    struct JitChunk *chunks;
    SxlJitStats stats;
};

typedef struct JitChunk {
    struct JitChunk *next;
    void *mem;        /* the mmap'd region (R-X after we finish) */
    size_t size;
} JitChunk;

SxlJitCtx *sxl_jit_ctx_new(void) {
    SxlJitCtx *c = calloc(1, sizeof(*c));
    return c;
}
void sxl_jit_ctx_reset(SxlJitCtx *ctx) {
    JitChunk *c = ctx->chunks;
    while (c) { JitChunk *n = c->next; munmap(c->mem, c->size); free(c); c = n; }
    ctx->chunks = NULL;
    memset(&ctx->stats, 0, sizeof(ctx->stats));
}
void sxl_jit_ctx_free(SxlJitCtx *ctx) {
    if (!ctx) return;
    sxl_jit_ctx_reset(ctx);
    free(ctx);
}
void sxl_jit_stats(const SxlJitCtx *ctx, SxlJitStats *out) { *out = ctx->stats; }
void sxl_jit_stats_reset(SxlJitCtx *ctx) { memset(&ctx->stats, 0, sizeof(ctx->stats)); }

bool sxl_jit_compile(SxlJitCtx *ctx, IrFunc *fn) {
    /* Pre-check: every op in the body must be JIT-supported. If even one
     * op is unsupported, we bail and let the interpreter run the whole
     * function. This "all-or-nothing" policy is simpler and safer than
     * emitting per-op fallback calls: the interpreter is already fast for
     * the mixed numeric/object case, and the win from JIT only materializes
     * when the hot inner loop is purely numeric (which is exactly the case
     * where every op IS supported). */
    if (fn->n_code == 0 || fn->n_code > 4096) { ctx->stats.fell_back++; return false; }
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        if (!op_is_jit_supported(fn->code[pc].op)) {
            ctx->stats.fell_back++;
            return false;
        }
        /* OP_MOV with RK_OBJ also unsupported (we only do i64/f64 MOV). */
        if (fn->code[pc].op == OP_MOV && fn->code[pc].k == RK_OBJ) {
            ctx->stats.fell_back++;
            return false;
        }
        /* OP_RET with RK_OBJ unsupported (we only box i64 returns). */
        if (fn->code[pc].op == OP_RET && fn->code[pc].k == RK_OBJ) {
            ctx->stats.fell_back++;
            return false;
        }
        /* OP_RET with RK_F64 needs a box helper - bail for now. */
        if (fn->code[pc].op == OP_RET && fn->code[pc].k == RK_F64) {
            ctx->stats.fell_back++;
            return false;
        }
    }

    JitCompiler c = {0};
    c.fn = fn;
    eb_init(&c.code);

    emit_prologue(&c.code);

    for (s32 pc = 0; pc < fn->n_code; pc++) {
        compile_instr(&c, &fn->code[pc], pc);
    }

    /* If the last instr wasn't a RET, emit a None return. */
    if (fn->n_code == 0 || fn->code[fn->n_code - 1].op != OP_RET) {
        emit_ret_none(&c);
    }

    /* Fix up jumps. */
    for (size_t i = 0; i < c.patches.count; i++) {
        Patch *p = &c.patches.items[i];
        size_t target_off = pom_lookup(&c.pc_off, p->target_pc);
        int32_t disp = (int32_t)(target_off - (p->patch_pos + 4));
        c.code.buf[p->patch_pos + 0] = disp & 0xff;
        c.code.buf[p->patch_pos + 1] = (disp >> 8) & 0xff;
        c.code.buf[p->patch_pos + 2] = (disp >> 16) & 0xff;
        c.code.buf[p->patch_pos + 3] = (disp >> 24) & 0xff;
    }

    /* Copy into mmap'd exec memory. */
    size_t sz = c.code.len;
    size_t page = sysconf(_SC_PAGESIZE);
    size_t mapped = ((sz + page - 1) / page) * page;

    void *mem = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        eb_free(&c.code); free(c.patches.items); free(c.pc_off.items);
        ctx->stats.fell_back++;
        return false;
    }
    memcpy(mem, c.code.buf, sz);
    if (mprotect(mem, mapped, PROT_READ | PROT_EXEC) != 0) {
        munmap(mem, mapped);
        eb_free(&c.code); free(c.patches.items); free(c.pc_off.items);
        ctx->stats.fell_back++;
        return false;
    }

    JitChunk *chunk = malloc(sizeof(JitChunk));
    chunk->mem = mem; chunk->size = mapped; chunk->next = ctx->chunks;
    ctx->chunks = chunk;

    fn->jit_entry = mem;
    ctx->stats.compiled++;
    ctx->stats.code_bytes += sz;

    if (getenv("SXL_JIT_DUMP")) {
        fprintf(stderr, "[jit] %s: %zu bytes at %p\n", fn->name, sz, mem);
        for (size_t i = 0; i < sz; i++) {
            fprintf(stderr, "%02x ", ((unsigned char*)mem)[i]);
            if ((i & 15) == 15) fprintf(stderr, "\n");
        }
        fprintf(stderr, "\n");
    }

    eb_free(&c.code); free(c.patches.items); free(c.pc_off.items);
    return true;
}

/* ---- box helpers (C) ----
 * These build a boxed SxlValue from an unboxed scalar and return it via
 * the normal C ABI. The JIT calls them at every RET so we don't have to
 * reproduce the ABI's struct-return classification (which is INTEGER+SSE
 * for our 16-byte { kind; union{ i64; f64; obj } }). */

SxlValue sxl_jit_box_i(s64 v) {
    SxlValue x = {0};
    x.kind = VAL_INT;
    x.u.i = v;
    return x;
}
SxlValue sxl_jit_box_f(f64 v) {
    SxlValue x = {0};
    x.kind = VAL_FLOAT;
    x.u.f = v;
    return x;
}
SxlValue sxl_jit_box_none(void) {
    SxlValue x = {0};
    x.kind = VAL_NONE;
    return x;
}

/* The fallback helper is never called now (we bail at compile time instead),
 * but we keep a stub so the `extern` declaration in the fallback emit path
 * resolves. It just returns the next pc. */
int sxl_jit_step(SxlVmFrame *f, IrFunc *fn, SxlScope *globals,
                 SxlLoc loc, bool *ok, int pc) {
    (void)f; (void)fn; (void)globals; (void)loc; (void)ok;
    return pc + 1;
}
