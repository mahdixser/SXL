/*
 * SXL - x86-64 JIT backend implementation (Phase 3: v1.8.0 base,
 * v1.9.0 completion).
 *
 * See jit.h for the design. This file is a self-contained IR-to-x86-64
 * compiler. It emits machine bytes into a growable buffer, fixes up jump
 * targets in a second pass, then copies the result into mmap'd executable
 * memory (RW while writing, then mprotect'd to R-X for W^X safety).
 *
 * Register allocation is deliberately trivial: every IR register lives at
 * a fixed offset in the VmFrame the caller passes in. We load the three
 * frame pointers (ri, rf, ro) into r13/r14/r15 at entry and use them as
 * base registers for all register accesses. rbx holds the globals pointer,
 * r12 holds the frame pointer itself (needed to pass `frame` to C helper
 * calls). No spilling, no live ranges - the VmFrame IS the register file.
 *
 * Calling convention (System V AMD64):
 *   entry args: rdi=frame, rsi=globals, rdx=&loc, rcx=ok
 *   we keep:    frame -> r12, globals -> rbx,
 *               ri -> r13, rf -> r14, ro -> r15
 *               ok  -> [rsp+8], &loc -> [rsp+0]   (pushed in the prologue)
 *   return:     the boxed SxlValue result, returned exactly as the C ABI
 *               classifies our 16-byte { kind; union } struct (rax:rdx).
 *               Every return path funnels through a C boxing helper, so
 *               the classification is done by the compiler, not by hand.
 *
 * Stack alignment: at function entry rsp % 16 == 8 (the return address was
 * just pushed). The prologue pushes 8 slots (64 bytes), so rsp % 16 is
 * still 8 inside the body. The SysV ABI requires rsp % 16 == 0 IMMEDIATELY
 * BEFORE a call instruction, so every emitted call is wrapped in a
 * sub rsp,8 / add rsp,8 pair (see emit_call_addr). v1.8.0 skipped this for
 * the boxing helpers; that worked only because the tiny helpers compiled
 * without aligned SSE spills - it is not guaranteed, so the wrappers are
 * mandatory now.
 *
 * Fallback: any op that is not lowered natively is emitted as a `call` to
 * sxl_jit_step (vm.c), which executes exactly that one instruction with
 * interpreter semantics against the live frame and returns the next pc.
 * On error it returns -1 with *ok = false and the emitted code jumps to
 * the per-function error epilogue. This keeps the JIT correct for the
 * full IR while the hot numeric inner loop runs natively.
 */
#include "jit.h"
#include "../semantic/rt_bridge.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

/* The IR function registry (vm.c) - CALL_USER's callee index resolves
 * through it at compile time. */
extern IrFunc **g_ir_registry;
extern int      g_ir_registry_n;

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
/* mov r32, imm32 (zero-extends into the full register) */
static void mov_imm32(EmitBuf *e, int dst, uint32_t imm) {
    if (dst >= 8) { rex(e, false, false, false, true); }
    eb_byte(e, 0xB8 + (dst & 7));
    eb_dword(e, imm);
}

/* ---- register-to-register moves used for helper-call arguments ---- */
static void mov_rr(EmitBuf *e, int dst, int src) {
    /* mov dst, src : opcode 89 /r, dst in rm field, src in reg field */
    rex(e, true, src >= 8, false, dst >= 8);
    eb_byte(e, 0x89);
    modrm(e, 3, src & 7, dst & 7);
}

/* ---- stack slot access (prologue pushes: [rsp+0]=&loc, [rsp+8]=ok) ---- */
static void ld_stack(EmitBuf *e, int dst, int off) {
    rex(e, true, dst >= 8, false, false);
    eb_byte(e, 0x8B);
    modrm(e, 1, dst & 7, 4);       /* rm=4 -> SIB required */
    sib(e, 0, 4, RSP);
    eb_byte(e, (uint8_t)off);
}
static void st_stack(EmitBuf *e, int off, int src) {
    rex(e, true, src >= 8, false, false);
    eb_byte(e, 0x89);
    modrm(e, 1, src & 7, 4);
    sib(e, 0, 4, RSP);
    eb_byte(e, (uint8_t)off);
}

/* ---- arithmetic helpers ----
 * We do all i64 arithmetic in RAX (load operands, op, store result). This
 * is the simplest correct scheme; the register pressure is fine because
 * we only need one accumulator for these straight-line ops. */

static void emit_prologue(EmitBuf *e) {
    /* push callee-saved: rbp, rbx, r12, r13, r14, r15, then ok (rcx) and
     * &loc (rdx) as two stack slots. Stack afterwards:
     *   [rsp+0]  = &loc    (pushed last, on top)
     *   [rsp+8]  = ok      */
    eb_byte(e, 0x55);                                  /* push rbp */
    eb_byte(e, 0x53);                                  /* push rbx */
    rex(e, false, false, false, true); eb_byte(e, 0x54); /* push r12 */
    rex(e, false, false, false, true); eb_byte(e, 0x55); /* push r13 */
    rex(e, false, false, false, true); eb_byte(e, 0x56); /* push r14 */
    rex(e, false, false, false, true); eb_byte(e, 0x57); /* push r15 */
    eb_byte(e, 0x51);                                  /* push rcx (ok)  */
    eb_byte(e, 0x52);                                  /* push rdx (&loc) */
    mov_rr(e, R12, RDI);                               /* r12 = frame */
    mov_rr(e, RBX, RSI);                               /* rbx = globals */
    /* r13 = [rdi+0]  (ri)   dst=r13>=8 so R=1; base rdi<8 so B=0.
     * rdi as rm=7 in mod=0 means [rdi] directly - no SIB needed (only
     * rm=4 RSP/R12 and rm=5 RBP need SIB/disp trickery in mod=0). */
    rex(e, true, true, false, false); eb_byte(e, 0x8B); modrm(e, 0, R13 & 7, RDI);
    /* r14 = [rdi+8]  (rf)   dst=r14>=8 so R=1. mod=1 disp8=8. */
    rex(e, true, true, false, false); eb_byte(e, 0x8B);
    modrm(e, 1, R14 & 7, RDI); eb_byte(e, 8);
    /* r15 = [rdi+16] (ro)   dst=r15>=8 so R=1. mod=1 disp8=16. */
    rex(e, true, true, false, false); eb_byte(e, 0x8B);
    modrm(e, 1, R15 & 7, RDI); eb_byte(e, 16);
}

static void emit_epilogue(EmitBuf *e) {
    /* Discard the two stack slots (ok, &loc) we pushed in the prologue,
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
 * pass walk the patch list and write the real displacement. Two kinds of
 * patch targets:
 *   - pc-relative: jump to the byte offset of IR instruction `target_pc`
 *     (control flow: JMP/JMPIF/JMPIFNOT)
 *   - absolute: jump to a byte offset inside the emitted code (the div-by-
 *     zero escape hatch and the error epilogue). */
typedef struct { size_t patch_pos; int32_t target_pc; size_t abs_off; bool is_abs; } Patch;
typedef struct {
    Patch *items; size_t count, cap;
} PatchList;

static void pl_add(PatchList *p, size_t patch_pos, int32_t target_pc) {
    if (p->count >= p->cap) { p->cap = p->cap ? p->cap * 2 : 16; p->items = realloc(p->items, p->cap * sizeof(Patch)); }
    p->items[p->count] = (Patch){ patch_pos, target_pc, 0, false };
    p->count++;
}
static void pl_add_abs(PatchList *p, size_t patch_pos, size_t abs_off) {
    if (p->count >= p->cap) { p->cap = p->cap ? p->cap * 2 : 16; p->items = realloc(p->items, p->cap * sizeof(Patch)); }
    p->items[p->count] = (Patch){ patch_pos, 0, abs_off, true };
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

/* Emit a 5-byte rel32 jmp/jcc. opcode is 0xE9 (jmp) or 0x0F 8x (jcc near).
 * The target is the byte offset of IR instruction target_pc. */
static void emit_jmp_rel32(JitCompiler *c, uint8_t opc1, uint8_t opc2, int32_t target_pc) {
    if (opc1) eb_byte(&c->code, opc1);
    if (opc2) eb_byte(&c->code, opc2);
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);   /* placeholder */
    pl_add(&c->patches, patch, target_pc);
}

/* ---- call wrapper ----
 * rsp % 16 == 8 at every point in the function body (entry 8, prologue
 * pushes 64). The ABI requires rsp % 16 == 0 immediately before a call,
 * so every emitted call goes through this: sub rsp,8 / mov rax,addr /
 * call rax / add rsp,8. */
static void emit_call_addr(EmitBuf *e, uint64_t addr) {
    rex(e, true, false, false, false); eb_byte(e, 0x83);
    modrm(e, 3, 5, RSP); eb_byte(e, 8);            /* sub rsp, 8 */
    mov_imm64(e, RAX, addr);
    rex(e, true, false, false, false); eb_byte(e, 0xFF);
    modrm(e, 3, 2, RAX);                           /* call rax */
    rex(e, true, false, false, false); eb_byte(e, 0x83);
    modrm(e, 3, 0, RSP); eb_byte(e, 8);            /* add rsp, 8 */
}

/* ---- per-op fallback: sxl_jit_step ----
 * Signature (in emitted-argument order rdi..r9):
 *   int sxl_jit_step(SxlVmFrame *f, IrFunc *fn, SxlScope *globals,
 *                    bool *ok, SxlLoc *loc, int pc);
 * It runs exactly one instruction and returns the next pc, or -1 on
 * error. Afterwards we branch to the error epilogue when it failed. */
extern int sxl_jit_step(SxlVmFrame *f, IrFunc *fn, SxlScope *globals,
                        bool *ok, SxlLoc *loc, int pc);

/* Emit a call to sxl_jit_step for instruction `pc`, then propagate the
 * error flag. Args: rdi=frame(r12), rsi=fn(imm64), rdx=globals(rbx),
 * rcx=ok([rsp+8]), r8=&loc([rsp+0]), r9d=pc(imm32). */
static void emit_fallback(JitCompiler *c, int pc) {
    mov_rr(&c->code, RDI, R12);
    mov_imm64(&c->code, RSI, (uint64_t)(uintptr_t)c->fn);
    mov_rr(&c->code, RDX, RBX);
    ld_stack(&c->code, RCX, 8);                    /* ok */
    ld_stack(&c->code, R8, 0);                     /* &loc */
    mov_imm32(&c->code, R9, (uint32_t)pc);
    emit_call_addr(&c->code, (uint64_t)(uintptr_t)sxl_jit_step);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);   /* test eax, eax */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);        /* js rel32 */
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    pl_add_abs(&c->patches, patch, 0);             /* abs_off filled later */
}

/* ---- return helpers ----
 * Rather than try to manually match the SXL ABI for returning a 16-byte
 * SxlValue { kind; union{ i, f, obj } }, we call a small C helper that
 * builds the SxlValue and returns it. The helper is one `call` per return;
 * the cost is negligible compared to the loop body we just ran natively.
 * The helper's return registers are left untouched by the epilogue. */

/* Implemented in jit.c (below the compile function). */
SxlValue sxl_jit_box_i(s64 v);
SxlValue sxl_jit_box_f(f64 v);
SxlValue sxl_jit_box_none(void);
SxlValue sxl_jit_ret_obj(SxlVmFrame *f, int src);

static void emit_ret_i64(JitCompiler *c, int reg_with_value) {
    if (reg_with_value != RDI) mov_rr(&c->code, RDI, reg_with_value);
    emit_call_addr(&c->code, (uint64_t)(uintptr_t)sxl_jit_box_i);
    emit_epilogue(&c->code);
}
static void emit_ret_f64(JitCompiler *c, int reg_idx) {
    ld_f64(&c->code, 0, reg_idx);                  /* arg: xmm0 = rf[a] */
    emit_call_addr(&c->code, (uint64_t)(uintptr_t)sxl_jit_box_f);
    emit_epilogue(&c->code);
}
static void emit_ret_obj(JitCompiler *c, int reg_idx) {
    mov_rr(&c->code, RDI, R12);                    /* arg1: frame */
    mov_imm32(&c->code, RSI, (uint32_t)reg_idx);   /* arg2: src */
    emit_call_addr(&c->code, (uint64_t)(uintptr_t)sxl_jit_ret_obj);
    emit_epilogue(&c->code);
}
static void emit_ret_none(JitCompiler *c) {
    emit_call_addr(&c->code, (uint64_t)(uintptr_t)sxl_jit_box_none);
    emit_epilogue(&c->code);
}

/* Emit a comparison: load b,c into rax,rcx; cmp; setcc al; movzx eax, al;
 * store eax to ri[a]. cc is the SETcc opcode low byte (e.g. 0x94=SETE).
 * CMP rax, rcx computes rax - rcx, so SETcc reads as ri[b] <op> ri[c]. */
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
    /* Two-operand form "OP rax, rcx": reg field = src (rcx), rm field =
     * dst (rax), except IMUL which is "imul dst, src" (dst = reg field). */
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

/* ---- float helpers ----
 * SSE operand order gotcha (this bit v1.8.0, which stored the result of
 * ADDSD/SUBSD/MULSD from the wrong register): the DESTINATION of
 * "0F 5x /r" is the reg field, so "addsd xmm0, xmm1" is ModRM(3, 0, 1).
 * We always compute into xmm0 and store xmm0. */
static void emit_farith(JitCompiler *c, uint8_t op, IrInstr *in) {
    ld_f64(&c->code, 0, in->b); ld_f64(&c->code, 1, in->c);
    eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, op);
    modrm(&c->code, 3, 0, 1);                      /* op xmm0, xmm1 */
    st_f64(&c->code, in->a, 0);
}

/* Emit a float comparison for LT/GT/LE/GE.
 *
 * UCOMISD only sets ZF, PF and CF (SF/OF are cleared), so the signed
 * SETcc forms (setl/setg/...) NEVER fire after it - v1.8.0 used them and
 * its float comparisons silently returned 0 for every input. The correct
 * forms read CF/ZF: SETA (0F 97, CF=0 && ZF=0) and SETAE (0F 93, CF=0).
 * Both exclude the unordered case (CF=1 on NaN), which is exactly SXL's
 * documented behaviour for <, >, <=, >=.
 *
 * Operand order picks the direction: UCOMISD first, second sets CF=1
 * when first < second. So:
 *   b <  c   -> UCOMISD xmm1(c), xmm0(b); SETA   (c > b, ordered)
 *   b >  c   -> UCOMISD xmm0(b), xmm1(c); SETA   (b > c, ordered)
 *   b <= c   -> UCOMISD xmm1(c), xmm0(b); SETAE  (c >= b, ordered)
 *   b >= c   -> UCOMISD xmm0(b), xmm1(c); SETAE  (b >= c, ordered) */
static void emit_fcmp(JitCompiler *c, bool reversed, uint8_t setcc, IrInstr *in) {
    if (reversed) {
        /* UCOMISD xmm1(c), xmm0(b) - flags describe c vs b */
        ld_f64(&c->code, 1, in->c);
        ld_f64(&c->code, 0, in->b);
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
        modrm(&c->code, 3, 1, 0);   /* ucomisd xmm1, xmm0 */
    } else {
        /* UCOMISD xmm0(b), xmm1(c) - flags describe b vs c */
        ld_f64(&c->code, 0, in->b);
        ld_f64(&c->code, 1, in->c);
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
        modrm(&c->code, 3, 0, 1);   /* ucomisd xmm0, xmm1 */
    }
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, setcc);
    modrm(&c->code, 3, 0, RAX);  /* seta / setae al */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX); /* movzx eax, al */
    st_i64(&c->code, in->a, RAX);
}

/* EQ_F: 1 when b == c, 0 when unordered (NaN == anything -> 0).
 * NE_F: 1 when b != c INCLUDING unordered (NaN != anything -> 1),
 * matching the interpreter's C `!=` on doubles. */
static void emit_feq(JitCompiler *c, bool eq, IrInstr *in) {
    ld_f64(&c->code, 0, in->b);
    ld_f64(&c->code, 1, in->c);
    eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
    modrm(&c->code, 3, 0, 1);                      /* ucomisd xmm0, xmm1 */
    if (eq) {
        eb_byte(&c->code, 0x7A); eb_byte(&c->code, 0x05);   /* jp +5 -> xor */
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x94); modrm(&c->code, 3, 0, RAX); /* sete al */
        eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x02);   /* jmp +2 -> movzx */
        eb_byte(&c->code, 0x31); eb_byte(&c->code, 0xC0);   /* xor eax, eax */
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX); /* movzx */
    } else {
        eb_byte(&c->code, 0x7A); eb_byte(&c->code, 0x05);   /* jp +5 -> mov al,1 */
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x95); modrm(&c->code, 3, 0, RAX); /* setne al */
        eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x02);   /* jmp +2 -> movzx */
        eb_byte(&c->code, 0xB0); eb_byte(&c->code, 0x01);   /* mov al, 1 (unordered !=) */
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX); /* movzx */
    }
    st_i64(&c->code, in->a, RAX);
}

/* ---- C helpers the emitted code calls ----
 * Each one mirrors the interpreter's exact semantics for one op class
 * (vm.c's vm_step is the reference). Frame-register writes release the
 * destination OBJ register first, exactly like frame_set_obj, so the VM's
 * frame teardown stays correct. */

void sxl_jit_mov_obj(SxlVmFrame *f, int dst, int src) {
    sxl_rt_release(f->ro[dst]);
    f->ro[dst] = sxl_rt_retain(f->ro[src]);
}

void sxl_jit_ldc_obj(SxlVmFrame *f, IrFunc *fn, int dst, int ci) {
    sxl_rt_release(f->ro[dst]);
    f->ro[dst] = sxl_rt_retain(fn->consts[ci]);
}

void sxl_jit_box_reg(SxlVmFrame *f, int dst, int src, int kind) {
    SxlValue b = {0};
    if (kind == RK_F64) { b.kind = VAL_FLOAT; b.u.f = f->rf[src]; }
    else                { b.kind = VAL_INT;   b.u.i = f->ri[src]; }
    sxl_rt_release(f->ro[dst]);
    f->ro[dst] = b;
}

/* OBJ return: ownership transfer (Phase 4 native refcounting) - the
 * frame's reference becomes the result; the register is cleared to NONE so
 * the post-JIT teardown release becomes a no-op. One retain+release pair
 * saved per object return. */
SxlValue sxl_jit_ret_obj(SxlVmFrame *f, int src) {
    SxlValue r = f->ro[src];
    f->ro[src].kind = VAL_NONE;
    return r;
}

/* CALL_USER lowered natively: the caller's loop runs native and the call
 * itself is one C call away - sxl_vm_call enters the callee (JIT'd code or
 * interpreter). Returns 0 on success, -1 on error (*ok already false). */
int sxl_jit_call_user(SxlVmFrame *f, int dst, IrFunc *callee, int argbase,
                      int argc, SxlScope *globals, SxlLoc *loc, bool *ok) {
    bool cok = true;
    SxlValue r = sxl_vm_call(callee, &f->ro[argbase], argc, globals, *loc, &cok);
    if (!cok) { *ok = false; sxl_rt_release(r); return -1; }
    sxl_rt_release(f->ro[dst]);
    f->ro[dst] = r;
    return 0;
}

/* Emit CALL_USER:
 *   sxl_jit_call_user(frame, dst, callee, argbase, argc, globals, &loc, ok)
 * 8 args -> rdi frame(r12), esi dst(imm32), rdx callee(imm64, known at
 * compile time from the registry), ecx argbase(imm32), r8d argc(imm32),
 * r9 globals(rbx), stack: &loc, ok (copied from the prologue slots). */
static void emit_call_user(JitCompiler *c, IrInstr *in, int pc) {
    IrFunc *callee = (in->b >= 0 && in->b < g_ir_registry_n)
                     ? g_ir_registry[in->b] : NULL;
    if (!callee) { emit_fallback(c, pc); return; }  /* step raises the error */
    mov_rr(&c->code, RDI, R12);
    mov_imm32(&c->code, RSI, (uint32_t)in->a);
    mov_imm64(&c->code, RDX, (uint64_t)(uintptr_t)callee);
    mov_imm32(&c->code, RCX, (uint32_t)(int32_t)in->imm);
    mov_imm32(&c->code, R8, (uint32_t)in->c);
    mov_rr(&c->code, R9, RBX);
    /* 7th/8th args on the stack. Current slots: [rsp+0]=&loc, [rsp+8]=ok.
     * After sub rsp,8 they sit at [rsp+8]/[rsp+16]; copy to [rsp]/[rsp+8]
     * as the call's stack arguments. */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 8);   /* sub rsp, 8 */
    ld_stack(&c->code, RAX, 8);                          /* rax = &loc   */
    st_stack(&c->code, 0, RAX);                          /* arg7 = &loc  */
    ld_stack(&c->code, RAX, 16);                         /* rax = ok     */
    st_stack(&c->code, 8, RAX);                          /* arg8 = ok    */
    mov_imm64(&c->code, RAX, (uint64_t)(uintptr_t)sxl_jit_call_user);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xFF);
    modrm(&c->code, 3, 2, RAX);                          /* call rax */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 0, RSP); eb_byte(&c->code, 8);    /* add rsp, 8 */
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX); /* test eax, eax */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);      /* js rel32 */
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    pl_add_abs(&c->patches, patch, 0);
}

/* ---- the main compile loop ---- */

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
             * movq rax -> xmm0. The GPR->XMM form of movq is 66 REX.W
             * 0F 6E (REX.W widens the 32-bit movd to 64); without the
             * REX.W this assembles as MOVD and loads only the low half. */
            mov_imm64(&c->code, RAX, *(uint64_t*)&in->fimm);
            eb_byte(&c->code, 0x66); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x6E);
            modrm(&c->code, 3, 0, RAX);   /* movq xmm0, rax */
            st_f64(&c->code, in->a, 0);
            return;
        }
        case OP_LDC_OBJ: {
            /* sxl_jit_ldc_obj(frame, fn, dst, const_idx) - retained copy */
            mov_rr(&c->code, RDI, R12);
            mov_imm64(&c->code, RSI, (uint64_t)(uintptr_t)c->fn);
            mov_imm32(&c->code, RDX, (uint32_t)in->a);   /* dst */
            mov_imm32(&c->code, RCX, (uint32_t)in->b);   /* const idx */
            emit_call_addr(&c->code, (uint64_t)(uintptr_t)sxl_jit_ldc_obj);
            return;
        }
        case OP_MOV: {
            if (in->k == RK_I64) { ld_i64(&c->code, RAX, in->b); st_i64(&c->code, in->a, RAX); }
            else if (in->k == RK_F64) { ld_f64(&c->code, 0, in->b); st_f64(&c->code, in->a, 0); }
            else {
                /* RK_OBJ: sxl_jit_mov_obj(frame, dst, src) */
                mov_rr(&c->code, RDI, R12);
                mov_imm32(&c->code, RSI, (uint32_t)in->a);
                mov_imm32(&c->code, RDX, (uint32_t)in->b);
                emit_call_addr(&c->code, (uint64_t)(uintptr_t)sxl_jit_mov_obj);
            }
            return;
        }
        case OP_BOX: case OP_BOX_RELEASE: {
            if (in->k == RK_I64 || in->k == RK_F64) {
                /* sxl_jit_box_reg(frame, dst, src, kind) - both opcodes
                 * share the interpreter's box+store semantics. */
                mov_rr(&c->code, RDI, R12);
                mov_imm32(&c->code, RSI, (uint32_t)in->a);
                mov_imm32(&c->code, RDX, (uint32_t)in->b);
                mov_imm32(&c->code, RCX, (uint32_t)in->k);
                emit_call_addr(&c->code, (uint64_t)(uintptr_t)sxl_jit_box_reg);
            } else {
                emit_fallback(c, pc);   /* OBJ->OBJ "box": retain via step */
            }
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
        case OP_DIV_I: {
            /* SXL's `/` on two ints produces a FLOAT (the interpreter
             * stores (f64)b/(f64)c into rf[a]) with a divide-by-zero
             * runtime error. Check the divisor, escape to the step helper
             * on zero (which raises exactly like the VM), otherwise
             * cvtsi2sd both operands and divsd. */
            ld_i64(&c->code, RAX, in->b);
            ld_i64(&c->code, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RCX, RCX);           /* test rcx, rcx */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);   /* jz rel32 */
            size_t patch = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A); modrm(&c->code, 3, 0, RAX); /* cvtsi2sd xmm0, rax */
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A); modrm(&c->code, 3, 1, RCX); /* cvtsi2sd xmm1, rcx */
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x5E);
            modrm(&c->code, 3, 0, 1);               /* divsd xmm0, xmm1 */
            st_f64(&c->code, in->a, 0);
            /* patch the jz to the fallback sequence (emitted right after) */
            size_t fb_pos = eb_pos(&c->code);
            pl_add_abs(&c->patches, patch, fb_pos);
            emit_fallback(c, pc);                   /* zero path: VM error */
            return;
        }
        case OP_FLOORDIV_I: {
            /* The interpreter uses C's `/` (truncating) - idiv matches. */
            ld_i64(&c->code, RAX, in->b);
            ld_i64(&c->code, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RCX, RCX);           /* test rcx, rcx */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);   /* jz rel32 */
            size_t patch = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x99); /* cqo */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7);
            modrm(&c->code, 3, 7, RCX);             /* idiv rcx */
            st_i64(&c->code, in->a, RAX);           /* quotient */
            size_t fb_pos = eb_pos(&c->code);
            pl_add_abs(&c->patches, patch, fb_pos);
            emit_fallback(c, pc);
            return;
        }
        case OP_MOD_I: {
            /* Python-style modulo: r = b % y; if r != 0 and sign(r) !=
             * sign(y), r += y. idiv gives the C remainder in rdx. */
            ld_i64(&c->code, RAX, in->b);
            ld_i64(&c->code, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RCX, RCX);           /* test rcx, rcx */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);   /* jz rel32 */
            size_t patch = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x99); /* cqo */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7);
            modrm(&c->code, 3, 7, RCX);             /* idiv rcx -> rdx = rem */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RDX, RDX);           /* test rdx, rdx */
            eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x0B);   /* jz +11 -> store */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
            modrm(&c->code, 3, RDX, RAX);           /* mov rax, rdx */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x31);
            modrm(&c->code, 3, RCX, RAX);           /* xor rax, rcx */
            eb_byte(&c->code, 0x79); eb_byte(&c->code, 0x03);   /* jns +3 -> store */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x01);
            modrm(&c->code, 3, RCX, RDX);           /* add rdx, rcx */
            /* store: rdx already holds the result */
            st_i64(&c->code, in->a, RDX);
            size_t fallback_pos = eb_pos(&c->code);
            pl_add_abs(&c->patches, patch, fallback_pos);
            emit_fallback(c, pc);
            return;
        }
        case OP_ADD_F: emit_farith(c, 0x58, in); return;
        case OP_SUB_F: emit_farith(c, 0x5C, in); return;
        case OP_MUL_F: emit_farith(c, 0x59, in); return;
        case OP_DIV_F:
            /* The VM raises on a 0.0 divisor, so plain divsd (which would
             * give inf) is not faithful - run it through the step helper. */
            emit_fallback(c, pc);
            return;
        case OP_NEG_F: {
            ld_f64(&c->code, 0, in->b);
            eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x57);
            modrm(&c->code, 3, 1, 1);               /* xorpd xmm1, xmm1 */
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x5C);
            modrm(&c->code, 3, 1, 0);               /* subsd xmm1, xmm0 -> -b */
            st_f64(&c->code, in->a, 1);             /* store xmm1 (v1.8.0 stored xmm0) */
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
        case OP_EQ_F: emit_feq(c, true, in); return;
        case OP_NE_F: emit_feq(c, false, in); return;
        case OP_LT_F: emit_fcmp(c, true, 0x97, in); return;   /* seta on reversed = b < c */
        case OP_GT_F: emit_fcmp(c, false, 0x97, in); return;  /* seta = b > c */
        case OP_LE_F: emit_fcmp(c, true, 0x93, in); return;   /* setae on reversed = b <= c */
        case OP_GE_F: emit_fcmp(c, false, 0x93, in); return;  /* setae = b >= c */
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
        case OP_CALL_USER: {
            emit_call_user(c, in, pc);
            return;
        }
        case OP_RET: {
            if (in->k == IR_RET_NONE) { emit_ret_none(c); return; }
            if (in->k == RK_I64) { ld_i64(&c->code, RAX, in->a); emit_ret_i64(c, RAX); return; }
            if (in->k == RK_F64) { emit_ret_f64(c, in->a); return; }
            /* OBJ return: retain through a helper, ABI returns the box. */
            emit_ret_obj(c, in->a);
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
    /* v1.9.0: the JIT covers the full IR - every op either lowers natively
     * or becomes a per-op call to sxl_jit_step (exact interpreter
     * semantics). The v1.8.0 all-or-nothing pre-check is gone; only an
     * internal size cap keeps pathological bodies on the interpreter. */
    if (fn->n_code == 0 || fn->n_code > 8192) { ctx->stats.fell_back++; return false; }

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

    /* Error epilogue: reached from every js (step/call failure) and the
     * div/mod-by-zero escape hatches. Returns None with *ok already
     * false; the VM's jit-entry teardown releases the frame. */
    size_t err_off = eb_pos(&c.code);
    emit_ret_none(&c);

    /* Fix up jumps. */
    for (size_t i = 0; i < c.patches.count; i++) {
        Patch *p = &c.patches.items[i];
        if (p->is_abs && p->abs_off == 0) continue;  /* error epilogue, below */
        size_t target_off = p->is_abs ? p->abs_off
                                      : pom_lookup(&c.pc_off, p->target_pc);
        int32_t disp = (int32_t)(target_off - (p->patch_pos + 4));
        c.code.buf[p->patch_pos + 0] = disp & 0xff;
        c.code.buf[p->patch_pos + 1] = (disp >> 8) & 0xff;
        c.code.buf[p->patch_pos + 2] = (disp >> 16) & 0xff;
        c.code.buf[p->patch_pos + 3] = (disp >> 24) & 0xff;
    }
    /* The abs patches registered with abs_off == 0 point at the error
     * epilogue (js from emit_fallback / emit_call_user). */
    for (size_t i = 0; i < c.patches.count; i++) {
        Patch *p = &c.patches.items[i];
        if (p->is_abs && p->abs_off == 0) {
            int32_t disp = (int32_t)(err_off - (p->patch_pos + 4));
            c.code.buf[p->patch_pos + 0] = disp & 0xff;
            c.code.buf[p->patch_pos + 1] = (disp >> 8) & 0xff;
            c.code.buf[p->patch_pos + 2] = (disp >> 16) & 0xff;
            c.code.buf[p->patch_pos + 3] = (disp >> 24) & 0xff;
        }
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
 * reproduce the ABI's struct-return classification (which is INTEGER+
 * INTEGER for our 16-byte { kind; union{ i64; f64; obj } } - the union
 * classifies as INTEGER, so results travel in rax:rdx and the epilogue
 * must not touch either register). */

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
