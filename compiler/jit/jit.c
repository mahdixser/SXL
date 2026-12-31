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
#include "../ir/aot_reloc.h"
#include "../semantic/rt_bridge.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#ifndef _WIN32
#include <sys/mman.h>
#include <unistd.h>
#else
#include "../core/win_compat.h"
#endif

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
/* v1.13.0 Phase C peephole: 64-bit immediates that fit in a sign-extended
 * int32 take the 7-byte MOV r/m64, imm32 form instead of the 10-byte
 * movabs. Byte-tested in tests/encoding_test.c (short LDC_I encoding). */
static void mov_imm64_or32(EmitBuf *e, int dst, uint64_t imm) {
    if ((int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX) {
        rex(e, true, false, false, dst >= 8);
        eb_byte(e, 0xC7);
        modrm(e, 3, 0, dst & 7);           /* /0 = MOV r/m64, imm32 */
        eb_dword(e, (uint32_t)(int64_t)imm);
    } else {
        mov_imm64(e, dst, imm);
    }
}
/* mov r32, imm32 (zero-extends into the full register) */
static void mov_imm32(EmitBuf *e, int dst, uint32_t imm) {
    if (dst >= 8) { rex(e, false, false, false, true); }
    eb_byte(e, 0xB8 + (dst & 7));
    eb_dword(e, imm);
}

/* ---- register-to-register moves used for helper-call arguments ---- */
static void mov_rr(EmitBuf *e, int dst, int src) {
    if (dst == src) return;                 /* peephole: mov x,x is a no-op */
    /* mov dst, src : opcode 89 /r, dst in rm field, src in reg field */
    rex(e, true, src >= 8, false, dst >= 8);
    eb_byte(e, 0x89);
    modrm(e, 3, src & 7, dst & 7);
}

/* ---- v1.25.0 true-SIMD reduce: SSE2 integer-vector helpers ----
 * paddq/punpcklqdq/movdqu/movq are SSE2 - mandatory on x86-64, so no CPU
 * dispatch (the f64 path already relies on this). Every encoding here is
 * byte-tested in tests/encoding_test.c. */
/* movq xmm, r64 : 66 REX.W 0F 6E /r (reg = xmm dst, rm = gpr src) */
static void vec_movq_to_xmm(EmitBuf *e, int dst_xmm, int src_gpr) {
    eb_byte(e, 0x66);
    rex(e, true, dst_xmm >= 8, false, src_gpr >= 8);
    eb_byte(e, 0x0F); eb_byte(e, 0x6E);
    modrm(e, 3, dst_xmm, src_gpr);
}
/* punpcklqdq xmm_a, xmm_b : 66 0F 6C /r (interleave low quads, src first).
 * NOTE the opcode: 0F 6C is PUNPCKLQDQ; 0F 62 is PUNPCKLDQ (dword) and
 * silently destroys the high lane - the v1.25.0 bring-up bug. */
static void vec_punpcklqdq(EmitBuf *e, int dst, int src) {
    eb_byte(e, 0x66);
    if ((dst | src) & 8) rex(e, false, dst >= 8, false, src >= 8);
    eb_byte(e, 0x0F); eb_byte(e, 0x6C);
    modrm(e, 3, dst, src);
}
/* movdqu xmm, [base + index*8] : F3 0F 6F /r, mod=2 SIB disp32 form -
 * same addressing shape as ld_i64 (flat is malloc'd: 8-aligned only) */
static void vec_movdqu_load(EmitBuf *e, int dst_xmm, int base, int index) {
    eb_byte(e, 0xF3);
    rex(e, false, dst_xmm >= 8, index >= 8, base >= 8);
    eb_byte(e, 0x0F); eb_byte(e, 0x6F);
    modrm(e, 2, dst_xmm, 4);
    sib(e, 3, index, base);
    eb_dword(e, 0);
}
/* paddq xmm_a, xmm_b : 66 0F D4 /r (two i64 lanes in parallel) */
static void vec_paddq(EmitBuf *e, int dst, int src) {
    eb_byte(e, 0x66);
    rex(e, false, dst >= 8, false, src >= 8);
    eb_byte(e, 0x0F); eb_byte(e, 0xD4);
    modrm(e, 3, dst, src);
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
    /* v1.12.0: ok/&loc now travel in the frame ([r12+24]/[r12+32]) - the
     * two prologue stack slots are gone, along with the epilogue's
     * matching add rsp,16. */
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
typedef struct { size_t site, resume; } OvfSite;   /* v1.39.0 */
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

/* ====================================================================
 * v1.15.0 Phase C1: linear-scan register allocation for the shared
 * codegen core.
 *
 * The v1.14 emitter treated the VmFrame as the register file: every op
 * loaded its operands into RAX/RCX (or XMM0/XMM1), computed, and stored
 * the result back through [r13+idx*8] / [r14+idx*8]. Hot loops therefore
 * paid ~3 memory accesses per instruction.
 *
 * The allocator below keeps I64 and F64 IR registers in CPU registers
 * across their live ranges:
 *
 *   - Physical pools: GPR {RBX, RBP, R15, R14*} (callee-saved: survive
 *     helper calls) + {RSI, RDI, R8, R9, R10, R11} (caller-saved: dead
 *     at every call); XMM {xmm2..xmm11} (all caller-saved on SysV).
 *     R12 stays the frame pointer, R13 the ri base, R14 the rf base
 *     unless the function has no F64 registers, RBX is freed because the
     * globals scope now travels in the frame ([f+40]).
 *   - Liveness: backward dataflow over basic blocks (per file). Live-in
 *     cached registers at join blocks are reloaded from memory, which
 *     keeps the "cached register == frame slot" invariant sound across
 *     every control-flow join; on single-predecessor blocks the
 *     fall-through cache state carries over untouched.
 *   - Sync discipline: every cache entry is either CLEAN (register ==
 *     frame slot) or DIRTY (register newer). Dirty entries are stored
 *     back before any op that reads the frame (helper calls, container
 *     fast paths, jumps); after a helper call the destination register's
 *     cache entry is invalidated because only it can change.
 *
 * Every op that participates keeps the exact VM semantics; the backend
 * agreement matrix guards behaviour byte-for-byte.
 * ==================================================================== */

/* physical GPR pool indices into the pool table */
#define GPR_POOL_MAX 10
static const int gpr_pool[GPR_POOL_MAX] = {
    RBX, RBP, R15,          /* callee-saved (always free: see frame.globals) */
    RSI, RDI, R8, R9, R10, R11, /* caller-saved */
    R14,                    /* callee-saved, used only when fn->n_f64 == 0 */
};
#define GPR_N_CALLEE 3          /* RBX, RBP, R15 (R14 appended conditionally) */
#define GPR_N_CALLER 6          /* RSI..R11 live in slots 3..8 */

#define XMM_POOL_MAX 10
/* xmm0/xmm1 are compute scratch; xmm2..xmm11 are allocatable */
static const int xmm_pool[XMM_POOL_MAX] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };

typedef struct {
    s32 vreg;      /* IR register currently held, -1 when empty */
    bool dirty;    /* register newer than the frame slot */
    s32 gen;       /* v1.23.0-wip: fork_gen at assignment time */
} PhysReg;

typedef struct {
    /* vreg -> physical pool slot (+1; 0 = not cached) */
    s32 *loc_i, *loc_f;
    PhysReg gpr[GPR_POOL_MAX];
    PhysReg xmm[XMM_POOL_MAX];
    s32 n_gpr, n_xmm;
    s32 fork_gen, region_gen;   /* v1.23.0-wip: join-unassign tracking */
    bool n_f64_zero;       /* R14 joinable to the pool */
} RegAlloc;

/* ---- liveness ----
 * Backward AND per basic block over the I64 and F64 register files.
 * Block boundaries: function entry, every jump target and every pc after
 * a conditional branch. OBJ registers stay in the frame and are not
 * tracked. */

typedef struct {
    s32 start, end;        /* pc range (inclusive) */
} Interval;

/* ---- the compiler ---- */

typedef struct {
    EmitBuf code;
    PcOffMap pc_off;
    PatchList patches;
    /* v1.39.0: overflow sites - `jo rel32` patched to the cold stubs */
    OvfSite *ovf; size_t n_ovf, cap_ovf;
    IrFunc *fn;
    bool failed;
    /* v1.15.0 Phase C1: register allocator state. NULL = allocation
     * disabled (SXL_NO_REGALLOC) - every helper below then falls back to
     * the plain frame load/store, i.e. the exact v1.14 codegen. */
    RegAlloc *ra;
    s32 *end_i, *end_f;       /* last pc that reads/writes each vreg */
    u8  *is_join;             /* per pc: jump target with >1 predecessor */
    u8  *is_target;           /* v1.23.0-wip: per pc: any jump target */
    s32  cur_pc;
    /* v1.12.0 AOT mode: when set, every pointer site is emitted as a zero
     * imm64 plus a relocation record instead of a resolved address, so the
     * SAME generator serves `sxl run` (patch now, run now) and `sxl build`
     * (patch later, from the boot loader). */
    int   aot_mode;
    s32   fn_idx;             /* fn's registry index (for REF_FN/REF_FUNC) */
    SxlAotReloc *aot; size_t n_aot, cap_aot;
} JitCompiler;

/* ---- v1.15.0 Phase C1 forward decls (bodies live below the helpers) ---- */
static void ld_i64_l(JitCompiler *c, int dst, int vreg);
static void st_i64_l(JitCompiler *c, int vreg, int src);
static void ld_f64_l(JitCompiler *c, int dst_xmm, int vreg);
static void st_f64_l(JitCompiler *c, int vreg, int src_xmm);
static void ra_flush_dirty(JitCompiler *c);
static void ra_drop_i(JitCompiler *c, int vreg);
static void ra_drop_f(JitCompiler *c, int vreg);
static void ra_kill_caller(JitCompiler *c);
static void ra_kill_scratch(JitCompiler *c, const int *regs, int n);
static void ra_before_call(JitCompiler *c);
static void ra_sync_at_fork(JitCompiler *c);
static void ra_ensure_i(JitCompiler *c, int vreg, bool preload);
static void ra_ensure_f(JitCompiler *c, int vreg, bool preload);
static void ra_prelude(JitCompiler *c, int pc);
typedef enum {
    AI_ADD, AI_SUB, AI_MUL, AI_AND, AI_OR, AI_XOR,
} ArithOp;

static void emit_iop_form(JitCompiler *c, ArithOp op, int dst, int src_reg, int src_vreg);

static void aot_add(JitCompiler *c, size_t patch_off, int kind, int32_t a, int64_t b) {
    if (c->n_aot >= c->cap_aot) { c->cap_aot = c->cap_aot ? c->cap_aot * 2 : 32; c->aot = realloc(c->aot, c->cap_aot * sizeof(SxlAotReloc)); }
    c->aot[c->n_aot++] = (SxlAotReloc){ (uint32_t)patch_off, (uint8_t)kind, {0,0,0}, a, b };
}

/* forward decls: the helpers are defined below the compiler section */
int sxl_jit_step(SxlVmFrame *f, IrFunc *fn, SxlScope *globals, bool *ok, SxlLoc *loc, int pc);
void sxl_jit_ovf_mark(void);   /* v1.39.0: overflow deopt marker */
void sxl_rt_flat_kill(SxlObject *o);   /* v1.47.0-wip: drop a list's flat i64 mirror */
int sxl_jit_op(SxlVmFrame *f, IrInstr *in, IrFunc *fn, SxlScope *globals, SxlLoc *loc, bool *ok);
int sxl_jit_call_user(SxlVmFrame *f, int dst, IrFunc *callee, int argbase, int argc, SxlScope *globals, SxlLoc *loc, bool *ok);
void sxl_jit_mov_obj(SxlVmFrame *f, int dst, int src);
void sxl_jit_ldc_obj(SxlVmFrame *f, IrFunc *fn, int dst, int ci);
void sxl_jit_box_reg(SxlVmFrame *f, int dst, int src, int kind);
SxlValue sxl_jit_box_i(s64 v);
SxlValue sxl_jit_box_f(f64 v);
SxlValue sxl_jit_box_none(void);
SxlValue sxl_jit_ret_obj(SxlVmFrame *f, int src);

/* JIT-mode resolver for the shared helper table (order == enum order). */
static void *jit_helper_addr(int id) {
    switch (id) {
        case SXH_STEP:      return (void *)(uintptr_t)sxl_jit_step;
        case SXH_OP:        return (void *)(uintptr_t)sxl_jit_op;
        case SXH_CALL_USER: return (void *)(uintptr_t)sxl_jit_call_user;
        case SXH_MOV_OBJ:   return (void *)(uintptr_t)sxl_jit_mov_obj;
        case SXH_LDC_OBJ:   return (void *)(uintptr_t)sxl_jit_ldc_obj;
        case SXH_BOX_REG:   return (void *)(uintptr_t)sxl_jit_box_reg;
        case SXH_BOX_I:     return (void *)(uintptr_t)sxl_jit_box_i;
        case SXH_BOX_F:     return (void *)(uintptr_t)sxl_jit_box_f;
        case SXH_BOX_NONE:  return (void *)(uintptr_t)sxl_jit_box_none;
        case SXH_OVF:       return (void *)(uintptr_t)sxl_jit_ovf_mark;
        case SXH_RET_OBJ:   return (void *)(uintptr_t)sxl_jit_ret_obj;
        case SXH_REL_ZERO:  return (void *)(uintptr_t)sxl_rt_release_assume_zero;
        case SXH_FLAT_KILL: return (void *)(uintptr_t)sxl_rt_flat_kill;   /* v1.47.0-wip */
    }
    return NULL;
}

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

/* ---- v1.12.0: pointer sites go through here in BOTH modes ----
 * JIT mode resolves the address immediately (byte-identical to the
 * pre-AOT output). AOT mode emits a zero imm64 at the same position and
 * records a relocation; the boot loader patches it. */
static void emit_ptr(JitCompiler *c, int reg, int kind, int32_t a, int64_t b) {
    uint64_t addr = 0;
    if (!c->aot_mode) {
        switch (kind) {
            case PREF_HELPER: addr = (uint64_t)(uintptr_t)jit_helper_addr(a); break;
            case PREF_FUNC:   addr = (uint64_t)(uintptr_t)g_ir_registry[a]; break;
            case PREF_FN:     addr = (uint64_t)(uintptr_t)g_ir_registry[a]; break;
            case PREF_INSTR:  addr = (uint64_t)(uintptr_t)&g_ir_registry[a]->code[b]; break;
        }
    }
    size_t pos = eb_pos(&c->code);
    mov_imm64(&c->code, reg, addr);
    if (c->aot_mode) aot_add(c, pos + 2, kind, a, b);  /* imm64 starts after REX+opcode */
}
/* mov r64, [r12 + disp32] - reads a frame field (loc/ok). */
static void ld_frame(EmitBuf *e, int dst, uint32_t disp) {
    rex(e, true, dst >= 8, false, true);
    eb_byte(e, 0x8B);
    modrm(e, 2, dst, 4);
    sib(e, 0, 4, R12);
    eb_dword(e, disp);
}

static void emit_call_ptr(JitCompiler *c, int kind, int32_t a, int64_t b) {
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 8);            /* sub rsp, 8 */
    emit_ptr(c, RAX, kind, a, b);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xFF);
    modrm(&c->code, 3, 2, RAX);                                  /* call rax */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 0, RSP); eb_byte(&c->code, 8);            /* add rsp, 8 */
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
    ra_sync_at_fork(c);         /* conditional path: sync, never kill */
    mov_rr(&c->code, RDI, R12);
    emit_ptr(c, RSI, PREF_FN, c->fn_idx, 0);
    ld_frame(&c->code, RDX, 40);                   /* globals (frame field, v1.15.0) */
    ld_frame(&c->code, RCX, 32);                   /* ok    (frame field) */
    ld_frame(&c->code, R8, 24);                    /* &loc  (frame field) */
    mov_imm32(&c->code, R9, (uint32_t)pc);
    emit_call_ptr(c, PREF_HELPER, SXH_STEP, 0);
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
    emit_call_ptr(c, PREF_HELPER, SXH_BOX_I, 0);
    emit_epilogue(&c->code);
}
static void emit_ret_f64(JitCompiler *c, int reg_idx) {
    ld_f64_l(c, 0, reg_idx);                       /* arg: xmm0 = rf[a] */
    emit_call_ptr(c, PREF_HELPER, SXH_BOX_F, 0);
    emit_epilogue(&c->code);
}
static void emit_ret_obj(JitCompiler *c, int reg_idx) {
    mov_rr(&c->code, RDI, R12);                    /* arg1: frame */
    mov_imm32(&c->code, RSI, (uint32_t)reg_idx);   /* arg2: src */
    emit_call_ptr(c, PREF_HELPER, SXH_RET_OBJ, 0);
    emit_epilogue(&c->code);
}
static void emit_ret_none(JitCompiler *c) {
    emit_call_ptr(c, PREF_HELPER, SXH_BOX_NONE, 0);
    emit_epilogue(&c->code);
}

/* Emit a comparison: compute ri[b] - ri[c] into the flags (one operand
 * may stay in memory - CMP r64, r/m64 or CMP r/m64, r64 - v1.15.0 Phase
 * C1), setcc, movzx, then store through the allocator (cache write when
 * the destination is cached). cc is the SETcc opcode low byte. */
static void emit_icmp(JitCompiler *c, uint8_t setcc, IrInstr *in) {
    RegAlloc *ra = c->ra;
    if (ra) ra_ensure_i(c, in->a, false);   /* setcc overwrites the slot */
    s32 sb = ra ? ra->loc_i[in->b] : 0, sc = ra ? ra->loc_i[in->c] : 0;
    int db = sb ? gpr_pool[sb - 1] : -1, dc = sc ? gpr_pool[sc - 1] : -1;
    if (db >= 0 && dc >= 0) {
        /* cmp db, dc -> flags = db - dc */
        rex(&c->code, true, dc >= 8, false, db >= 8);
        eb_byte(&c->code, 0x39); modrm(&c->code, 3, dc & 7, db & 7);
    } else if (db >= 0) {
        /* cmp db, [r13 + c*8] -> db - c */
        rex(&c->code, true, db >= 8, false, true);
        eb_byte(&c->code, 0x3B); modrm(&c->code, 2, db & 7, 4);
        sib(&c->code, 3, 4, R13);
        eb_dword(&c->code, (uint32_t)(in->c * 8));
    } else if (dc >= 0) {
        /* cmp [r13 + b*8], dc -> b - dc */
        rex(&c->code, true, dc >= 8, false, true);
        eb_byte(&c->code, 0x39); modrm(&c->code, 2, dc & 7, 4);
        sib(&c->code, 3, 4, R13);
        eb_dword(&c->code, (uint32_t)(in->b * 8));
    } else {
        ld_i64(&c->code, RAX, in->b);
        ld_i64(&c->code, RCX, in->c);
        rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x39); modrm(&c->code, 3, RCX, RAX);
    }
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x90 | (setcc & 0xf)); modrm(&c->code, 3, 0, RAX); /* setcc al */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX); /* movzx eax, al */
    st_i64_l(c, in->a, RAX);
}

/* Emit a 2-operand i64 op: ld b->rax, ld c->rcx, op, st rax->a.
 * The op is emitted by a callback to keep this compact. We use RAX as
 * accumulator. */
/* Emit "OP dst, src" for the pool-register world: dst is any physical
 * GPR; src is either a physical GPR (src_reg >= 0) or the frame slot
 * src_vreg (memory operand form - one instruction, no separate load).
 * v1.15.0 Phase C1. rm-form opcodes (dst = r/m): ADD 01, SUB 29, AND 21,
 * OR 09, XOR 31; reg-form counterparts (dst = reg): 03, 2B, 23, 0B, 33;
 * IMUL is reg-only (0F AF, dst = reg, src = r/m). */
/* indexed by ArithOp (AI_ADD, AI_SUB, AI_MUL, AI_AND, AI_OR, AI_XOR);
 * AI_MUL is handled by the IMUL form in emit_iop_form, never these. */
static const uint8_t rm_form[6] = { 0x01, 0x29, 0, 0x21, 0x09, 0x31 };
static const uint8_t reg_form[6] = { 0x03, 0x2B, 0, 0x23, 0x0B, 0x33 };

/* v1.39.0: overflow deopt marker. Called from the per-site cold stubs:
 * sets the deopt flag; the native function keeps running on wrapped
 * values (harmless: arithmetic is trap-free and object registers stay
 * valid), the outermost VM wrapper sees the flag and the evaluator
 * re-runs the call with exact bigint semantics. */
void sxl_jit_ovf_mark(void) {
    static long long g_ovf_marks = 0;
    if (getenv("SXL_OVF_TRACE")) fprintf(stderr, "[ovf] mark #%lld\n", ++g_ovf_marks);
    sxl_deopt_request();
}

/* record an overflow site: emits `jCC rel32` (patched later to the stub);
 * CC2 == 0 means JO (0x88) */
static void jit_ovf_site2(JitCompiler *c, unsigned char cc) {
    if (getenv("SXL_NO_OVF_STUBS")) return;   /* temporary bisect switch */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, cc);
    size_t site = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    if (c->n_ovf >= c->cap_ovf) {
        c->cap_ovf = c->cap_ovf ? c->cap_ovf * 2 : 16;
        c->ovf = realloc(c->ovf, c->cap_ovf * sizeof(*c->ovf));
    }
    c->ovf[c->n_ovf++] = (OvfSite){ site, eb_pos(&c->code) };
}

/* append the out-of-line stubs and patch the jCC rel32s. The stub sets
 * the deopt flag, then jumps to the function's None-return epilogue: the
 * native call returns cleanly (frame/arena teardown stays balanced), the
 * outermost VM wrapper sees the flag and the evaluator re-runs the whole
 * call with exact bigint semantics. */
static void jit_emit_ovf_stubs(JitCompiler *c, size_t err_off) {
    for (size_t k = 0; k < c->n_ovf; k++) {
        size_t stub = c->code.len;
        /* the site records the rel32 position: next insn = site + 4 */
        int32_t rel = (int32_t)(stub - (c->ovf[k].site + 4));
        memcpy(c->code.buf + c->ovf[k].site, &rel, 4);
        emit_call_ptr(c, PREF_HELPER, SXH_OVF, 0);
        eb_byte(&c->code, 0xE9);                  /* jmp err epilogue */
        size_t jp = eb_pos(&c->code);
        eb_dword(&c->code, 0);
        int32_t brel = (int32_t)(err_off - (jp + 4));
        memcpy(c->code.buf + jp, &brel, 4);
    }
    free(c->ovf); c->ovf = NULL; c->n_ovf = c->cap_ovf = 0;
}

static void emit_iop_form_inner(JitCompiler *c, ArithOp op, int dst, int src_reg, int src_vreg) {
    EmitBuf *e = &c->code;
    if (op == AI_MUL) {
        rex(e, true, dst >= 8, false, src_reg >= 8 || src_reg < 0);
        eb_byte(e, 0x0F); eb_byte(e, 0xAF);
        if (src_reg >= 0) modrm(e, 3, dst & 7, src_reg & 7);
        else { modrm(e, 2, dst & 7, 4); sib(e, 3, 4, R13); eb_dword(e, (uint32_t)(src_vreg * 8)); }
        return;
    }
    if (src_reg >= 0) {
        /* OP dst, src  (dst in r/m, src in reg) */
        rex(e, true, src_reg >= 8, false, dst >= 8);
        eb_byte(e, rm_form[op]);
        modrm(e, 3, src_reg & 7, dst & 7);
    } else {
        /* OP dst, [r13 + vreg*8]  (dst in reg, src in memory) */
        rex(e, true, dst >= 8, false, true);
        eb_byte(e, reg_form[op]);
        modrm(e, 2, dst & 7, 4);
        sib(e, 3, 4, R13);
        eb_dword(e, (uint32_t)(src_vreg * 8));
    }
}

/* v1.39.0: add/sub/mul get an overflow site right after the op - the
 * cold stub sets the deopt flag and the call re-runs dynamically */
static void emit_iop_form(JitCompiler *c, ArithOp op, int dst, int src_reg, int src_vreg) {
    emit_iop_form_inner(c, op, dst, src_reg, src_vreg);
    if (op == AI_ADD || op == AI_SUB || op == AI_MUL) jit_ovf_site2(c, 0x80);
}

static void emit_iarith(JitCompiler *c, ArithOp op, IrInstr *in) {
    RegAlloc *ra = c->ra;
    /* v1.21.0-wip: preload only when the dst IS an operand (a == b
     * accumulators, or a == c for commutative ops) - the direct forms
     * read it. Any other form fully overwrites the dst first, so
     * preloading a freshly assigned slot loaded the STALE dst value
     * the op was about to discard (one dead load per loop iteration). */
    bool acc = (in->a == in->b) || (in->a == in->c && op != AI_SUB);
    if (ra) ra_ensure_i(c, in->a, acc);
    s32 sa = ra ? ra->loc_i[in->a] : 0, sb = ra ? ra->loc_i[in->b] : 0, sc = ra ? ra->loc_i[in->c] : 0;
    int da = sa ? gpr_pool[sa - 1] : -1, db = sb ? gpr_pool[sb - 1] : -1, dc = sc ? gpr_pool[sc - 1] : -1;
    bool comm = (op != AI_SUB);
    if (da >= 0) {
        if (da == db) emit_iop_form(c, op, da, dc, in->c);            /* dst already holds b */
        else if (comm && da == dc) emit_iop_form(c, op, da, db, in->b);
        else {
            if (db >= 0) mov_rr(&c->code, da, db);
            else ld_i64(&c->code, da, in->b);
            emit_iop_form(c, op, da, dc, in->c);
        }
        c->ra->gpr[sa - 1].dirty = true;
        return;
    }
    /* dst uncached: accumulate in RAX, store to the frame */
    ld_i64_l(c, RAX, in->b);
    if (sc) {
        emit_iop_form(c, op, RAX, dc, -1);
    } else {
        ld_i64_l(c, RCX, in->c);
        emit_iop_form(c, op, RAX, RCX, -1);   /* imul takes the reg form */
    }
    st_i64(&c->code, in->a, RAX);
}

/* ---- float helpers ----
 * SSE operand order gotcha (this bit v1.8.0, which stored the result of
 * ADDSD/SUBSD/MULSD from the wrong register): the DESTINATION of
 * "0F 5x /r" is the reg field, so "addsd xmm0, xmm1" is ModRM(3, 0, 1).
 * We always compute into xmm0 and store xmm0. */
static void emit_farith(JitCompiler *c, uint8_t op, IrInstr *in) {
    /* v1.15.0: cache-aware loads - a dirty cached operand lives only in
     * its XMM register, memory is stale until the next flush */
    ld_f64_l(c, 0, in->b); ld_f64_l(c, 1, in->c);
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
        ld_f64_l(c, 1, in->c);
        ld_f64_l(c, 0, in->b);
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
        modrm(&c->code, 3, 1, 0);   /* ucomisd xmm1, xmm0 */
    } else {
        /* UCOMISD xmm0(b), xmm1(c) - flags describe b vs c */
        ld_f64_l(c, 0, in->b);
        ld_f64_l(c, 1, in->c);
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
    ld_f64_l(c, 0, in->b);
    ld_f64_l(c, 1, in->c);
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
    ra_before_call(c);          /* v1.15.0: the callee reads the frame */
    IrFunc *callee = (in->b >= 0 && in->b < g_ir_registry_n)
                     ? g_ir_registry[in->b] : NULL;
    if (!callee) { emit_fallback(c, pc); return; }  /* step raises the error */
    mov_rr(&c->code, RDI, R12);
    mov_imm32(&c->code, RSI, (uint32_t)in->a);
    emit_ptr(c, RDX, PREF_FUNC, in->b, 0);
    mov_imm32(&c->code, RCX, (uint32_t)(int32_t)in->imm);
    mov_imm32(&c->code, R8, (uint32_t)in->c);
    ld_frame(&c->code, R9, 40);                   /* globals (frame field, v1.15.0) */
    /* 7th/8th args on the stack, read straight from the frame (v1.12.0).
     * The window is 16 bytes: st_stack(8) writes the second qword, and
     * with the 6-push prologue that address is the saved-R15 slot when
     * only 8 bytes are reserved - the v1.13.0 ASan sweep caught the
     * caller's r15 (and with it sxl_vm_call's locals) being clobbered. */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 24);  /* sub rsp, 24: 16-byte arg window + 8 alignment (rsp%16 must be 0 at the call) */
    ld_frame(&c->code, RAX, 24);                         /* rax = &loc   */
    st_stack(&c->code, 0, RAX);                          /* arg7 = &loc  */
    ld_frame(&c->code, RAX, 32);                         /* rax = ok     */
    st_stack(&c->code, 8, RAX);                          /* arg8 = ok    */
    emit_ptr(c, RAX, PREF_HELPER, SXH_CALL_USER, 0);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xFF);
    modrm(&c->code, 3, 2, RAX);                          /* call rax */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 0, RSP); eb_byte(&c->code, 24);   /* add rsp, 24 */
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX); /* test eax, eax */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);      /* js rel32 */
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    pl_add_abs(&c->patches, patch, 0);
}

/* ---- v1.11.0: native lowering of the container/string/call ops ----
 *
 * The v1.9.0 JIT executed these 27 ops through sxl_jit_step -> vm_step -
 * a C call plus the full interpreter switch per instruction, which made
 * container-heavy loops slower than the VM itself. One shared C helper
 * now executes each op directly (bodies mirror vm_step exactly and the
 * backend-agreement harness diffs every backend byte-for-byte).
 *
 * ABI: sxl_jit_op(frame, instr, fn, globals, &loc, ok) -> 0 ok / -1.
 * Six arguments fit in registers (rdi, rsi, rdx, rcx, r8, r9) - no stack
 * arguments, so the emitted call needs no rsp adjustment. The IrInstr
 * pointer stays valid for the process lifetime: compilation happens
 * after the optimiser has finished and fn->code is never reallocated
 * afterwards. */

static bool jit_unbox_i(SxlValue v, s64 *out) {
    if (v.kind == VAL_INT)  { *out = v.u.i; return true; }
    if (v.kind == VAL_BOOL) { *out = (s64)v.u.b; return true; }
    return false;
}
static bool jit_unbox_f(SxlValue v, f64 *out) {
    if (v.kind == VAL_FLOAT) { *out = v.u.f; return true; }
    if (v.kind == VAL_INT)   { *out = (f64)v.u.i; return true; }
    if (v.kind == VAL_BOOL)  { *out = (f64)v.u.b; return true; }
    return false;
}

/* mirrors vm.c's frame_set_obj: release the old value, take ownership */
static void jit_set_obj(SxlVmFrame *f, int i, SxlValue v) {
    sxl_rt_release(f->ro[i]);
    f->ro[i] = v;
}

extern SxlEnv *sxl_vm_builtin_env(SxlScope *globals);
extern IrFunc *sxl_vm_registry_lookup(const char *name);

int sxl_jit_op(SxlVmFrame *f, IrInstr *in, IrFunc *fn, SxlScope *globals,
               SxlLoc *loc, bool *ok) {
    switch (in->op) {

    /* v1.26.0 FIX: the native GET_LIST_IC / LIST_HDR fast paths (v1.23.0)
     * escape their error shapes to this helper, which had no case for
     * either op - the default returned -1 WITHOUT setting *ok, so a
     * top-level or OSR-entered out-of-bounds read silently vanished
     * (exit 0, no diagnostic; the v1.25.0 parity harness caught it).
     * These cases mirror vm.c's implementations byte for byte. */
    case OP_LIST_HDR: {
        SxlValue *cv = &f->ro[in->b];
        if (cv->kind != VAL_LIST && cv->kind != VAL_TUPLE) {
            sxl_rt_error(*loc, "not a list, line %d", in->line); *ok = false; return -1;
        }
        SxlObject *o = cv->u.obj;
        f->ri[in->a] = (s64)o->list_count;
        f->ri[in->c] = (s64)(intptr_t)o->flat;
        return 0; }
    case OP_GET_LIST_IC: {
        s64 *flat = (s64 *)(intptr_t)f->ri[(s32)(in->imm >> 32)];
        s64 cnt = f->ri[(s32)(in->imm & 0xffffffffLL)];
        s64 idx = f->ri[in->c];
        if (!flat) {
            /* null-flat fallback through the container - identical
             * semantics to OP_GET_LIST_I's boxed path */
            SxlObject *o = f->ro[in->b].u.obj;
            if (idx < 0) idx += (s64)o->list_count;
            if (idx < 0 || (size_t)idx >= o->list_count) {
                sxl_rt_error(*loc, "List index out of range: %lld, line %d", (long long)idx, in->line);
                *ok = false; return -1;
            }
            s64 v; SxlValue el = o->list[idx];
            if (!jit_unbox_i(el, &v)) { sxl_rt_error(*loc, "list element is not an integer, line %d", in->line); *ok = false; return -1; }
            f->ri[in->a] = v;
            return 0;
        }
        if (idx < 0) idx += cnt;
        if (idx < 0 || idx >= cnt) {
            sxl_rt_error(*loc, "List index out of range: %lld, line %d", (long long)idx, in->line);
            *ok = false; return -1;
        }
        f->ri[in->a] = flat[idx];
        return 0; }

    case OP_GET_LIST_I: case OP_GET_LIST_F: case OP_GET_LIST_O: {
        if (f->ro[in->b].kind != VAL_LIST && f->ro[in->b].kind != VAL_TUPLE) {
            sxl_rt_error(*loc, "not a list, line %d", in->line); *ok = false; return -1;
        }
        SxlObject *o = f->ro[in->b].u.obj;
        s64 idx = f->ri[in->c];
        if (idx < 0) idx += (s64)o->list_count;
        if (idx < 0 || (size_t)idx >= o->list_count) {
            sxl_rt_error(*loc, "List index out of range: %lld, line %d", (long long)idx, in->line);
            *ok = false; return -1;
        }
        SxlValue el = o->list[idx];
        if (in->op == OP_GET_LIST_I) { s64 v; if (!jit_unbox_i(el, &v)) {
            sxl_rt_error(*loc, "list element is not an integer, line %d", in->line); *ok = false; return -1; }
            f->ri[in->a] = v; }
        else if (in->op == OP_GET_LIST_F) { f64 v; if (!jit_unbox_f(el, &v)) {
            sxl_rt_error(*loc, "list element is not a number, line %d", in->line); *ok = false; return -1; }
            f->rf[in->a] = v; }
        else jit_set_obj(f, in->a, sxl_rt_retain(el));
        return 0; }

    case OP_SET_LIST_I: case OP_SET_LIST_F: case OP_SET_LIST_O: {
        if (f->ro[in->a].kind != VAL_LIST && f->ro[in->a].kind != VAL_TUPLE) {
            sxl_rt_error(*loc, "not a list, line %d", in->line); *ok = false; return -1;
        }
        SxlObject *o = f->ro[in->a].u.obj;
        s64 idx = f->ri[in->b];
        if (idx < 0) idx += (s64)o->list_count;
        if (idx < 0 || (size_t)idx >= o->list_count) {
            sxl_rt_error(*loc, "List index out of range: %lld, line %d", (long long)idx, in->line);
            *ok = false; return -1;
        }
        SxlValue nv;
        if (in->op == OP_SET_LIST_I) nv = sxl_jit_box_i(f->ri[in->c]);
        else if (in->op == OP_SET_LIST_F) nv = sxl_jit_box_f(f->rf[in->c]);
        else nv = sxl_rt_retain(f->ro[in->c]);
        sxl_rt_list_set(f->ro[in->a], idx, nv);
        if (in->op == OP_SET_LIST_O) sxl_rt_release(nv);
        return 0; }

    case OP_APPEND:
        sxl_rt_list_push(f->ro[in->a], f->ro[in->b]);
        return 0;

    case OP_INDEX_DYN: {
        bool aok = true;
        SxlValue out = sxl_rt_index(f->ro[in->b], f->ro[in->c], *loc, &aok);
        if (!aok) { *ok = false; return -1; }
        jit_set_obj(f, in->a, out);
        return 0; }

    case OP_LEN: {
        SxlValue v = f->ro[in->b];
        s64 n = 0;
        if (v.kind == VAL_STRING) n = (s64)v.u.obj->str_len;
        else if (v.kind == VAL_LIST || v.kind == VAL_TUPLE || v.kind == VAL_SET) n = (s64)v.u.obj->list_count;
        else if (v.kind == VAL_DICT) n = (s64)v.u.obj->key_count;
        else { sxl_rt_error(*loc, "len() of unsupported value, line %d", in->line); *ok = false; return -1; }
        f->ri[in->a] = n;
        return 0; }

    case OP_BUILD_LIST: {
        SxlValue lst = sxl_rt_make_list();
        for (s32 i = 0; i < in->c; i++) sxl_rt_list_push(lst, f->ro[in->b + i]);
        jit_set_obj(f, in->a, lst);
        return 0; }

    case OP_TRUTHY: {
        bool t = sxl_rt_truthy(f->ro[in->b]);
        f->ri[in->a] = t ? 1 : 0;
        return 0; }

    case OP_UNBOX:
        if (in->k == RK_F64) { if (!jit_unbox_f(f->ro[in->b], &f->rf[in->a])) {
            sxl_rt_error(*loc, "type error: expected number, line %d", in->line);
            *ok = false; return -1; } }
        else { if (!jit_unbox_i(f->ro[in->b], &f->ri[in->a])) {
            sxl_rt_error(*loc, "type error: expected integer, line %d", in->line);
            *ok = false; return -1; } }
        return 0;

    case OP_GET_STRCHAR: {
        SxlObject *o = f->ro[in->b].u.obj;
        s64 idx = f->ri[in->c];
        if (idx < 0) idx += (s64)o->str_len;
        if (idx < 0 || (size_t)idx >= o->str_len) {
            sxl_rt_error(*loc, "String index out of range, line %d", in->line);
            *ok = false; return -1;
        }
        char buf[2] = {o->str[idx], 0};
        jit_set_obj(f, in->a, sxl_rt_make_string(buf, 1));
        return 0; }

    case OP_CALL_BUILTIN: {
        bool cok = true;
        int cnt = in->c;
        SxlValue avbuf[16];
        SxlValue *av = avbuf;
        if (cnt > 16) av = (SxlValue *)malloc((size_t)cnt * sizeof(SxlValue));
        memcpy(av, &f->ro[in->imm], (size_t)cnt * sizeof(SxlValue));
        SxlValue r = fn->builtins[in->b].fn(sxl_vm_builtin_env(globals), av, cnt, NULL, 0, &cok);
        if (cnt > 16) free(av);
        if (!cok) { *ok = false; return -1; }
        jit_set_obj(f, in->a, r);
        return 0; }

    case OP_CALL_GNAME: {
        const char *nm = fn->names[in->b];
        IrFunc *callee = sxl_vm_registry_lookup(nm);
        bool cok = true;
        SxlValue r;
        if (callee) {
            r = sxl_vm_call(callee, &f->ro[in->imm], in->c, globals, *loc, &cok);
        } else {
            SxlValue callee_v;
            if (!sxl_rt_global_get(globals, nm, &callee_v)) {
                sxl_rt_error(*loc, "Undefined variable: %s, line %d", nm, in->line);
                *ok = false; return -1;
            }
            callee_v = sxl_rt_retain(callee_v);   /* borrowed from the scope; pair
                                                     with the release below (the
                                                     v1.11 draft released the
                                                     scope's ref and freed the
                                                     builtin - v1.12.0 fix) */
            int cnt = in->c;
            SxlValue avbuf[16];
            SxlValue *av = avbuf;
            if (cnt > 16) av = (SxlValue *)malloc((size_t)cnt * sizeof(SxlValue));
            memcpy(av, &f->ro[in->imm], (size_t)cnt * sizeof(SxlValue));
            r = sxl_rt_call_value(globals, callee_v, av, cnt, *loc, &cok);
            if (cnt > 16) free(av);
            sxl_rt_release(callee_v);
        }
        if (!cok) { *ok = false; return -1; }
        jit_set_obj(f, in->a, r);
        return 0; }

    default:
        /* v1.26.0: an op reaching the helper without a case used to
         * return -1 with *ok untouched - the raise silently vanished.
         * v1.38.0: eager JIT is now the default, so ANY op can be punted
         * here at runtime - delegate to sxl_jit_step (the interpreter's
         * one-instruction executor, full opcode coverage) instead of
         * failing the run. */
        return sxl_jit_step(f, fn, globals, ok, loc, (int)(in - fn->code));
    }
}

static void emit_op_helper(JitCompiler *c, IrInstr *in);

/* ---- v1.11.0: fully-native GET_LIST_I / GET_LIST_F ----
 *
 * The typed list READ path is the inner loop of matmul-class workloads.
 * It now runs with zero C calls: container kind check, negative-index
 * fixup, bounds check, element kind check and unbox are all emitted as
 * machine code (offsets come from offsetof, never hand-computed - the
 * object layout grew with the arena and SSO fields). Every error shape
 * escapes to the shared sxl_jit_op helper, which raises exactly the same
 * diagnostics the VM raises (byte-identical backend agreement guards
 * this). Registers used on the fast path: rax, rcx, rdx, r10, r11 - all
 * caller-saved; the prologue's r12/r13/r14/rbx are never touched. */
/* v1.20.0-wip: ro is reachable THROUGH R13 - the frame buffer is
 * ri|rf|ro contiguous (sxl_vm_call is its only constructor) and the
 * prologue's R13 holds the buffer base (f->ri). Every ro access drops
 * the per-op `mov r10, [r12+ro]` load and reads [r13 + ro_disp(...)]
 * directly - kind checks, object loads, call windows, box stores. */
static uint32_t ro_disp(JitCompiler *c, size_t off) {
    return (uint32_t)((size_t)(c->fn->n_i64 ? c->fn->n_i64 : 1) * sizeof(s64)
                    + (size_t)(c->fn->n_f64 ? c->fn->n_f64 : 1) * sizeof(f64)
                    + off);
}
static void emit_get_list(JitCompiler *c, IrInstr *in, uint32_t elkind, bool is_f64) {
    { static const int scr[] = { RAX, RCX, RDX, R10, R11 }; ra_kill_scratch(c, scr, 5); }
    size_t sk[6]; int n_sk = 0;
    /* kind check: mov ecx, dword [r13 + ro_disp(b*16)] */
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue)));
    /* cmp ecx, VAL_LIST ; je ok (skip the tuple check) */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_LIST);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
    size_t jok = eb_pos(&c->code); eb_dword(&c->code, 0);
    /* cmp ecx, VAL_TUPLE ; jne bad (neither list nor tuple -> cold) */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_TUPLE);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    { size_t ok_pos = eb_pos(&c->code); pl_add_abs(&c->patches, jok, ok_pos); }
    /* ok: r11 = o = [r13 + ro_disp(b*16 + 8)] */
    rex(&c->code, true, true, false, true);   /* R=1: reg field is R11, not RBX */
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    /* rcx = ri[c] */
    ld_i64_l(c, RCX, in->c);   /* cache-aware (v1.15.0) */
    /* if (rcx < 0) rcx += [r11 + list_count]; jns skips ONLY the add */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
    modrm(&c->code, 3, RCX, RCX);                       /* test rcx, rcx */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x89);   /* jns skip */
    size_t neg_skip = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, true);            /* add rcx, [r11 + list_count] */
    eb_byte(&c->code, 0x03);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list_count));
    pl_add_abs(&c->patches, neg_skip, eb_pos(&c->code));
    /* bounds: cmp rcx, [r11 + list_count] ; jae bad */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x3B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list_count));
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);   /* jae rel32 */
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    /* v1.19.0-wip Phase D: flat mirror fast path (I64 reads only) -
     * o->flat non-NULL means every element is an int/bool and flat[i]
     * is the raw payload: one load, no kind check, no 16B stride. The
     * boxed path below stays for killed or never-mirrored lists. */
    size_t jflat = 0, jover_flat = 0, boxed_pos = 0;
    if (!is_f64) {
        rex(&c->code, true, false, false, true);            /* rdx = o->flat */
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, RDX, 4);
        sib(&c->code, 0, 4, R11);
        eb_dword(&c->code, (uint32_t)offsetof(SxlObject, flat));
        rex(&c->code, true, false, false, false);           /* test rdx, rdx */
        eb_byte(&c->code, 0x85);
        modrm(&c->code, 3, RDX, RDX);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);   /* je boxed path */
        jflat = eb_pos(&c->code); eb_dword(&c->code, 0);
        rex(&c->code, true, true, false, false);            /* r11 = flat[idx] */
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, R11, 4);
        sib(&c->code, 3, RCX, RDX);
        eb_dword(&c->code, 0);
        st_i64(&c->code, in->a, R11);
        eb_byte(&c->code, 0xE9);                            /* jmp end */
        jover_flat = eb_pos(&c->code); eb_dword(&c->code, 0);
        boxed_pos = eb_pos(&c->code);
    }
    /* rax = o->list */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list));
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0xD1); modrm(&c->code, 3, 4, RCX); /* shl rcx, 1 (*16) */
    /* el.kind: mov edx, [rax + rcx*8] */
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, 0);
    /* cmp edx, elkind ; jne bad */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, elkind);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    /* el.u: mov r11, [rax + rcx*8 + 8] */
    rex(&c->code, true, true, false, false);  /* R=1: reg field is R11 */
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u));
    if (!is_f64) {
        st_i64(&c->code, in->a, R11);
    } else {
        eb_byte(&c->code, 0x66); rex(&c->code, true, false, false, true);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x6E);
        modrm(&c->code, 3, 0, R11);                     /* movq xmm0, r11 */
        st_f64(&c->code, in->a, 0);
    }
    /* skip the cold path: jmp rel32 (patched to end_pos below) */
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    /* cold path: the shared helper raises the exact error diagnostics */
    size_t fb_pos = eb_pos(&c->code);
    emit_op_helper(c, in);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jover, end_pos);
    if (!is_f64) {
        pl_add_abs(&c->patches, jover_flat, end_pos);
        pl_add_abs(&c->patches, jflat, boxed_pos);
    }
}

/* ---- v1.23.0-wip Phase D: hoisted typed-list read chain ----
 *
 * LIST_HDR runs ONCE per loop (pass_list_hoist placed it at the
 * pre-header): kind check, then object -> count and object -> flat.
 * GET_LIST_IC reads through the hoisted header: idx load, negative fix
 * against the hoisted count, bounds against the hoisted count, element
 * load - no kind branch, no object load, no per-access object
 * dereferences. The cold path is the shared op helper (exact VM
 * semantics: null-flat fallback, out-of-range and kind errors). */
static void emit_list_hdr(JitCompiler *c, IrInstr *in) {
    /* the hdr sits at the pre-header, where LICM-hoisted LDCs may still
     * be dirty in the caller-saved slots this emitter kills - store them
     * first or their frame slots never receive the value (the v1.23.0-wip
     * infinite-loop bug: the hoisted loop counter's `one` was lost) */
    ra_flush_dirty(c);
    { static const int scr[] = { RAX, RCX, RDX, R10, R11 }; ra_kill_scratch(c, scr, 5); }
    size_t sk[2]; int n_sk = 0;
    /* kind check: mov ecx, dword [r13 + ro_disp(b*16)] */
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_LIST);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
    size_t jok = eb_pos(&c->code); eb_dword(&c->code, 0);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_TUPLE);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    { size_t ok_pos = eb_pos(&c->code); pl_add_abs(&c->patches, jok, ok_pos); }
    /* ok: r11 = o = [r13 + ro_disp(b*16 + 8)] */
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    /* count -> ri[a]: mov rax, [r11 + list_count] */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list_count));
    st_i64_l(c, in->a, RAX);
    /* flat -> ri[c]: mov rdx, [r11 + flat] */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, flat));
    st_i64_l(c, in->c, RDX);
    /* skip the cold path */
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_op_helper(c, in);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jover, end_pos);
}

static void emit_get_list_ic(JitCompiler *c, IrInstr *in) {
    ra_flush_dirty(c);   /* same pre-kill flush discipline as emit_list_hdr */
    { static const int scr[] = { RAX, RCX, RDX, R10, R11 }; ra_kill_scratch(c, scr, 5); }
    s32 flat_v = (s32)(in->imm >> 32), cnt_v = (s32)(in->imm & 0xffffffffLL);
    /* rdx = ri[flat_v] (cache-aware) */
    ld_i64_l(c, RDX, flat_v);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RDX, RDX);   /* test rdx, rdx */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);        /* je cold (null flat) */
    size_t jflat = eb_pos(&c->code); eb_dword(&c->code, 0);
    /* rcx = idx */
    ld_i64_l(c, RCX, in->c);
    /* if (rcx < 0) rcx += ri[cnt_v]; jns skips ONLY the add */
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RCX, RCX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x89);
    size_t neg_skip = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x03);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, (uint32_t)(cnt_v * 8));
    pl_add_abs(&c->patches, neg_skip, eb_pos(&c->code));
    /* bounds: cmp rcx, ri[cnt_v] ; jae cold */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x3B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, (uint32_t)(cnt_v * 8));
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
    size_t jbad = eb_pos(&c->code); eb_dword(&c->code, 0);
    /* element: r11 = [rdx + rcx*8]; ri[a] = r11 */
    rex(&c->code, true, true, false, false);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 3, RCX, RDX);
    eb_dword(&c->code, 0);
    st_i64(&c->code, in->a, R11);
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_op_helper(c, in);
    size_t end_pos = eb_pos(&c->code);
    pl_add_abs(&c->patches, jflat, fb_pos);
    pl_add_abs(&c->patches, jbad, fb_pos);
    pl_add_abs(&c->patches, jover, end_pos);
}

/* ---- v1.11.0: fully-native GET_LIST_O ----
 *
 * Reads an OBJ element (e.g. `row = matrix[i]`) with zero C calls on the
 * fast path: container checks, bounds, then the refcount dance inline -
 * retain the element FIRST, then release the frame register's old value
 * (decrement + jnz; the free-at-zero tail calls
 * sxl_rt_release_assume_zero), then store. Retain-before-release is what
 * makes self-aliasing reads (`x = x[0]`) safe, exactly like the VM. */
static void emit_get_list_obj(JitCompiler *c, IrInstr *in) {
    /* v1.16.0: clobbers the whole caller pool (RDI via retain/release arg
     * staging, R8-R11 for el.u/obj) - drop every caller-saved cache */
    { static const int scr[] = { RAX, RCX, RDX, RDI, R8, R9, R10, R11 }; ra_kill_scratch(c, scr, 8); }
    /* Native OBJ element read (`row = matrix[i]`). Order matters:
     *   1. checks (container kind, bounds)  -> escape to sxl_jit_op on any
     *      error shape (it raises the VM's exact diagnostics)
     *   2. load el.kind -> r15d, el.obj -> r11, el.u -> rbp (r15/rbp are
     *      callee-saved and survive the possible free call)
     *   3. RETAIN the element (obj kinds)
     *   4. RELEASE the dst's old value - the old kind is read BEFORE any
     *      store overwrites it (an earlier draft stored el.kind first and
     *      then released based on it: matmul corrupted the heap)
     *   5. store el.kind + el.u
     */
    size_t sk[8]; int n_sk = 0;
    /* container kind: mov ecx, [r13 + ro_disp(b*16)] */
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_LIST);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);    /* je OK: it IS a list */
    size_t jok = eb_pos(&c->code); eb_dword(&c->code, 0);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_TUPLE);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);    /* jne cold: not a tuple either */
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    { size_t ok_pos = eb_pos(&c->code); pl_add_abs(&c->patches, jok, ok_pos); }
    /* o = [r10 + b*16 + 8] (R=1: reg field is R11, not RBX) */
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    /* idx = ri[c] */
    ld_i64_l(c, RCX, in->c);   /* cache-aware (v1.15.0) */
    /* negative fixup: jns skips only the add */
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
    modrm(&c->code, 3, RCX, RCX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x89);
    size_t neg_skip = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x03);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list_count));
    pl_add_abs(&c->patches, neg_skip, eb_pos(&c->code));
    /* bounds */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x3B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list_count));
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    /* rax = o->list ; rcx *= 2 (element stride is 16 bytes) */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list));
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0xD1); modrm(&c->code, 3, 4, RCX);
    /* v1.15.0 Phase C1: el.kind -> r8d, el.u -> r9, both PUSHED across
     * the possible free call (RBP/R15 are now allocator pool registers).
     * Alignment: rsp%16==8 in the body; two pushes keep it at 8, so
     * emit_call_ptr's sub rsp,8 still reaches the ABI's required 0. */
    rex(&c->code, false, true, false, false);          /* REX.R: reg=r8 */
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R8 & 7, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, 0);                              /* mov r8d, el.kind */
    rex(&c->code, true, true, false, false);           /* REX.W+R: reg=r9 */
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R9 & 7, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u)); /* mov r9, el.u */
    /* retain el (obj kinds): cmp r8d, VAL_STRING; jl +9; cmp dword [r9],
     * -1 (SXL_REF_IMMORTAL guard); je +3; inc dword [r9].
     * v1.47.0-wip: this was a REGISTER-form `inc r11` (FF /0 with mod=3)
     * that never touched any refcount and corrupted the container
     * pointer register instead - the memory-form inc of the ELEMENT
     * pointer is exactly what the VM's frame_load_obj does. */
    rex(&c->code, false, false, false, true);          /* REX.B: rm=r8 */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R8 & 7); eb_dword(&c->code, (uint32_t)VAL_STRING);
    eb_byte(&c->code, 0x7C); eb_byte(&c->code, 0x09);  /* jl +9: over the guarded inc */
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0x39); eb_byte(&c->code, 0xFF); /* cmp dword [r9], -1 */
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x03);  /* je +3: immortal */
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0xFF); eb_byte(&c->code, 0x01); /* inc dword [r9] */
    /* push el across the release call: push r9; push r8 */
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x51);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x50);
    /* release old dst (obj kinds): mov edx, [r10 + a*16]; cmp edx,
     * VAL_STRING; jl rel32 skip; mov rcx, [r10 + a*16 + 8]; dec dword
     * [rcx]; jne rel32 skip; mov rdi, rcx; call sxl_rt_release_assume_zero
     * - the old kind is read BEFORE el.kind is stored (step 5) */
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_STRING);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8C);    /* jl rel32 */
    size_t jrel = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0xFF); modrm(&c->code, 0, 1, RCX); /* dec dword [rcx] */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);    /* jne rel32 */
    size_t jne_p = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, RDI, RCX);
    emit_call_ptr(c, PREF_HELPER, SXH_REL_ZERO, 0);
    /* pop el back: pop r8; pop r9 - BOTH skip paths land here so the
     * stack stays balanced no matter which way the release went */
    size_t pop_pos = eb_pos(&c->code);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x58);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x59);
    { pl_add_abs(&c->patches, jrel, pop_pos); pl_add_abs(&c->patches, jne_p, pop_pos); }
    /* store el.kind from r8d and el.u from r9 (ro via R13) */
    rex(&c->code, false, true, false, true);           /* REX.R|B: reg=r8, base=r10 */
    eb_byte(&c->code, 0x89);
    modrm(&c->code, 2, R8 & 7, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
    rex(&c->code, true, true, false, true);            /* REX.W|R|B */
    eb_byte(&c->code, 0x89);
    modrm(&c->code, 2, R9 & 7, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    /* skip cold */
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_op_helper(c, in);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jover, end_pos);
}

/* ---- v1.11.0: fully-native INDEX_DYN fast path ----
 *
 * `b[k]` on OBJ-typed slots (matmul's inner loop reads) compiles to
 * OP_INDEX_DYN, which v1.9.0 executed through the per-op vm_step
 * fallback - 3 C dispatches per inner iteration. The fast path mirrors
 * sxl_rt_index's (LIST|TUPLE) x VAL_INT branch exactly, inline: kind
 * checks, negative fixup, bounds, retain-before-release refcount dance
 * (el.u pinned in rbp across the possible free call). EVERY other shape
 * - dicts, strings, float idx, out-of-range, wrong types - escapes to
 * the vm_step fallback, which raises sxl_rt_index's exact diagnostics. */

/* v1.47.0-wip: shared "release the old dst register (obj kinds)" tail.
 * Emits: edx = ro[a].kind; cmp VAL_STRING; jl join; rcx = ro[a].u;
 * dec dword [rcx] (MEMORY form - v1.47.0-wip fixed the register-form
 * `dec rcx` bug that never moved refcounts); jne join; rdi = rcx;
 * call sxl_rt_release_assume_zero. rcx/rdx are dead afterwards.
 * All patches are explicit rel32s (no hand-computed rel8). */
static void emit_release_dst(JitCompiler *c, int a) {
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)a * sizeof(SxlValue)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_STRING);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8C);    /* jl rel32 */
    size_t jrel = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0xFF); modrm(&c->code, 0, 1, RCX); /* dec dword [rcx] */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);    /* jne rel32 */
    size_t jne_p = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, RDI, RCX);
    emit_call_ptr(c, PREF_HELPER, SXH_REL_ZERO, 0);
    size_t join = eb_pos(&c->code);
    pl_add_abs(&c->patches, jrel, join);
    pl_add_abs(&c->patches, jne_p, join);
}

/* ---- v1.47.0-wip: native BIN_DYN fast path (int AND float) ----
 *
 * v1.11.0 shipped int x int ADD/SUB/MUL with NO overflow check (silent
 * wrap broke the v1.39.0 bigint contract: addthem(INT64_MAX, 1) returned
 * INT64_MIN under --jit) and sent EVERY float combination through the
 * vm_step fallback - dot-product loops paid a C round trip per operation.
 *
 * The rewritten emitter covers:
 *   - int x int ADD/SUB/MUL: one instruction + a JO overflow site (the
 *     v1.39.0 deopt contract: the cold stub flags the call and the
 *     evaluator re-runs it with exact bigint semantics)
 *   - any INT/FLOAT mix x ADD/SUB/MUL/DIV: SSE2 - cvtsi2sd for int
 *     operands, addsd/subsd/mulsd/divsd, DIV escaping to the helper when
 *     the divisor compares equal to zero (SXL raises ZeroDivisionError
 *     for BOTH int 0 and float 0.0 - arith() in eval.c is the authority;
 *     the escape also catches NaN operands, which the helper evaluates to
 *     the same NaN). int/int division lands here too: SXL's / is true
 *     division (make_float) even for two ints.
 * Every other op / type shape falls back to vm_step's sxl_rt_arith, the
 * exact-semantics authority. */
static void emit_bin_dyn(JitCompiler *c, IrInstr *in) {
    /* v1.16.0: clobbers RDI as operand staging + R8-R11 - kill the pool */
    { static const int scr[] = { RAX, RCX, RDX, RDI, R8, R9, R10, R11 }; ra_kill_scratch(c, scr, 8); }
    size_t sk[8]; int n_sk = 0;
    /* only ADD/SUB/MUL/DIV get native paths (imm is BinOpKind; > BIN_DIV
     * means FLOORDIV/MOD/POW/bitwise - helper-only semantics) */
    if (in->imm > BIN_DIV) { emit_fallback(c, in - c->fn->code); return; }
    bool is_div = (in->imm == BIN_DIV);

    /* lhs kind: mov ecx, [r13 + ro_disp(b*16)] */
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue)));
    /* rhs kind: mov edx, [r13 + ro_disp(c*16)] */
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue)));

    size_t jfchk[2]; int n_jfchk = 0;   /* int-path kind fails -> float check */
    if (!is_div) {
        /* both INT? cmp ecx, VAL_INT; jne fchk; cmp edx, VAL_INT; jne fchk */
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_INT);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
        { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); jfchk[n_jfchk++] = p; }
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_INT);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
        { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); jfchk[n_jfchk++] = p; }
        /* x = lhs.u -> rax ; y = rhs.u -> rcx */
        rex(&c->code, true, false, false, true);
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, RAX, 4);
        sib(&c->code, 0, 4, R13);
        eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
        rex(&c->code, true, false, false, true);
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, RCX, 4);
        sib(&c->code, 0, 4, R13);
        eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue) + offsetof(SxlValue, u)));
        /* 01 /r and 29 /r put the result in the r/m field (dst = RAX);
         * IMUL is reg-form (dst = reg field). Overflow -> JO deopt site
         * placed BEFORE any push/store: the stub's None-return leaves the
         * frame teardown to release everything (nothing mutated yet). */
        if (in->imm == BIN_ADD) {
            rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x01); modrm(&c->code, 3, RCX & 7, RAX & 7);   /* add rax, rcx */
        } else if (in->imm == BIN_SUB) {
            rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x29); modrm(&c->code, 3, RCX & 7, RAX & 7);   /* sub rax, rcx */
        } else {
            rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xAF); modrm(&c->code, 3, RAX & 7, RCX & 7); /* imul rax, rcx */
        }
        jit_ovf_site2(c, 0x80);   /* v1.39.0: JO -> deopt stub */
        /* result in RAX -> push it across the possible free call (two
         * pushes keep rsp%16==8; RBP is an allocator pool register) */
        eb_byte(&c->code, 0x50); eb_byte(&c->code, 0x50);  /* push rax; push rax */
        emit_release_dst(c, in->a);
        /* pop the result back: pop rax; pop rax */
        eb_byte(&c->code, 0x58); eb_byte(&c->code, 0x58);
        /* store the int box: [ro + a*16] = VAL_INT ; [+8] = result (rax) */
        mov_imm32(&c->code, RDX, (uint32_t)VAL_INT);
        rex(&c->code, false, false, false, true);
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, RDX, 4);
        sib(&c->code, 0, 4, R13);
        eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
        rex(&c->code, true, false, false, true);
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, RAX, 4);
        sib(&c->code, 0, 4, R13);
        eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
        /* skip the float check + cold path */
        eb_byte(&c->code, 0xE9);
        size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p;
    }

    /* ---- float check block: lhs/rhs each INT or FLOAT ---- */
    size_t fchk = eb_pos(&c->code);
    for (int i = 0; i < n_jfchk; i++) pl_add_abs(&c->patches, jfchk[i], fchk);
    /* lhs: INT or FLOAT (cmp ecx,VAL_INT; je ok; cmp ecx,VAL_FLOAT; jne cold) */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_INT);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x06);        /* je +6 (next cmp) */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_FLOAT);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    /* rhs: INT or FLOAT */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_INT);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x06);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_FLOAT);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    /* xmm0 = lhs as f64: FLOAT -> movsd ; INT -> cvtsi2sd */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_FLOAT);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x0C);  /* je +12: INTO the movsd block */        /* je +10 (movsd block) */
    eb_byte(&c->code, 0xF2);
    rex(&c->code, true, false, false, true);                 /* REX.W|B */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A);        /* cvtsi2sd xmm0, m64 */
    modrm(&c->code, 2, 0, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x0A);        /* jmp +8 (past movsd) */
    eb_byte(&c->code, 0xF2);                                 /* movsd xmm0, [r13+disp] */
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x10);
    modrm(&c->code, 2, 0, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    /* xmm1 = rhs as f64 */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_FLOAT);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x0C);  /* je +12: INTO the movsd block */
    eb_byte(&c->code, 0xF2);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A);
    modrm(&c->code, 2, 1, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue) + offsetof(SxlValue, u)));
    eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x0A);
    eb_byte(&c->code, 0xF2);
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x10);
    modrm(&c->code, 2, 1, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue) + offsetof(SxlValue, u)));
    /* DIV: divisor == 0 (or unordered) -> the helper raises the exact
     * ZeroDivisionError (arith(): y == 0 is an error for ints AND floats) */
    if (is_div) {
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xEF);
        modrm(&c->code, 3, 2, 2);                            /* pxor xmm2, xmm2 */
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
        modrm(&c->code, 3, 2, 1);                            /* ucomisd xmm2, xmm1 */
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
        { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    }
    /* scalar op: F2 0F 58/5C/59/5E xmm0, xmm1 */
    {
        static const uint8_t flop[4] = { 0x58, 0x5C, 0x59, 0x5E };  /* ADD SUB MUL DIV */
        eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F);
        eb_byte(&c->code, flop[(int)in->imm]);
        modrm(&c->code, 3, 0, 1);
    }
    /* xmm0 is caller-saved: park it across the release call
     * (sub rsp,16 keeps rsp%16==8) */
    eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xEC); eb_byte(&c->code, 0x10); /* sub rsp,16 */
    eb_byte(&c->code, 0xF2);
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x11);
    modrm(&c->code, 0, 0, 4);
    sib(&c->code, 0, 4, RSP);                                /* mod=0 + base=rsp: NO disp8 */
    /* movsd [rsp], xmm0 */
    emit_release_dst(c, in->a);
    eb_byte(&c->code, 0xF2);
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x10);
    modrm(&c->code, 0, 0, 4);
    sib(&c->code, 0, 4, RSP);                                /* mod=0 + base=rsp: NO disp8 */
    /* movsd xmm0, [rsp] */
    eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xC4); eb_byte(&c->code, 0x10); /* add rsp,16 */
    /* store the float box: [ro + a*16] = VAL_FLOAT ; [+8] = xmm0 */
    mov_imm32(&c->code, RDX, (uint32_t)VAL_FLOAT);
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x89);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
    eb_byte(&c->code, 0x66);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x7E);
    modrm(&c->code, 3, 0, RDX & 7);                          /* movq rdx, xmm0 */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x89);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    /* skip cold */
    eb_byte(&c->code, 0xE9);
    size_t jf_end = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_fallback(c, in - c->fn->code);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jf_end, end_pos);
}

/* ---- v1.47.0-wip: fully-native SET_LIST_I/F/O ----
 *
 * v1.45.0 routed every typed-list store through the shared op helper
 * (sxl_jit_op -> sxl_rt_list_set): a full C round trip per store. The
 * native path mirrors the NEW list_set contract exactly:
 *
 *   retain new (obj kinds, kind + SXL_REF_IMMORTAL guarded)
 *   release old element (kind-guarded, memory-form dec, free-at-zero)
 *   store the box
 *   keep the flat mirror truthful:
 *     - new value INT/BOOL and idx < flat_cap -> inline flat[idx] = u
 *     - otherwise (float/obj store, or beyond the mirror) -> the
 *       SXH_FLAT_KILL helper drops the mirror
 *
 * The hoisted read chain is unaffected: pass_list_hoist refuses to hoist
 * any loop region containing a mutator, so no hoisted flat pointer can
 * dangle across a native store. Retain-before-release makes self-alias
 * stores (xs[i] = xs[j], xs[i] = xs) safe exactly like the VM. */
static void emit_set_list(JitCompiler *c, IrInstr *in) {
    { static const int scr[] = { RAX, RCX, RDX, RDI, R8, R9, R10, R11 }; ra_kill_scratch(c, scr, 8); }
    bool is_obj = (in->op == OP_SET_LIST_O);
    size_t sk[8]; int n_sk = 0;          /* cold-escape rel32s -> fb_pos */
    /* container kind: mov ecx, [r13 + ro_disp(a*16)]; LIST|TUPLE else cold */
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_LIST);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);    /* je OK: it IS a list */
    size_t jok = eb_pos(&c->code); eb_dword(&c->code, 0);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_TUPLE);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);    /* jne cold */
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    { size_t ok_pos = eb_pos(&c->code); pl_add_abs(&c->patches, jok, ok_pos); }
    /* o = [r13 + ro_disp(a*16 + 8)] -> r11 */
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    /* idx = ri[b]; negative fix; bounds */
    ld_i64_l(c, RCX, in->b);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
    modrm(&c->code, 3, RCX, RCX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x89);
    size_t neg_skip = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x03);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list_count));
    pl_add_abs(&c->patches, neg_skip, eb_pos(&c->code));
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x3B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list_count));
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);    /* jae cold */
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    /* rax = o->list ; rcx <<= 1 (element addressing: [rax + rcx*8]) */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list));
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0xD1); modrm(&c->code, 3, 4, RCX); /* shl rcx, 1 */
    /* OLD element kind -> r8d BEFORE the value load (the load clobbers
     * rcx/rdx; reading it after the load was the first draft's crash) */
    rex(&c->code, false, true, false, false);            /* REX.R: reg=r8 */
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R8 & 7, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, 0);                               /* mov r8d, [rax+rcx*8] */
    /* value load */
    if (in->op == OP_SET_LIST_I) {
        ld_i64_l(c, RDX, in->c);                         /* rdx = int payload */
    } else if (in->op == OP_SET_LIST_F) {
        ld_f64_l(c, 0, in->c);                           /* xmm0 = f64 payload */
        eb_byte(&c->code, 0x66);
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x7E);
        modrm(&c->code, 3, 0, RDX & 7);                  /* movq rdx, xmm0 */
    } else {
        /* r9 = ro[c].u ; r10d = ro[c].kind */
        rex(&c->code, true, true, false, true);
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, R9 & 7, 4);
        sib(&c->code, 0, 4, R13);
        eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue) + offsetof(SxlValue, u)));
        rex(&c->code, false, true, false, true);
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, R10 & 7, 4);
        sib(&c->code, 0, 4, R13);
        eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue)));
        /* RETAIN the new value first (self-alias safety): heap kinds only,
         * then the SXL_REF_IMMORTAL guard (refcount -1 is permanent) */
        rex(&c->code, false, true, false, false);        /* REX.R: reg=r10 */
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R10 & 7); eb_dword(&c->code, (uint32_t)VAL_STRING);
        eb_byte(&c->code, 0x7C); eb_byte(&c->code, 0x09); /* jl +9 */
        eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0x39); eb_byte(&c->code, 0xFF); /* cmp dword [r9], -1 */
        eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x03); /* je +3: immortal */
        eb_byte(&c->code, 0x41); eb_byte(&c->code, 0xFF); eb_byte(&c->code, 0x01); /* inc dword [r9] */
    }
    /* park everything caller-saved across the release call: 6 pushes
     * keep rsp%16==8 (odd push counts break emit_call_ptr's alignment) */
    eb_byte(&c->code, 0x50);                             /* push rax */
    eb_byte(&c->code, 0x51);                             /* push rcx */
    eb_byte(&c->code, 0x52);                             /* push rdx */
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x50);    /* push r8 */
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x53);    /* push r11 */
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x51);    /* push r9 (pad on I/F) */
    /* RELEASE the old element (heap kinds only): rcx = [rax+rcx*8+8];
     * dec dword [rcx] - MEMORY form; jne join; rdi=rcx; free-at-zero */
    rex(&c->code, false, false, false, true);            /* REX.B: rm=r8 */
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R8 & 7); eb_dword(&c->code, (uint32_t)VAL_STRING);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8C);    /* jl rel32 */
    size_t jrel = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u)); /* rcx = old.u */
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0xFF); modrm(&c->code, 0, 1, RCX); /* dec dword [rcx] */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);    /* jne rel32 */
    size_t jne_p = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, RDI, RCX);
    emit_call_ptr(c, PREF_HELPER, SXH_REL_ZERO, 0);
    size_t join = eb_pos(&c->code);
    pl_add_abs(&c->patches, jrel, join); pl_add_abs(&c->patches, jne_p, join);
    /* pop r9; pop r11; pop r8; pop rdx; pop rcx; pop rax */
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x59);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x5B);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x58);
    eb_byte(&c->code, 0x5A);
    eb_byte(&c->code, 0x59);
    eb_byte(&c->code, 0x58);
    /* store the new value */
    if (is_obj) {
        /* r8d = ro[c].kind (re-loaded after the release call - ro[c] is
         * frame memory, untouched by the free) */
        rex(&c->code, false, true, false, true);
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, R8 & 7, 4);
        sib(&c->code, 0, 4, R13);
        eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue)));
        rex(&c->code, false, true, false, false);        /* REX.R: reg=r8 */
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, R8 & 7, 4);
        sib(&c->code, 3, RCX, RAX);
        eb_dword(&c->code, 0);                           /* [rax+rcx*8] = kind */
        rex(&c->code, true, true, false, false);         /* REX.W|R: reg=r9 */
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, R9 & 7, 4);
        sib(&c->code, 3, RCX, RAX);
        eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u)); /* [..+8] = u */
    } else {
        /* C7 /0: imm32 straight into [rax + rcx*8] - no register wear */
        eb_byte(&c->code, 0xC7);
        modrm(&c->code, 2, 0, 4);
        sib(&c->code, 3, RCX, RAX);
        eb_dword(&c->code, 0);
        eb_dword(&c->code, (uint32_t)(in->op == OP_SET_LIST_I ? VAL_INT : VAL_FLOAT));
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, RDX, 4);
        sib(&c->code, 3, RCX, RAX);
        eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u)); /* [..+8] = u */
    }
    /* ---- flat mirror maintenance (rax=rflat, rcx=idx2, r11=o) ----
     * Layout: [nonnull-check] [route] UPD [store+jmp] KILL [helper] DONE.
     * Inline-block jumps are rel32s patched by position below. */
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, flat));
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);   /* test rax, rax */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);        /* je rel32 -> DONE */
    size_t jflatnull = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t upd_jmp[2]; int n_upd = 0;    /* O-path je rel32s -> UPD */
    size_t kill_jmp[2]; int n_kill = 0;  /* route/overflow rel32s -> KILL */
    if (in->op == OP_SET_LIST_F) {
        /* a float payload breaks an int-only mirror: straight to kill */
        eb_byte(&c->code, 0xE9);
        kill_jmp[n_kill++] = eb_pos(&c->code); eb_dword(&c->code, 0);
    } else if (is_obj) {
        /* INT or BOOL keep the mirror; anything else kills it */
        rex(&c->code, false, false, false, true);        /* REX.B: rm=r8 */
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R8 & 7); eb_dword(&c->code, (uint32_t)VAL_INT);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
        upd_jmp[n_upd++] = eb_pos(&c->code); eb_dword(&c->code, 0);
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R8 & 7); eb_dword(&c->code, (uint32_t)VAL_BOOL);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
        upd_jmp[n_upd++] = eb_pos(&c->code); eb_dword(&c->code, 0);
        eb_byte(&c->code, 0xE9);
        kill_jmp[n_kill++] = eb_pos(&c->code); eb_dword(&c->code, 0);
    }
    /* UPD: idx < flat_cap? (rcx = 2*idx vs 2*flat_cap - unsigned, idx>=0) */
    /* v1.47.0-wip fix: the cap compare used RDX - which carries the INT
     * payload on SET_LIST_I - so the mirror store then wrote 2*flat_cap
     * instead of the stored value (xs[0]=3 read back 2*cap through the
     * fast GET_LIST_I path). The compare uses R10: dead on every route
     * at this point (O route re-derives kind into R8D after the pops). */
    size_t upd_pos = eb_pos(&c->code);
    rex(&c->code, true, true, false, true);          /* REX.W|R|B: reg=r10, base=r11 */
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R10 & 7, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, flat_cap));
    rex(&c->code, true, true, false, true);          /* REX.W|R|B: rm bits=010 must be r10, not rdx */
    eb_byte(&c->code, 0x01); modrm(&c->code, 3, R10 & 7, R10 & 7);   /* add r10, r10 */
    rex(&c->code, true, true, false, false);
    eb_byte(&c->code, 0x39); modrm(&c->code, 3, R10 & 7, RCX & 7);   /* cmp rcx, r10 */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);        /* jae rel32 -> KILL */
    kill_jmp[n_kill++] = eb_pos(&c->code); eb_dword(&c->code, 0);
    /* flat[idx] = payload: [rax + rcx*4] (idx*2*4 = idx*8) */
    if (is_obj) {
        rex(&c->code, true, true, false, false);         /* REX.W|R: reg=r9 */
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, R9 & 7, 4);
        sib(&c->code, 2, RCX, RAX);
        eb_dword(&c->code, 0);
    } else {
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, RDX, 4);
        sib(&c->code, 2, RCX, RAX);
        eb_dword(&c->code, 0);
    }
    eb_byte(&c->code, 0xE9);                             /* jmp rel32 -> DONE */
    size_t jdone = eb_pos(&c->code); eb_dword(&c->code, 0);
    /* KILL: rdi = o; call sxl_rt_flat_kill (frees flat, NULLs + caps 0) */
    size_t kill_pos = eb_pos(&c->code);
    mov_rr(&c->code, RDI, R11);
    emit_call_ptr(c, PREF_HELPER, SXH_FLAT_KILL, 0);
    /* DONE: end of the fast path */
    size_t end_of_fast = eb_pos(&c->code);
    /* every inline-block rel32 now has its target: register them all
     * with the shared patch table (fixed up once at compile end) */
    for (int i = 0; i < n_upd; i++) pl_add_abs(&c->patches, upd_jmp[i], upd_pos);
    for (int i = 0; i < n_kill; i++) pl_add_abs(&c->patches, kill_jmp[i], kill_pos);
    pl_add_abs(&c->patches, jdone, end_of_fast);
    pl_add_abs(&c->patches, jflatnull, end_of_fast);
    /* skip the cold path */
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_op_helper(c, in);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jover, end_pos);
}

/* Emit: sxl_jit_op(frame r12, in imm64, fn, globals rbx, &loc, ok).
 * fn is known at compile time; &loc and ok live in the prologue stack
 * slots ([rsp+0] / [rsp+8]) and land directly in r8 / r9 - no stack
 * juggling. js rel32 escapes to the error path (patched to the next
 * instruction's offset like call_user). */
static void emit_op_helper(JitCompiler *c, IrInstr *in) {
    ra_sync_at_fork(c);     /* also the cold tail of conditional fast paths */
    mov_rr(&c->code, RDI, R12);
    emit_ptr(c, RSI, PREF_INSTR, c->fn_idx, in - c->fn->code);
    emit_ptr(c, RDX, PREF_FN, c->fn_idx, 0);
    ld_frame(&c->code, RCX, 40);                  /* globals (frame field, v1.15.0) */
    ld_frame(&c->code, R8, 24);                    /* &loc (frame field) */
    ld_frame(&c->code, R9, 32);                    /* ok   (frame field) */
    emit_call_ptr(c, PREF_HELPER, SXH_OP, 0);
    /* v1.15.0: ops whose destination is a TYPED register wrote it through
     * the helper (memory) - drop any stale cache copy */
    if (c->ra) {
        if (in->op == OP_UNBOX) {
            /* the destination file follows k: I64 or F64 */
            if (in->k == RK_F64) ra_drop_f(c, in->a); else ra_drop_i(c, in->a);
        } else if (in->op == OP_LEN || in->op == OP_TRUTHY || in->op == OP_CMP_OBJ) {
            ra_drop_i(c, in->a);
        }
    }
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);   /* test eax, eax */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);        /* js rel32     */
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    pl_add_abs(&c->patches, patch, 0);
}

/* does instr `in` define/use I64 (file 0) / F64 (file 1) registers? */
static void ir_def_use(IrInstr *in, int file, bool *def, bool *use_b, bool *use_c) {
    *def = *use_b = *use_c = false;
    if (file == 0) {   /* I64 */
        switch (in->op) {
            case OP_LDC_I: *def = true; break;
            case OP_MOV: if (in->k == RK_I64) { *def = true; *use_b = true; } break;
            case OP_ADD_I: case OP_SUB_I: case OP_MUL_I: case OP_AND_I:
            case OP_OR_I: case OP_XOR_I: case OP_SHL_I: case OP_SHR_I:
            case OP_DIV_I: case OP_FLOORDIV_I: case OP_MOD_I: case OP_POW_I:
                *def = true; *use_b = *use_c = true; break;
            case OP_NEG_I: case OP_BITNOT_I: *def = true; *use_b = true; break;
            case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I:
            case OP_LE_I: case OP_GE_I:
                *def = true; *use_b = *use_c = true; break;
            case OP_I2F: *use_b = true; break;
            case OP_F2I: *def = true; break;
            case OP_UNBOX: if (in->k == RK_I64) { *def = true; } break;
            case OP_BOX: if (in->k == RK_I64) { *use_b = true; } break;
            case OP_BIN_DYN: break;   /* OBJ operands only */
            case OP_GET_LIST_I: *def = true; *use_c = true; break;
            case OP_LIST_HDR: *def = true; *use_c = true; break;   /* c is a second
                dst the liveness engine cannot express; treating it as a use
                keeps it live - conservative, and the hdr only ever writes
                fresh pass-allocated vregs */
            case OP_GET_LIST_IC: *def = true; *use_c = true; break;
            case OP_SET_LIST_I: *use_b = *use_c = true; break;
            case OP_GET_STRCHAR: *use_c = true; break;
            case OP_SLICE: {
                /* I64 window [c, c+popcount(imm)) is read */
                int n = ((in->imm & 1) ? 1 : 0) + ((in->imm & 2) ? 1 : 0) + ((in->imm & 4) ? 1 : 0);
                (void)n;   /* window regs are read via memory by the helper;
                            * conservatively mark none - the helper loads
                            * straight from the frame */
                break; }
            case OP_JMPIF: case OP_JMPIFNOT: break;   /* in->a handled by the caller */
            case OP_RET: if (in->k == RK_I64) *use_b = true; break;
            default: break;
        }
    } else {           /* F64 */
        switch (in->op) {
            case OP_LDC_F: *def = true; break;
            case OP_MOV: if (in->k == RK_F64) { *def = true; *use_b = true; } break;
            case OP_ADD_F: case OP_SUB_F: case OP_MUL_F: case OP_DIV_F:
            case OP_FLOORDIV_F: case OP_MOD_F: case OP_POW_F:
                *def = true; *use_b = *use_c = true; break;
            case OP_NEG_F: *def = true; *use_b = true; break;
            case OP_EQ_F: case OP_NE_F: case OP_LT_F: case OP_GT_F:
            case OP_LE_F: case OP_GE_F:
                *def = true; *use_b = *use_c = true; break;
            case OP_I2F: *def = true; break;
            case OP_F2I: *use_b = true; break;
            case OP_UNBOX: if (in->k == RK_F64) *def = true; break;
            case OP_BOX: if (in->k == RK_F64) *use_b = true; break;
            case OP_GET_LIST_F: *def = true; *use_c = true; break;
            case OP_SET_LIST_F: *use_c = true; break;
            case OP_RET: if (in->k == RK_F64) *use_b = true; break;
            default: break;
        }
    }
}

/* Compute live-in sets for `file` (0=I64, 1=F64) into live_in[pc] bitmap.
 * Returns a malloc'd bitmap array of fn->n_code entries (each ceil(nregs/8)
 * bytes) or NULL when the file is empty. */
static u8 *compute_live_in(IrFunc *fn, int file) {
    s32 n = file == 0 ? fn->n_i64 : fn->n_f64;
    if (n <= 0) return NULL;
    size_t row = (size_t)((n + 7) / 8);
    u8 *live = calloc((size_t)fn->n_code, row);   /* live-in per pc */
    u8 *cur   = calloc(row, 1);
    u8 *next  = calloc(row, 1);
    /* iterate to fixpoint (backward); the IR is small */
    for (int iter = 0; iter < fn->n_code + 2; iter++) {
        bool changed = false;
        for (s32 pc = fn->n_code - 1; pc >= 0; pc--) {
            memset(next, 0, row);
            IrInstr *in = &fn->code[pc];
            bool def, ub, uc;
            ir_def_use(in, file, &def, &ub, &uc);
            /* successors */
            s32 succ[2]; int nsucc = 0;
            if (in->op == OP_JMP) { succ[nsucc++] = (s32)in->imm; }
            else if (in->op == OP_JMPIF || in->op == OP_JMPIFNOT) {
                succ[nsucc++] = (s32)in->imm; succ[nsucc++] = pc + 1;
            } else if (in->op == OP_RET) {
                nsucc = 0;
            } else if (pc + 1 < fn->n_code) {
                succ[nsucc++] = pc + 1;
            }
            for (int s = 0; s < nsucc; s++) {
                s32 t = succ[s];
                if (t < 0 || t >= fn->n_code) continue;
                for (size_t k = 0; k < row; k++) next[k] |= live[t * row + k];
            }
            /* the conditional branches test in->a */
            if ((in->op == OP_JMPIF || in->op == OP_JMPIFNOT) && in->a >= 0 && in->a < n)
                next[(size_t)in->a / 8] |= (u8)(1u << (in->a % 8));
            /* kill def, add uses */
            if (def && in->a >= 0 && in->a < n) {
                size_t byte = (size_t)in->a / 8; u8 bit = (u8)(1u << (in->a % 8));
                next[byte] &= (u8)~bit;
            }
            if (ub && in->b >= 0 && in->b < n) next[(size_t)in->b / 8] |= (u8)(1u << (in->b % 8));
            if (uc && in->c >= 0 && in->c < n) next[(size_t)in->c / 8] |= (u8)(1u << (in->c % 8));
            if (memcmp(&live[pc * row], next, row) != 0) {
                memcpy(&live[pc * row], next, row);
                changed = true;
            }
        }
        if (!changed) break;
        (void)cur;
    }
    free(cur); free(next);
    return live;
}

/* ---- allocator ---- */

static void ra_init(RegAlloc *ra, IrFunc *fn) {
    memset(ra, 0, sizeof(*ra));
    ra->n_gpr = GPR_N_CALLEE + GPR_N_CALLER + (fn->n_f64 == 0 ? 1 : 0);
    ra->n_xmm = fn->n_f64 > 0 ? XMM_POOL_MAX : 0;
    ra->n_f64_zero = fn->n_f64 == 0;
    ra->loc_i = calloc((size_t)(fn->n_i64 > 0 ? fn->n_i64 : 1), sizeof(s32));
    ra->loc_f = calloc((size_t)(fn->n_f64 > 0 ? fn->n_f64 : 1), sizeof(s32));
    for (s32 i = 0; i < fn->n_i64; i++) ra->loc_i[i] = 0;
    for (s32 i = 0; i < fn->n_f64; i++) ra->loc_f[i] = 0;
    for (s32 i = 0; i < ra->n_gpr; i++) { ra->gpr[i].vreg = -1; ra->gpr[i].dirty = false; }
    for (s32 i = 0; i < ra->n_xmm; i++) { ra->xmm[i].vreg = -1; ra->xmm[i].dirty = false; }
}
static void ra_free(RegAlloc *ra) { free(ra->loc_i); free(ra->loc_f); }

/* ---- v1.15.0 Phase C1: location-aware accessors + sync discipline ----
 * A cached entry is CLEAN (register == frame slot) or DIRTY (register
 * newer). Reads may hit a dirty register (it is the newest value); every
 * op that reads the FRAME (helpers, jumps to other blocks) first stores
 * dirty entries back so memory is authoritative. */

static int ra_gpr_of(RegAlloc *ra, s32 slot) { (void)ra; return gpr_pool[slot]; }

/* load i64 vreg into physical register `dst` (elides when already there) */
static void ld_i64_l(JitCompiler *c, int dst, int vreg) {
    s32 slot = c->ra ? c->ra->loc_i[vreg] : 0;
    if (slot) { int r = gpr_pool[slot - 1]; if (r != dst) mov_rr(&c->code, dst, r); }
    else ld_i64(&c->code, dst, vreg);
}
/* store physical register `src` into i64 vreg (cache write marks dirty) */
static void st_i64_l(JitCompiler *c, int vreg, int src) {
    RegAlloc *ra = c->ra;
    s32 slot = ra ? ra->loc_i[vreg] : 0;
    if (slot) {
        int r = gpr_pool[slot - 1];
        if (r != src) mov_rr(&c->code, r, src);
        ra->gpr[slot - 1].dirty = true;
    } else st_i64(&c->code, vreg, src);
}
static void ld_f64_l(JitCompiler *c, int dst_xmm, int vreg) {
    s32 slot = c->ra ? c->ra->loc_f[vreg] : 0;
    if (slot) {
        int x = xmm_pool[slot - 1];
        if (x != dst_xmm) {
            /* movsd dst, x : F2 (REX) 0F 10 /r, reg field = dst */
            eb_byte(&c->code, 0xF2);
            if ((dst_xmm | x) & 8) rex(&c->code, false, (dst_xmm & 8) != 0, false, (x & 8) != 0);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x10);
            modrm(&c->code, 3, dst_xmm & 7, x & 7);
        }
    } else ld_f64(&c->code, dst_xmm, vreg);
}
static void st_f64_l(JitCompiler *c, int vreg, int src_xmm) {
    RegAlloc *ra = c->ra;
    s32 slot = ra ? ra->loc_f[vreg] : 0;
    if (slot) {
        int x = xmm_pool[slot - 1];
        if (x != src_xmm) {
            /* movsd x, src : F2 (REX) 0F 11 /r, reg field = x (dst) */
            eb_byte(&c->code, 0xF2);
            if ((src_xmm | x) & 8) rex(&c->code, false, (x & 8) != 0, false, (src_xmm & 8) != 0);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x11);
            modrm(&c->code, 3, x & 7, src_xmm & 7);
        }
        ra->xmm[slot - 1].dirty = true;
    } else st_f64(&c->code, vreg, src_xmm);
}

/* store every dirty cache entry back to the frame */
static void ra_flush_dirty(JitCompiler *c) {
    RegAlloc *ra = c->ra;
    if (!ra) return;
    for (s32 i = 0; i < ra->n_gpr; i++)
        if (ra->gpr[i].vreg >= 0 && ra->gpr[i].dirty) {
            st_i64(&c->code, ra->gpr[i].vreg, gpr_pool[i]);
            ra->gpr[i].dirty = false;
        }
    for (s32 i = 0; i < ra->n_xmm; i++)
        if (ra->xmm[i].vreg >= 0 && ra->xmm[i].dirty) {
            st_f64(&c->code, ra->xmm[i].vreg, xmm_pool[i]);
            ra->xmm[i].dirty = false;
        }
}

/* drop one vreg's cache entry (storing it first when dirty) */
static void ra_drop_i(JitCompiler *c, int vreg) {
    RegAlloc *ra = c->ra;
    if (!ra || vreg < 0) return;
    s32 slot = ra->loc_i[vreg];
    if (!slot) return;
    if (ra->gpr[slot - 1].dirty) st_i64(&c->code, vreg, gpr_pool[slot - 1]);
    ra->loc_i[vreg] = 0;
    ra->gpr[slot - 1].vreg = -1;
    ra->gpr[slot - 1].dirty = false;
}
static void ra_drop_f(JitCompiler *c, int vreg) {
    RegAlloc *ra = c->ra;
    if (!ra || vreg < 0) return;
    s32 slot = ra->loc_f[vreg];
    if (!slot) return;
    if (ra->xmm[slot - 1].dirty) st_f64(&c->code, vreg, xmm_pool[slot - 1]);
    ra->loc_f[vreg] = 0;
    ra->xmm[slot - 1].vreg = -1;
    ra->xmm[slot - 1].dirty = false;
}

/* after any C helper call: caller-saved GPRs and every XMM are dead */
static void ra_kill_caller(JitCompiler *c) {
    RegAlloc *ra = c->ra;
    if (!ra) return;
    for (s32 i = GPR_N_CALLEE; i < GPR_N_CALLEE + GPR_N_CALLER && i < ra->n_gpr; i++) {
        if (ra->gpr[i].vreg >= 0) {
            ra->loc_i[ra->gpr[i].vreg] = 0;
            ra->gpr[i].vreg = -1;
            ra->gpr[i].dirty = false;
        }
    }
    for (s32 i = 0; i < ra->n_xmm; i++) {
        if (ra->xmm[i].vreg >= 0) {
            ra->loc_f[ra->xmm[i].vreg] = 0;
            ra->xmm[i].vreg = -1;
            ra->xmm[i].dirty = false;
        }
    }
}

/* fast-path scratch: the given physical registers were clobbered WITHOUT
 * a call (so dirty entries must be stored, not just dropped) */
static void ra_kill_scratch(JitCompiler *c, const int *regs, int n) {
    RegAlloc *ra = c->ra;
    if (!ra) return;
    for (int k = 0; k < n; k++)
        for (s32 i = 0; i < ra->n_gpr; i++)
            if (ra->gpr[i].vreg >= 0 && gpr_pool[i] == regs[k]) ra_drop_i(c, ra->gpr[i].vreg);
}

/* standard pre-helper preamble: memory authoritative, caller-saved dead */
static void ra_before_call(JitCompiler *c) {
    ra_flush_dirty(c);
    ra_kill_caller(c);
}

/* v1.15.0: sync for CONDITIONAL fallbacks (div-by-zero escapes, fast-path
 * shape checks). The fallback runs only on the cold path, so a flush/kill
 * there would desync the HOT path's registers from the compile-time map.
 * The cold path stores every dirty entry AND reloads it: register ==
 * memory on both paths afterwards. */
static void ra_sync_at_fork(JitCompiler *c) {
    RegAlloc *ra = c->ra;
    if (!ra) return;
    for (s32 i = 0; i < ra->n_gpr; i++)
        if (ra->gpr[i].vreg >= 0 && ra->gpr[i].dirty) {
            st_i64(&c->code, ra->gpr[i].vreg, gpr_pool[i]);
            /* v1.24.0-wip: the paired reload was pure redundancy - the
             * store writes the frame FROM this register, which still
             * holds the value. The load re-read what was just written. */
            ra->gpr[i].dirty = false;
        }
    for (s32 i = 0; i < ra->n_xmm; i++)
        if (ra->xmm[i].vreg >= 0 && ra->xmm[i].dirty) {
            st_f64(&c->code, ra->xmm[i].vreg, xmm_pool[i]);
            ra->xmm[i].dirty = false;
        }
}

/* give vreg a free GPR slot at its def point (evict earliest-ending).
 * preload=true also LOADS the frame value into the freshly assigned
 * register: callers that treat the destination as an operand of the
 * coming op (a == b accumulators like `i += 1`) need the real value
 * there, not whatever garbage the register held (v1.15.0 fix). */
static void ra_ensure_i(JitCompiler *c, int vreg, bool preload) {
    RegAlloc *ra = c->ra;
    if (!ra || vreg < 0) return;
    if (ra->loc_i[vreg]) return;
    bool long_range = c->end_i && c->cur_pc < c->end_i[vreg] &&
                      (c->end_i[vreg] - c->cur_pc) > 12;
    /* preference order: long ranges want callee-saved (survive calls),
     * short region-local ranges take caller-saved first */
    s32 order[GPR_POOL_MAX]; int n = 0;
    if (long_range) {
        for (s32 i = 0; i < GPR_N_CALLEE && i < ra->n_gpr; i++) order[n++] = i;
        if (ra->n_gpr > GPR_N_CALLEE + GPR_N_CALLER) order[n++] = GPR_N_CALLEE + GPR_N_CALLER;
        for (s32 i = GPR_N_CALLEE; i < GPR_N_CALLEE + GPR_N_CALLER; i++) order[n++] = i;
    } else {
        for (s32 i = GPR_N_CALLEE; i < GPR_N_CALLEE + GPR_N_CALLER; i++) order[n++] = i;
        for (s32 i = 0; i < GPR_N_CALLEE && i < ra->n_gpr; i++) order[n++] = i;
        if (ra->n_gpr > GPR_N_CALLEE + GPR_N_CALLER) order[n++] = GPR_N_CALLEE + GPR_N_CALLER;
    }
    for (int k = 0; k < n; k++) {
        s32 i = order[k];
        if (ra->gpr[i].vreg == -1) {
            ra->gpr[i].vreg = vreg; ra->gpr[i].dirty = false;
            ra->gpr[i].gen = ra->fork_gen;
            ra->loc_i[vreg] = i + 1;
            if (preload) ld_i64(&c->code, gpr_pool[i], vreg);
            return;
        }
    }
    /* no free slot: evict the entry whose vreg ends soonest */
    s32 best = -1; s32 best_end = -1;
    for (s32 i = 0; i < ra->n_gpr; i++) {
        if (ra->gpr[i].vreg < 0) continue;
        s32 e = c->end_i ? c->end_i[ra->gpr[i].vreg] : c->cur_pc;
        if (best < 0 || e < best_end) { best = i; best_end = e; }
    }
    if (best >= 0) {
        if (ra->gpr[best].dirty) st_i64(&c->code, ra->gpr[best].vreg, gpr_pool[best]);
        ra->loc_i[ra->gpr[best].vreg] = 0;
        ra->gpr[best].vreg = vreg; ra->gpr[best].dirty = false;
        ra->gpr[best].gen = ra->fork_gen;
        ra->loc_i[vreg] = best + 1;
        if (preload) ld_i64(&c->code, gpr_pool[best], vreg);
    }
}
static void ra_ensure_f(JitCompiler *c, int vreg, bool preload) {
    RegAlloc *ra = c->ra;
    if (!ra || vreg < 0) return;
    if (ra->loc_f[vreg]) return;
    for (s32 i = 0; i < ra->n_xmm; i++) {
        if (ra->xmm[i].vreg == -1) {
            ra->xmm[i].vreg = vreg; ra->xmm[i].dirty = false;
            ra->xmm[i].gen = ra->fork_gen;
            ra->loc_f[vreg] = i + 1;
            if (preload) ld_f64(&c->code, xmm_pool[i], vreg);
            return;
        }
    }
    s32 best = -1; s32 best_end = -1;
    for (s32 i = 0; i < ra->n_xmm; i++) {
        if (ra->xmm[i].vreg < 0) continue;
        s32 e = c->end_f ? c->end_f[ra->xmm[i].vreg] : c->cur_pc;
        if (best < 0 || e < best_end) { best = i; best_end = e; }
    }
    if (best >= 0) {
        if (ra->xmm[best].dirty) st_f64(&c->code, ra->xmm[best].vreg, xmm_pool[best]);
        ra->loc_f[ra->xmm[best].vreg] = 0;
        ra->xmm[best].vreg = vreg; ra->xmm[best].dirty = false;
        ra->xmm[best].gen = ra->fork_gen;
        ra->loc_f[vreg] = best + 1;
        if (preload) ld_f64(&c->code, xmm_pool[best], vreg);
    }
}

/* v1.23.0-wip: drop every slot assigned after the current region
 * boundary (a fork since the last join). Values were already flushed by
 * the arrival edge, so dropping is safe; later uses reload. */
static void ra_drop_post_region(JitCompiler *c) {
    RegAlloc *ra = c->ra;
    if (!ra) return;
    for (s32 i = 0; i < ra->n_gpr; i++)
        if (ra->gpr[i].vreg >= 0 && ra->gpr[i].gen > ra->region_gen) {
            ra->loc_i[ra->gpr[i].vreg] = 0;
            ra->gpr[i].vreg = -1; ra->gpr[i].dirty = false;
        }
    for (s32 i = 0; i < ra->n_xmm; i++)
        if (ra->xmm[i].vreg >= 0 && ra->xmm[i].gen > ra->region_gen) {
            ra->loc_f[ra->xmm[i].vreg] = 0;
            ra->xmm[i].vreg = -1; ra->xmm[i].dirty = false;
        }
}

/* per-instruction allocator prelude: expire dead ranges, join resets */
static void ra_prelude(JitCompiler *c, int pc) {
    RegAlloc *ra = c->ra;
    c->cur_pc = pc;
    if (!ra) return;

    /* v1.15.0: at a join, kill the caller-saved caches WITHOUT storing.
     * Every dirty value was already flushed by the arrival edge itself:
     * the fall-through runs the pre-entry flush (see compile_instr), and
     * jump predecessors flush inside their JMPIF/JMPIF/JMP emission.
     * Storing HERE would be wrong: the latch re-enters through pom(pc),
     * past that flush, carrying DIFFERENT register contents - the
     * original flush-at-join corrupted the hoisted header values. */
    if (c->is_join && c->is_join[pc]) {
        ra_kill_caller(c);
        ra_drop_post_region(c);
        ra->region_gen = ra->fork_gen;
    }
}

/* ---- the main compile loop ---- */

/* ====================================================================
 * v1.25.0 Phase C: true-SIMD list reduction (paddq) on the dual-acc shape
 *
 * pass_list_reduce (opt.c) rewrites the canonical int-list sum loop into
 * two lanes per iteration using only existing IR ops, so the VM runs it
 * unchanged. This backend takes the final step: when the emitter reaches
 * a loop header whose body has the exact dual-acc shape the pass emits,
 * it prepends a vector PRE-LOOP to the scalar header:
 *
 *   ; rdx = flat, rcx = idx, xmm0 = [s_a, s_b] (one paddq per iteration)
 *   vmin = min(min(cnt - 1, lim), CAP)
 * .vloop:
 *   cmp rcx, vmin ; jge .sync       ; exit (OOB-approach or bound)
 *   movdqu xmm1, [rdx + rcx*8]      ; BOTH elements, one load
 *   paddq  xmm0, xmm1               ; both lanes, one add
 *   add    rcx, 2
 *   jmp .vloop
 * .sync: store idx, lane0 -> s_a, lane1 -> s_b; fall through
 * .early: fall through (nothing modified)
 *
 * Every unusual condition falls back to the scalar body BEFORE any vector
 * work, so semantics stay byte-identical with the VM/AOT scalar paths:
 *   - flat == NULL (GET_LIST_IC's container fallback) -> scalar
 *   - idx < 0 (the negative-index fixup is per-element scalar work) -> scalar
 *   - idx >= vmin, where vmin = min(cnt-1, lim, CAP): cnt-1 guards both
 *     lanes (idx <= cnt-2 keeps idx+1 <= cnt-1), lim is the scalar loop's
 *     own signed bound, and CAP = 2^62 closes the idx += 2 signed-overflow
 *     window where `jge` would miss at the wrap - past it the scalar loop
 *     continues exactly as the un-accelerated path would.
 *   - the scalar header re-evaluates idx < lim after the handoff, so the
 *     exit idx, the tail and any IndexError line match the pure scalar
 *     run instruction for instruction (an over-length bound raises from
 *     the scalar body's own GET_LIST_IC, never from the vector loop).
 * The preamble is reached only by fall-through from the pre-header; OSR
 * enters at pom(header), past it, and AOT emission shares this code with
 * no relocations (pc-relative jumps and frame-relative loads only).
 * ==================================================================== */

/* exactly one writer, and it is OP_LDC_I with the given imm (the same
 * single-writer discipline pass_list_reduce applies to `one`) */
static bool vec_const_is(IrFunc *fn, s32 vreg, s64 imm) {
    s32 w = -1;
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        bool d, ub, uc;
        ir_def_use(&fn->code[pc], 0, &d, &ub, &uc);
        if (d && fn->code[pc].a == vreg) { if (w >= 0) return false; w = pc; }
    }
    return w >= 0 && fn->code[w].op == OP_LDC_I && fn->code[w].imm == imm;
}

/* match the exact dual-accumulator shape pass_list_reduce emits.
 * pc points at the loop header's LT_I. On match, reports the vregs the
 * preamble needs. Any deviation (a later pass rewrote something, a
 * hand-written loop only looks similar) -> no match, pure scalar. */
static bool vec_reduce_shape(IrFunc *fn, int pc,
                             s32 *idx_v, s32 *sa_v, s32 *sb_v, s32 *lim_v,
                             s32 *flat_v, s32 *cnt_v) {
    if (pc + 10 > fn->n_code) return false;    /* need LT..JMP inclusive */
    IrInstr *lt = &fn->code[pc], *br = &fn->code[pc + 1];
    IrInstr *mv = &fn->code[pc + 2], *g1 = &fn->code[pc + 3];
    IrInstr *a1 = &fn->code[pc + 4], *ai = &fn->code[pc + 5];
    IrInstr *g2 = &fn->code[pc + 6], *a2 = &fn->code[pc + 7];
    IrInstr *st = &fn->code[pc + 8], *be = &fn->code[pc + 9];
    if (lt->op != OP_LT_I || br->op != OP_JMPIFNOT || br->a != lt->a) return false;
    if (mv->op != OP_MOV || mv->k != RK_I64 || mv->b != lt->b) return false;
    if (g1->op != OP_GET_LIST_IC || g1->k != RK_I64 || g1->c != mv->a) return false;
    if (a1->op != OP_ADD_I || a1->k != RK_I64 || a1->a != a1->b || a1->c != g1->a) return false;
    if (ai->op != OP_ADD_I || ai->k != RK_I64 || ai->a == ai->b || ai->b != lt->b) return false;
    if (g2->op != OP_GET_LIST_IC || g2->k != RK_I64 || g2->c != ai->a || g2->b != g1->b ||
        g2->imm != g1->imm) return false;
    if (a2->op != OP_ADD_I || a2->k != RK_I64 || a2->a != a2->b || a2->c != g2->a) return false;
    if (st->op != OP_ADD_I || st->k != RK_I64 || st->a != st->b || st->b != lt->b) return false;
    if (be->op != OP_JMP || be->imm != pc) return false;
    /* movdqu reads flat[idx] and flat[idx+1] as one 16-byte chunk: the
     * stride must be the canonical constant 2 and the lane-2 index bump
     * the canonical constant 1 */
    if (!vec_const_is(fn, st->c, 2)) return false;
    if (!vec_const_is(fn, ai->c, 1)) return false;
    s32 iv = lt->b, sv_a = a1->a, sv_b = a2->a;
    if (sv_a == sv_b || sv_a == iv || sv_b == iv) return false;
    s32 fv = (s32)(g1->imm >> 32), cv = (s32)(g1->imm & 0xffffffffLL);
    if (fv < 0 || cv < 0 || fv >= fn->n_i64 || cv >= fn->n_i64) return false;
    *idx_v = iv; *sa_v = sv_a; *sb_v = sv_b; *lim_v = lt->c;
    *flat_v = fv; *cnt_v = cv;
    return true;
}

/* emit the vector pre-loop when fn->code[pc] heads a reduce loop */
static void try_vec_reduce(JitCompiler *c, IrFunc *fn, int pc) {
    s32 idx_v, sa_v, sb_v, lim_v, flat_v, cnt_v;
    if (!vec_reduce_shape(fn, pc, &idx_v, &sa_v, &sb_v, &lim_v, &flat_v, &cnt_v)) return;
    if (getenv("SXL_VEC_TRACE"))
        fprintf(stderr, "[vec] reduce header pc=%d: paddq pre-loop (idx=%d s=%d/%d flat=%d cnt=%d)\n",
                pc, idx_v, sa_v, sb_v, flat_v, cnt_v);

    /* memory authoritative, then release every scratch reg the pre-loop
     * clobbers (all caller-saved pool members; the callee-saved pool and
     * both f64/XMM pools are untouched - xmm0/xmm1 are never allocated) */
    ra_flush_dirty(c);
    { static const int scr[] = { RAX, RCX, RDX, RDI, R8, R9, R10, R11 }; ra_kill_scratch(c, scr, 8); }

    /* xmm0 = [s_a, s_b]: the lane accumulators at their pre-header values.
     * NOTE the staging registers MUST be RAX/RDX (rm < 8, no REX.B): this
     * environment mis-executes 66-REX.B movq GPR<->XMM forms through r8+ -
     * the v1.25.0 bring-up bug (garbage lanes, "missing" summed elements). */
    ld_i64_l(c, RAX, sa_v);
    vec_movq_to_xmm(&c->code, 0, RAX);
    ld_i64_l(c, RDX, sb_v);
    vec_movq_to_xmm(&c->code, 1, RDX);
    vec_punpcklqdq(&c->code, 0, 1);

    /* entry guards: flat must be live (the container-fallback shape is
     * scalar-only) and idx must be non-negative (the per-element fixup is
     * scalar work). Both jump to .early with NOTHING modified. */
    ld_i64_l(c, RDX, flat_v);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RDX, RDX);      /* test rdx, rdx */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
    size_t p_flat = eb_pos(&c->code); eb_dword(&c->code, 0);    /* jz .early */
    ld_i64_l(c, RCX, idx_v);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RCX, RCX);      /* test rcx, rcx */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);
    size_t js_early = eb_pos(&c->code); eb_dword(&c->code, 0);  /* js .early */

    /* vmin = min(min(cnt - 1, lim), CAP) - three-way, once, in R11.
     * R10/R11 in the rm field need REX.B, in the reg field REX.R. */
    ld_i64_l(c, RAX, cnt_v);
    ld_i64_l(c, R10, lim_v);
    mov_rr(&c->code, R11, RAX);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x83); modrm(&c->code, 3, 5, R11); eb_byte(&c->code, 1);  /* sub r11, 1 */
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x39); modrm(&c->code, 3, R10, R11);      /* cmp r11, r10 */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8E);           /* jle rel32 */
    size_t jle1 = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, R11, R10);
    pl_add_abs(&c->patches, jle1, eb_pos(&c->code));
    mov_imm64_or32(&c->code, R10, (uint64_t)1 << 62);           /* the overflow cap */
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x39); modrm(&c->code, 3, R10, R11);      /* cmp r11, r10 */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8E);
    size_t jle2 = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, R11, R10);
    pl_add_abs(&c->patches, jle2, eb_pos(&c->code));

    size_t voff = eb_pos(&c->code);                             /* .vloop */
    rex(&c->code, true, true, false, false);
    eb_byte(&c->code, 0x39); modrm(&c->code, 3, R11, RCX);      /* cmp rcx, vmin */
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8D);
    size_t p_sync = eb_pos(&c->code); eb_dword(&c->code, 0);    /* jge .sync */
    vec_movdqu_load(&c->code, 1, RDX, RCX);                     /* both elements */
    vec_paddq(&c->code, 0, 1);                                  /* both lanes */
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x83); modrm(&c->code, 3, 0, RCX); eb_byte(&c->code, 2);  /* add rcx, 2 */
    eb_byte(&c->code, 0xE9);                                    /* jmp .vloop (backward,
                                                                 * target already known) */
    eb_dword(&c->code, (uint32_t)(int32_t)(voff - (eb_pos(&c->code) + 4)));

    size_t soff = eb_pos(&c->code);                             /* .sync */
    /* hand idx back first, then extract the lanes through MEMORY: this
     * platform mis-executes movq r64,xmm / punpckhqdq from JIT pages (the
     * v1.25.0 bring-up bug: lanes read as the wrong quad), while SSE memory
     * stores and GPR loads are exact - the same discipline the f64 path's
     * st_f64 has relied on since v1.8.0. */
    st_i64_l(c, idx_v, RCX);                                    /* hand back idx */
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x83); modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 32); /* sub rsp,32 */
    {                                                           /* movdqu [rsp], xmm0 */
        eb_byte(&c->code, 0xF3); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x7F);
        modrm(&c->code, 0, 0, 4); sib(&c->code, 0, 4, RSP);
    }
    {                                                           /* mov rax, [rsp] */
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x8B); modrm(&c->code, 0, RAX, 4); sib(&c->code, 0, 4, RSP);
    }
    {                                                           /* mov rcx, [rsp+8] */
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x8B); modrm(&c->code, 1, RCX, 4); sib(&c->code, 0, 4, RSP);
        eb_byte(&c->code, 8);
    }
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x83); modrm(&c->code, 3, 0, RSP); eb_byte(&c->code, 32); /* add rsp,32 */
    st_i64_l(c, sa_v, RAX);
    st_i64_l(c, sb_v, RCX);
    size_t eoff = eb_pos(&c->code);                             /* .early */
    pl_add_abs(&c->patches, p_flat, eoff);
    pl_add_abs(&c->patches, js_early, eoff);
    pl_add_abs(&c->patches, p_sync, soff);
}

static void compile_instr(JitCompiler *c, IrInstr *in, int pc) {

    /* v1.15.0 ROOT-CAUSE FIX #2: the flush for a join's fall-through
     * edge is emitted BEFORE pc's entry point. The fall-through executes
     * it (linear flow), while every jump to pc lands on pom(pc) - AFTER
     * the flush - carrying its own already-flushed state. */
    if (c->ra && c->is_join && c->is_join[pc]) ra_flush_dirty(c);
    if (c->ra && c->is_target && c->is_target[pc])
        ra_drop_post_region(c);    /* v1.23.0-wip: the edge predates the
                                    * body's assignments - never trust them */
    pom_add(&c->pc_off, pc, eb_pos(&c->code));
    ra_prelude(c, pc);                     /* v1.15.0 Phase C1 */
    switch (in->op) {
        case OP_LDC_I: {
            ra_ensure_i(c, in->a, false);
            s32 slot = c->ra ? c->ra->loc_i[in->a] : 0;
            if (slot) {
                mov_imm64_or32(&c->code, gpr_pool[slot - 1], (uint64_t)in->imm);
                c->ra->gpr[slot - 1].dirty = true;
            } else {
                mov_imm64_or32(&c->code, RAX, (uint64_t)in->imm);
                st_i64_l(c, in->a, RAX);
            }
            return;
        }
        case OP_LDC_F: {
            /* Load the 64-bit bit pattern of the double into rax, then
             * movq rax -> xmm. The GPR->XMM form of movq is 66 REX.W
             * 0F 6E (REX.W widens the 32-bit movd to 64); without the
             * REX.W this assembles as MOVD and loads only the low half. */
            mov_imm64(&c->code, RAX, *(uint64_t*)&in->fimm);
            ra_ensure_f(c, in->a, false);
            s32 slot = c->ra ? c->ra->loc_f[in->a] : 0;
            if (slot) {
                int x = xmm_pool[slot - 1];
                eb_byte(&c->code, 0x66); rex(&c->code, true, (x & 8) != 0, false, false);
                eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x6E);
                modrm(&c->code, 3, x & 7, RAX);       /* movq xmm_x, rax */
                c->ra->xmm[slot - 1].dirty = true;
            } else {
                eb_byte(&c->code, 0x66); rex(&c->code, true, false, false, false);
                eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x6E);
                modrm(&c->code, 3, 0, RAX);   /* movq xmm0, rax */
                st_f64_l(c, in->a, 0);
            }
            return;
        }
        case OP_LDC_OBJ: {
            /* sxl_jit_ldc_obj(frame, fn, dst, const_idx) - retained copy */
            ra_before_call(c);
            mov_rr(&c->code, RDI, R12);
            emit_ptr(c, RSI, PREF_FN, c->fn_idx, 0);
            mov_imm32(&c->code, RDX, (uint32_t)in->a);   /* dst */
            mov_imm32(&c->code, RCX, (uint32_t)in->b);   /* const idx */
            emit_call_ptr(c, PREF_HELPER, SXH_LDC_OBJ, 0);
            ra_kill_caller(c);
            return;
        }
        case OP_MOV: {
            if (in->k == RK_I64) {
                s32 sa = c->ra ? c->ra->loc_i[in->a] : 0, sb = c->ra ? c->ra->loc_i[in->b] : 0;
                if (sa && sb) {
                    /* reg -> reg, elided when the allocator put them apart
                     * is impossible - emit the single move */
                    mov_rr(&c->code, gpr_pool[sa - 1], gpr_pool[sb - 1]);
                    c->ra->gpr[sa - 1].dirty = true;
                } else { ld_i64_l(c, RAX, in->b); st_i64_l(c, in->a, RAX); }
            }
            else if (in->k == RK_F64) {
                s32 sa = c->ra ? c->ra->loc_f[in->a] : 0, sb = c->ra ? c->ra->loc_f[in->b] : 0;
                if (sa && sb) {
                    int dx = xmm_pool[sa - 1], sx = xmm_pool[sb - 1];
                    eb_byte(&c->code, 0xF2);
                    if ((dx | sx) & 8) rex(&c->code, false, (dx & 8) != 0, false, (sx & 8) != 0);
                    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x10);
                    modrm(&c->code, 3, dx & 7, sx & 7); /* movsd xmm_a, xmm_b */
                    c->ra->xmm[sa - 1].dirty = true;
                } else { ld_f64_l(c, 0, in->b); st_f64_l(c, in->a, 0); }
            }
            else {
                /* RK_OBJ: sxl_jit_mov_obj(frame, dst, src) */
                ra_before_call(c);
                mov_rr(&c->code, RDI, R12);
                mov_imm32(&c->code, RSI, (uint32_t)in->a);
                mov_imm32(&c->code, RDX, (uint32_t)in->b);
                emit_call_ptr(c, PREF_HELPER, SXH_MOV_OBJ, 0);
                ra_kill_caller(c);
            }
            return;
        }
        case OP_BOX: case OP_BOX_RELEASE: {
            if (in->k == RK_I64 && in->imm == 1) {
                /* v1.19.0: bool-sourced box - the interpreter path builds
                 * the REAL bool (print/str formatting; see vm.c OP_BOX).
                 * Formatting sites are cold; no dedicated native helper. */
                emit_fallback(c, pc);
                ra_kill_caller(c);
                return;
            }
            if (in->k == RK_I64 || in->k == RK_F64) {
                /* sxl_jit_box_reg(frame, dst, src, kind) - both opcodes
                 * share the interpreter's box+store semantics. The helper
                 * reads ri[b]/rf[b] from the frame: flush dirty first. */
                ra_before_call(c);
                mov_rr(&c->code, RDI, R12);
                mov_imm32(&c->code, RSI, (uint32_t)in->a);
                mov_imm32(&c->code, RDX, (uint32_t)in->b);
                mov_imm32(&c->code, RCX, (uint32_t)in->k);
                emit_call_ptr(c, PREF_HELPER, SXH_BOX_REG, 0);
                ra_kill_caller(c);
            } else {
                emit_fallback(c, pc);   /* OBJ->OBJ "box": retain via step */
                ra_kill_caller(c);      /* unconditional step: clobbered */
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
            /* v1.39.0: x86 masks the count to 6 bits and shifts wrap, but
             * the language promotes to bigint - guard the count and
             * verify the shift round-trips, else run the exact
             * interpreter step. Shifts are rare in hot code, so the
             * fork-sync fallback shape (see OP_DIV_I) costs nothing. */
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            /* cmp rcx, 64 (48 83 F9 40) */
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xF9); eb_byte(&c->code, 0x40);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);   /* jae rel32 */
            size_t sh_guard = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
            modrm(&c->code, 3, RDX, RAX);          /* mov rdx, rax (orig b) */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xD3);
            modrm(&c->code, 3, 4, RAX);            /* shl rax, cl */
            st_i64_l(c, in->a, RAX);
            /* round-trip check: (b << c) >> c must give back b */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xD3);
            modrm(&c->code, 3, 7, RDX);            /* sar rdx, cl */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x39);
            modrm(&c->code, 3, RDX, RAX);          /* cmp rax, rdx */
            eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x03);   /* je +3 (done) */
            eb_byte(&c->code, 0xE9);               /* jmp rel32 -> fallback */
            size_t sh_bad = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            eb_byte(&c->code, 0xE9);               /* jmp rel32 -> done */
            size_t sh_over = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            size_t sh_fb = eb_pos(&c->code);
            pl_add_abs(&c->patches, sh_guard, sh_fb);
            pl_add_abs(&c->patches, sh_bad, sh_fb);
            emit_fallback(c, pc);
            pl_add_abs(&c->patches, sh_over, eb_pos(&c->code));
            return;
        }
        case OP_SHR_I: {
            /* v1.39.0: counts >= 64 (and negatives) must match the
             * interpreter's -1/0 result - x86 would mask the count */
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xF9); eb_byte(&c->code, 0x40); /* cmp rcx, 64 */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);   /* jae rel32 */
            size_t sr_guard = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xD3); modrm(&c->code, 3, 5, RAX); /* sar rax, cl */
            st_i64_l(c, in->a, RAX);
            eb_byte(&c->code, 0xE9);               /* jmp rel32 -> done */
            size_t sr_over = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            size_t sr_fb = eb_pos(&c->code);
            pl_add_abs(&c->patches, sr_guard, sr_fb);
            emit_fallback(c, pc);
            pl_add_abs(&c->patches, sr_over, eb_pos(&c->code));
            return;
        }
        case OP_NEG_I: {
            ld_i64_l(c, RAX, in->b);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7); modrm(&c->code, 3, 3, RAX); /* neg rax */
            jit_ovf_site2(c, 0x80);   /* v1.39.0: neg of INT64_MIN overflows */
            st_i64_l(c, in->a, RAX);
            return;
        }
        case OP_BITNOT_I: {
            ld_i64_l(c, RAX, in->b);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7); modrm(&c->code, 3, 2, RAX); /* not rax */
            st_i64_l(c, in->a, RAX);
            return;
        }
        case OP_DIV_I: {
            /* SXL's `/` on two ints produces a FLOAT (the interpreter
             * stores (f64)b/(f64)c into rf[a]) with a divide-by-zero
             * runtime error. Check the divisor, escape to the step helper
             * on zero (which raises exactly like the VM), otherwise
             * cvtsi2sd both operands and divsd. */
            /* v1.34.0 bug-2 root fix: flush dirty cached registers BEFORE
             * the divisor test. The sync inside emit_fallback runs only on
             * the cold (divisor==0) path, but it clears the compile-time
             * dirty flags for BOTH paths - the fast path kept executing
             * with stale memory while the model believed memory was
             * authoritative, so the next reload of a dirty vreg read the
             * pre-loop value (`total += m % 10; m = m // 10` froze the
             * accumulator). Flushing here makes memory authoritative on
             * both paths and also makes the raw ld_i64_l operand reads
             * below safe for dirty-cached operands. */
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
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
            st_f64_l(c, in->a, 0);
            /* v1.15.0: fast path skips the fallback step-call (clobbers
             * caller-saved pool registers - see MOD_I) */
            eb_byte(&c->code, 0xE9);
            size_t over = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            /* patch the jz to the fallback sequence (emitted right after) */
            size_t fb_pos = eb_pos(&c->code);
            pl_add_abs(&c->patches, patch, fb_pos);
            emit_fallback(c, pc);                   /* zero path: VM error */
            pl_add_abs(&c->patches, over, eb_pos(&c->code));
            return;
        }
        case OP_FLOORDIV_I: {
            /* The interpreter uses C's `/` (truncating) - idiv matches. */
            /* v1.34.0 bug-2 root fix: flush dirty registers before the
             * fork (see OP_DIV_I) - the cold-path-only sync desynced the
             * fast path's memory from the compile-time model. */
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RCX, RCX);           /* test rcx, rcx */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);   /* jz rel32 */
            size_t patch = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            /* v1.39.0: INT64_MIN / -1 traps - deopt the call instead; the
             * evaluator promotes the exact 2**63 quotient. ra_sync already
             * ran, so the helper call cannot clobber cached registers. */
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xF9); eb_byte(&c->code, 0xFF); /* cmp rcx, -1 */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);   /* jne rel32 -> fast path */
            size_t fd_skip = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            emit_call_ptr(c, PREF_HELPER, SXH_OVF, 0);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x31); eb_byte(&c->code, 0xC0); /* xor rax, rax */
            st_i64_l(c, in->a, RAX);
            eb_byte(&c->code, 0xE9);
            size_t ovf_done = eb_pos(&c->code);
            eb_dword(&c->code, 0);                  /* jmp to the join */
            size_t fd_cont = eb_pos(&c->code);
            { int32_t rel = (int32_t)(fd_cont - (fd_skip + 4)); memcpy(c->code.buf + fd_skip, &rel, 4); }
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x99); /* cqo */
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7);
            modrm(&c->code, 3, 7, RCX);             /* idiv rcx */
            st_i64_l(c, in->a, RAX);           /* quotient */
            /* v1.15.0: fast path skips the fallback step-call (clobbers
             * caller-saved pool registers - see MOD_I) */
            eb_byte(&c->code, 0xE9);
            size_t over = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            size_t fb_pos = eb_pos(&c->code);
            pl_add_abs(&c->patches, patch, fb_pos);
            emit_fallback(c, pc);
            pl_add_abs(&c->patches, over, eb_pos(&c->code));
            pl_add_abs(&c->patches, ovf_done, eb_pos(&c->code));
            return;
        }
        case OP_MOD_I: {
            /* Python-style modulo: r = b % y; if r != 0 and sign(r) !=
             * sign(y), r += y. idiv gives the C remainder in rdx. */
            /* v1.34.0 bug-2 root fix: flush dirty registers before the
             * fork (see OP_DIV_I) - the cold-path-only sync desynced the
             * fast path's memory from the compile-time model. */
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RCX, RCX);           /* test rcx, rcx */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);   /* jz rel32 */
            size_t patch = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            /* v1.39.0: INT64_MIN % -1 traps - deopt; the evaluator's
             * modulo returns 0 for y == -1 exactly like this path. */
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xF9); eb_byte(&c->code, 0xFF); /* cmp rcx, -1 */
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);   /* jne rel32 -> fast path */
            size_t mod_skip = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            emit_call_ptr(c, PREF_HELPER, SXH_OVF, 0);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x31); eb_byte(&c->code, 0xD2); /* xor rdx, rdx */
            eb_byte(&c->code, 0xE9);
            size_t mod_ovf_join = eb_pos(&c->code);
            eb_dword(&c->code, 0);                  /* jmp to the store */
            size_t mod_cont = eb_pos(&c->code);
            { int32_t rel = (int32_t)(mod_cont - (mod_skip + 4)); memcpy(c->code.buf + mod_skip, &rel, 4); }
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
            {
                int32_t mj = (int32_t)(eb_pos(&c->code) - (mod_ovf_join + 4));
                memcpy(c->code.buf + mod_ovf_join, &mj, 4);
            }
            st_i64_l(c, in->a, RDX);
            /* v1.15.0: the fast path MUST skip the fallback - the step
             * call re-executes this instruction as a C call, which
             * clobbers every caller-saved register the allocator may
             * still be caching values in (harmless pre-allocator where
             * all state lived in memory, fatal with cached registers). */
            eb_byte(&c->code, 0xE9);            /* jmp rel32 over fallback */
            size_t over = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            size_t fallback_pos = eb_pos(&c->code);
            pl_add_abs(&c->patches, patch, fallback_pos);
            emit_fallback(c, pc);
            pl_add_abs(&c->patches, over, eb_pos(&c->code));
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
            ld_f64_l(c, 0, in->b);
            eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x57);
            modrm(&c->code, 3, 1, 1);               /* xorpd xmm1, xmm1 */
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x5C);
            modrm(&c->code, 3, 1, 0);               /* subsd xmm1, xmm0 -> -b */
            st_f64_l(c, in->a, 1);             /* store xmm1 (v1.8.0 stored xmm0) */
            return;
        }
        case OP_I2F: {
            ld_i64_l(c, RAX, in->b);
            /* cvtsi2sd xmm0, rax: REX.W F2 0F 2A /r */
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A); modrm(&c->code, 3, 0, RAX);
            st_f64_l(c, in->a, 0);
            return;
        }
        case OP_F2I: {
            ld_f64_l(c, 0, in->b);
            /* cvttsd2si rax, xmm0: REX.W F2 0F 2C /r */
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2C); modrm(&c->code, 3, RAX, 0);
            st_i64_l(c, in->a, RAX);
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
            ra_flush_dirty(c);             /* the target block reads memory */
            if (in->imm < pc)              /* v1.23.0-wip: back-edge - the
                                            * header's 2nd arrival must not
                                            * inherit the body's slot state */
                ra_drop_post_region(c);
            emit_jmp_rel32(c, 0xE9, 0, (int32_t)in->imm);
            return;
        }
        case OP_JMPIF: {
            ra_flush_dirty(c);             /* successors read the frame */
            ra_drop_post_region(c);        /* v1.23.0-wip: sibling arms */
            if (c->ra) c->ra->fork_gen++;  /* region_gen moves at joins only */
            ld_i64_l(c, RAX, in->a);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX); /* test rax, rax */
            emit_jmp_rel32(c, 0x0F, 0x85, (int32_t)in->imm); /* jne rel32 */
            return;
        }
        case OP_JMPIFNOT: {
            ra_flush_dirty(c);
            ra_drop_post_region(c);        /* v1.23.0-wip: sibling arms */
            if (c->ra) c->ra->fork_gen++;  /* region_gen moves at joins only */
            ld_i64_l(c, RAX, in->a);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);
            emit_jmp_rel32(c, 0x0F, 0x84, (int32_t)in->imm); /* je rel32 */
            return;
        }
        case OP_CALL_USER: {
            emit_call_user(c, in, pc);
            ra_kill_caller(c);          /* unconditional call: clobbered */
            return;
        }
        case OP_RET: {
            if (in->k == IR_RET_NONE) { emit_ret_none(c); return; }
            if (in->k == RK_I64) {
                s32 slot = c->ra ? c->ra->loc_i[in->a] : 0;
                if (slot) { emit_ret_i64(c, gpr_pool[slot - 1]); return; }
                ld_i64_l(c, RAX, in->a); emit_ret_i64(c, RAX); return;
            }
            if (in->k == RK_F64) { emit_ret_f64(c, in->a); return; }
            /* OBJ return: retain through a helper, ABI returns the box. */
            emit_ret_obj(c, in->a);
            return;
        }
        /* v1.11.0: these ops run through the shared sxl_jit_op helper -
         * one C call with register-only arguments instead of the
         * per-op vm_step fallback (call + full interpreter switch). */
        case OP_GET_LIST_I: emit_get_list(c, in, (uint32_t)VAL_INT, false);
            ra_drop_i(c, in->a); return;   /* fast path wrote ri[a] directly */
        case OP_GET_LIST_F: emit_get_list(c, in, (uint32_t)VAL_FLOAT, true);
            ra_drop_f(c, in->a); return;
        case OP_GET_LIST_O: emit_get_list_obj(c, in); return;
        case OP_LIST_HDR: emit_list_hdr(c, in);
            ra_drop_i(c, in->a); ra_drop_i(c, in->c); return;
        case OP_GET_LIST_IC: emit_get_list_ic(c, in);
            ra_drop_i(c, in->a); return;
        case OP_INDEX_DYN:  emit_op_helper(c, in); ra_kill_caller(c); return;
        case OP_BIN_DYN:    emit_bin_dyn(c, in); return;
        case OP_SET_LIST_I: case OP_SET_LIST_F: case OP_SET_LIST_O:
            emit_set_list(c, in);       /* v1.47.0-wip: fully-native store */
            ra_kill_caller(c);          /* the cold helper path clobbers */
            return;
        case OP_APPEND: case OP_LEN: case OP_BUILD_LIST:
        case OP_TRUTHY: case OP_UNBOX: case OP_GET_STRCHAR:
        case OP_CALL_BUILTIN: case OP_CALL_GNAME:
            emit_op_helper(c, in);
            /* v1.16.0: the step writes typed registers through memory -
             * every cached copy in the caller pool is stale now */
            ra_kill_caller(c);
            return;
        default:
            emit_fallback(c, pc);
            ra_kill_caller(c);          /* unconditional step: clobbered */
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

/* v1.12.0: the shared codegen core - emission + branch fixups, used
 * verbatim by BOTH execution modes. On return c->code holds the final
 * bytes except for AOT-mode zero-imm64 relocation sites. */
static bool jit_compile_core(JitCompiler *c) {
    IrFunc *fn = c->fn;

    /* v1.15.0 Phase C1: allocator setup - per-vreg last-use pcs, join
     * flags (jump targets with >1 predecessor), then linear-scan state.
     * SXL_NO_REGALLOC=1 keeps the plain v1.14 frame-based codegen. */
    /* v1.16.0: container ops are allocator-safe now - their fastpaths
     * kill the caller pool at entry (get_list / get_list_obj / bin_dyn)
     * and the step-based ops kill after the unconditional helper call;
     * typed fastpath writes drop the dst cache. Only __top__ stays
     * frame-based. */
    /* v1.18.0-wip: the last gate exclusion is gone - __top__ runs on the
     * allocator too. Correctness rests on the same invariant that covers
     * every other function: ops without a hand-written fastpath take
     * emit_fallback, which syncs every dirty cache to the frame BEFORE
     * the VM step touches memory, and unknown-op destinations are never
     * assigned a cache slot (so a step can't leave a stale cached copy
     * behind). Closure capture (OP_MAKE_FUNC), imports and class setup
     * all read the frame through that synced path. Byte-identity with the
     * evaluator is the matrix's job to prove, per release. */
    bool ra_ok = true;
    if (!getenv("SXL_NO_REGALLOC") && ra_ok &&
        (fn->n_i64 > 0 || fn->n_f64 > 0)) {
        RegAlloc *ra = malloc(sizeof(RegAlloc));
        if (ra) {
            ra_init(ra, fn);
            c->ra = ra;
            c->end_i = calloc((size_t)(fn->n_i64 ? fn->n_i64 : 1), sizeof(s32));
            c->end_f = calloc((size_t)(fn->n_f64 ? fn->n_f64 : 1), sizeof(s32));
            for (s32 pc = 0; pc < fn->n_code; pc++) {
                IrInstr *in = &fn->code[pc];
                bool d, ub, uc;
                if (fn->n_i64 > 0) {
                    ir_def_use(in, 0, &d, &ub, &uc);
                    if ((in->op == OP_JMPIF || in->op == OP_JMPIFNOT) && in->a >= 0 && in->a < fn->n_i64)
                        c->end_i[in->a] = pc;
                    if (d && in->a >= 0 && in->a < fn->n_i64) c->end_i[in->a] = pc;
                    if (ub && in->b >= 0 && in->b < fn->n_i64) c->end_i[in->b] = pc;
                    if (uc && in->c >= 0 && in->c < fn->n_i64) c->end_i[in->c] = pc;
                }
                if (fn->n_f64 > 0) {
                    ir_def_use(in, 1, &d, &ub, &uc);
                    if (d && in->a >= 0 && in->a < fn->n_f64) c->end_f[in->a] = pc;
                    if (ub && in->b >= 0 && in->b < fn->n_f64) c->end_f[in->b] = pc;
                    if (uc && in->c >= 0 && in->c < fn->n_f64) c->end_f[in->c] = pc;
                }
            }
            c->is_join = calloc((size_t)fn->n_code + 1, 1);
            s32 *preds = calloc((size_t)fn->n_code + 1, sizeof(s32));
            if (preds) {
                for (s32 pc = 0; pc < fn->n_code; pc++) {
                    IrInstr *in = &fn->code[pc];
                    if (in->op == OP_JMP) { if (in->imm >= 0 && in->imm < fn->n_code) preds[in->imm]++; }
                    else if (in->op == OP_JMPIF || in->op == OP_JMPIFNOT) {
                        if (in->imm >= 0 && in->imm < fn->n_code) preds[in->imm]++;
                        if (pc + 1 < fn->n_code) preds[pc + 1]++;
                    } else if (in->op != OP_RET && pc + 1 < fn->n_code) preds[pc + 1]++;
                }
                for (s32 pc = 1; pc < fn->n_code; pc++) c->is_join[pc] = preds[pc] >= 2;
                free(preds);
            }
            if (c->is_join) {
                c->is_target = calloc((size_t)fn->n_code + 1, 1);
                for (s32 pc = 0; pc < fn->n_code; pc++) {
                    IrInstr *in = &fn->code[pc];
                    if ((in->op == OP_JMP || in->op == OP_JMPIF || in->op == OP_JMPIFNOT) &&
                        in->imm >= 0 && in->imm < fn->n_code)
                        c->is_target[in->imm] = 1;
                }
            }
        }
    }

    emit_prologue(&c->code);

    for (s32 pc = 0; pc < fn->n_code; pc++) {
        try_vec_reduce(c, fn, pc);   /* v1.25.0: paddq pre-loop, falls through */
        compile_instr(c, &fn->code[pc], pc);
    }

    /* If the last instr wasn't a RET, emit a None return. */
    if (fn->n_code == 0 || fn->code[fn->n_code - 1].op != OP_RET) {
        emit_ret_none(c);
    }

    /* Error epilogue: reached from every js (step/call failure) and the
     * div/mod-by-zero escape hatches. Returns None with *ok already
     * false; the VM's jit-entry teardown releases the frame. */
    size_t err_off = eb_pos(&c->code);
    emit_ret_none(c);

    /* v1.39.0: overflow stubs - after the error epilogue exists, before
     * the jump fix-ups run */
    jit_emit_ovf_stubs(c, err_off);

    /* Fix up jumps. */
    for (size_t i = 0; i < c->patches.count; i++) {
        Patch *p = &c->patches.items[i];
        if (p->is_abs && p->abs_off == 0) continue;  /* error epilogue, below */
        size_t target_off = p->is_abs ? p->abs_off
                                      : pom_lookup(&c->pc_off, p->target_pc);
        int32_t disp = (int32_t)(target_off - (p->patch_pos + 4));
        c->code.buf[p->patch_pos + 0] = disp & 0xff;
        c->code.buf[p->patch_pos + 1] = (disp >> 8) & 0xff;
        c->code.buf[p->patch_pos + 2] = (disp >> 16) & 0xff;
        c->code.buf[p->patch_pos + 3] = (disp >> 24) & 0xff;
    }
    /* The abs patches registered with abs_off == 0 point at the error
     * epilogue (js from emit_fallback / emit_call_user). */
    for (size_t i = 0; i < c->patches.count; i++) {
        Patch *p = &c->patches.items[i];
        if (p->is_abs && p->abs_off == 0) {
            int32_t disp = (int32_t)(err_off - (p->patch_pos + 4));
            c->code.buf[p->patch_pos + 0] = disp & 0xff;
            c->code.buf[p->patch_pos + 1] = (disp >> 8) & 0xff;
            c->code.buf[p->patch_pos + 2] = (disp >> 16) & 0xff;
            c->code.buf[p->patch_pos + 3] = (disp >> 24) & 0xff;
        }
    }

    /* v1.15.0: release the allocator state (per function) */
    if (c->ra) { ra_free(c->ra); free(c->ra); c->ra = NULL; }
    free(c->end_i); c->end_i = NULL;
    free(c->end_f); c->end_f = NULL;
    free(c->is_join); c->is_join = NULL;
    free(c->is_target); c->is_target = NULL;

    return true;
}

/* v1.15.0 Phase B3: functions containing try/except are interpret-only.
 * The interpreter owns the handler stack (VmFrame.try_stack) and unwinds
 * errors to the active handler; native code has no such machinery, so any
 * function with a try op stays off the native paths (JIT + AOT emit).
 * try/except is a cold construct - the bytecode interpreter is exact. */
static bool fn_has_try(IrFunc *fn) {
    for (s32 pc = 0; pc < fn->n_code; pc++)
        if (fn->code[pc].op == OP_TRY_PUSH || fn->code[pc].op == OP_TRY_POP) return true;
    return false;
}

bool sxl_jit_compile(SxlJitCtx *ctx, IrFunc *fn) {
    /* v1.9.0: the JIT covers the full IR - every op either lowers natively
     * or becomes a per-op call to sxl_jit_step (exact interpreter
     * semantics). Only an internal size cap keeps pathological bodies on
     * the interpreter. v1.15.0: try/except functions are interpret-only
     * (the handler stack + error unwind live in sxl_vm_call). */
    if (fn->n_code == 0 || fn->n_code > 8192 || fn_has_try(fn)) { ctx->stats.fell_back++; return false; }

    JitCompiler c = {0};
    c.fn = fn;
    for (int i = 0; i < g_ir_registry_n; i++)
        if (g_ir_registry[i] == fn) { c.fn_idx = i; break; }
    eb_init(&c.code);
    if (!jit_compile_core(&c)) {
        eb_free(&c.code); free(c.patches.items); free(c.pc_off.items);
        free(c.ovf);
        ctx->stats.fell_back++;
        return false;
    }

    /* v1.24.0-wip OSR: append the entry stub AFTER the body. The stub is
     * the main entry's prologue verbatim (it sets r12=frame and loads
     * ri/rf/ro the same way) followed by mov rax, [r12+osr_target]; jmp
     * rax - the target is computed by the interpreter at trigger time and
     * travels in the frame, so the stub holds no absolute addresses and
     * AOT emission is unaffected. */
    size_t stub_off = 0;
    {
        size_t pro = c.pc_off.count ? (size_t)c.pc_off.items[0].off : 0;
        stub_off = c.code.len;
        for (size_t k = 0; k < pro; k++) eb_byte(&c.code, c.code.buf[k]);
        eb_byte(&c.code, 0x49); eb_byte(&c.code, 0x8B); eb_byte(&c.code, 0x84); eb_byte(&c.code, 0x24);
        eb_dword(&c.code, (uint32_t)offsetof(SxlVmFrame, osr_target));
        eb_byte(&c.code, 0xFF); eb_byte(&c.code, 0xE0);
        /* the pc->offset map survives on the IrFunc for OSR lookups */
        fn->n_osr_map = (s32)c.pc_off.count;
        fn->osr_map = malloc((size_t)(c.pc_off.count ? c.pc_off.count : 1) * sizeof(*fn->osr_map));
        for (size_t k = 0; k < c.pc_off.count; k++) {
            fn->osr_map[k].pc = c.pc_off.items[k].pc;
            fn->osr_map[k].off = (s64)c.pc_off.items[k].off;
        }
    }

    /* Copy into mmap'd exec memory. */
    size_t sz = c.code.len;
    size_t page = sysconf(_SC_PAGESIZE);
    size_t mapped = ((sz + page - 1) / page) * page;

    void *mem = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        eb_free(&c.code); free(c.patches.items); free(c.pc_off.items);
        free(c.ovf);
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
    fn->osr_stub = (char *)mem + stub_off;
    ctx->stats.compiled++;
    ctx->stats.code_bytes += sz;

    if (getenv("SXL_JIT_DUMP")) {
        char pth[256];
        snprintf(pth, sizeof(pth), "/tmp/sxls/jit_%s.bin", fn->name);
        FILE *df = fopen(pth, "wb");
        if (df) { fwrite(mem, 1, sz, df); fclose(df); }
        char pth2[256];
        snprintf(pth2, sizeof(pth2), "/tmp/sxls/jit_%s.pcs", fn->name);
        FILE *pf = fopen(pth2, "w");
        if (pf) {
            for (size_t i = 0; i < c.pc_off.count; i++)
                fprintf(pf, "pc %d -> off %zu\n", c.pc_off.items[i].pc, c.pc_off.items[i].off);
            fclose(pf);
        }
        fprintf(stderr, "[jit] dumped %s (%zu bytes)\n", fn->name, sz);
        fprintf(stderr, "[jit] base=%p\n", mem);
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

/* ====================================================================
 * v1.12.0 Phase A: AOT object emission - the SAME generator, "write to
 * disk" mode. Compiles every registry function into one code buffer with
 * relocation records, and serializes the program image the boot loader
 * (compiler/core/aot_boot.c) rebuilds the IR registry from.
 * ==================================================================== */

typedef struct { unsigned char *b; size_t n, cap; } ABuf;
static void ab_put(ABuf *a, const void *p, size_t n) {
    if (a->n + n > a->cap) { a->cap = (a->n + n) * 2 + 64; a->b = realloc(a->b, a->cap); }
    memcpy(a->b + a->n, p, n); a->n += n;
}
static void ab_u32(ABuf *a, uint32_t v) { ab_put(a, &v, 4); }
static void ab_i32(ABuf *a, int32_t v)  { ab_put(a, &v, 4); }
static void ab_u64(ABuf *a, uint64_t v) { ab_put(a, &v, 8); }
static void ab_str(ABuf *a, const char *s) { uint32_t n = s ? (uint32_t)strlen(s) : 0; ab_u32(a, n); if (n) ab_put(a, s, n); }

bool sxl_aot_emit_program(SxlAotObject *out, const char **fail_fn, const char **fail_why) {
    memset(out, 0, sizeof(*out));
    if (g_ir_registry_n <= 0) { *fail_fn = "<program>"; *fail_why = "no IR functions were built"; return false; }

    ABuf code = {0}, img = {0};
    size_t *fn_off = calloc((size_t)g_ir_registry_n, sizeof(size_t));
    int entry_idx = -1, top_idx = -1;

    for (int idx = 0; idx < g_ir_registry_n; idx++) {
        IrFunc *fn = g_ir_registry[idx];
        if (!fn) continue;
        if (strcmp(fn->name, "main") == 0 && entry_idx < 0) entry_idx = idx;
        if (strcmp(fn->name, "__top__") == 0) top_idx = idx;
        /* v1.15.0: try/except functions are interpret-only - the offset
         * table carries the sentinel and the boot leaves jit_entry NULL. */
        if (fn->n_code == 0 || fn->n_code > 8192 || fn_has_try(fn)) {
            if (!fn_has_try(fn)) {
                *fail_fn = fn->name; *fail_why = "function too large for the native backend";
                free(fn_off); free(code.b); free(img.b); return false;
            }
            fn_off[idx] = 0xFFFFFFFFu;
            continue;
        }
        JitCompiler c = {0};
        c.fn = fn; c.fn_idx = idx; c.aot_mode = 1;
        eb_init(&c.code);
        if (!jit_compile_core(&c)) {
            *fail_fn = fn->name; *fail_why = "internal codegen failure";
            eb_free(&c.code); free(fn_off); free(code.b); free(img.b); return false;
        }
        fn_off[idx] = code.n;
        ab_put(&code, c.code.buf, c.code.len);
        /* rebase this function's relocations into the program buffer */
        if (c.n_aot) {
            out->relocs = realloc(out->relocs, (out->n_relocs + c.n_aot) * sizeof(SxlAotReloc));
            for (size_t r = 0; r < c.n_aot; r++) {
                SxlAotReloc rel = c.aot[r];
                rel.patch_off += (uint32_t)fn_off[idx];
                out->relocs[out->n_relocs++] = rel;
            }
        }
        eb_free(&c.code); free(c.patches.items); free(c.pc_off.items); free(c.aot);
        if (strcmp(fn->name, "main") == 0 && entry_idx < 0) entry_idx = idx;
        if (strcmp(fn->name, "__top__") == 0) top_idx = idx;
    }
    /* v1.18.0 fix: the synthetic __top__ wrapper is ALWAYS the entry.
     * The old rule picked `main` when the program defined one, on the
     * assumption that "its own top-level is then empty" - false ever
     * since module imports, classes and typed top-level scalars existed:
     * a binary whose entry was main NEVER executed the top level, so
     * every import/module binding, class definition and mirror store was
     * missing and any def reading one raised "Undefined variable" at
     * runtime (examples/stdlib.sx shapes). The evaluator never auto-calls
     * main either - it runs the top level, and a def named main is just a
     * binding - so the top-level wrapper reproduces that exactly; call
     * main() explicitly in scripts that want it to run. */
    entry_idx = top_idx;
    if (entry_idx < 0) entry_idx = 0;

    /* ---- serialize the program image ---- */
    SxlAotImageHdr ih = { 0x494C5853u /* 'SXLI' */, 4 /* v1.15.0: caps + default params + interpret-only sentinel fns */, g_ir_registry_n, entry_idx };
    ab_put(&img, &ih, sizeof(ih));
    for (int idx = 0; idx < g_ir_registry_n; idx++) {
        IrFunc *fn = g_ir_registry[idx];
        if (!fn) continue;
        ab_str(&img, fn->name);
        ab_u32(&img, (uint32_t)fn->ret_kind);
        ab_i32(&img, fn->n_i64); ab_i32(&img, fn->n_f64); ab_i32(&img, fn->n_obj);
        ab_i32(&img, fn->n_params);
        for (s32 p = 0; p < fn->n_params; p++) ab_u32(&img, (uint32_t)fn->param_kinds[p]);
        ab_i32(&img, fn->n_code);
        ab_put(&img, fn->code, (size_t)fn->n_code * sizeof(IrInstr));
        ab_i32(&img, fn->n_const_i);
        for (s32 k = 0; k < fn->n_const_i; k++) { ab_u64(&img, (uint64_t)fn->const_i_vals[k]); ab_i32(&img, fn->const_i_regs[k]); }
        ab_i32(&img, fn->n_consts);
        for (s32 k = 0; k < fn->n_consts; k++) {
            SxlValue v = fn->consts[k];
            ab_u32(&img, (uint32_t)v.kind);
            if (v.kind == VAL_STRING) { ab_u32(&img, (uint32_t)v.u.obj->str_len); ab_put(&img, v.u.obj->str, v.u.obj->str_len); }
            else if (v.kind == VAL_BOOL) { ab_u32(&img, v.u.b ? 1u : 0u); }
            /* only string/none/bool constants exist in the pool today */
        }
        ab_i32(&img, fn->n_names);
        for (s32 k = 0; k < fn->n_names; k++) ab_str(&img, fn->names[k]);
        ab_i32(&img, fn->n_builtins);
        for (s32 k = 0; k < fn->n_builtins; k++) ab_str(&img, fn->builtins[k].name);
        /* v1.14.0 closures: hidden capture params (name indices) */
        ab_i32(&img, fn->n_caps);
        for (s32 k = 0; k < fn->n_caps; k++) ab_i32(&img, fn->caps_name_idx[k]);
        /* v1.14.0 default parameters */
        for (s32 p = 0; p < fn->n_params; p++) {
            int has = fn->param_has_default ? fn->param_has_default[p] : 0;
            ab_u32(&img, (uint32_t)has);
            if (has) {
                SxlValue dv = fn->param_defaults[p];
                ab_u32(&img, (uint32_t)dv.kind);
                if (dv.kind == VAL_INT) ab_u64(&img, (uint64_t)dv.u.i);
                else if (dv.kind == VAL_FLOAT) ab_put(&img, &dv.u.f, sizeof(f64));
                else if (dv.kind == VAL_STRING) { ab_u32(&img, (uint32_t)dv.u.obj->str_len); ab_put(&img, dv.u.obj->str, dv.u.obj->str_len); }
                else if (dv.kind == VAL_BOOL) ab_u32(&img, dv.u.b ? 1u : 0u);
            }
        }
    }

    /* DEBUG (temporary): per-fn code sizes + offsets */
    if (getenv("SXL_AOT_VERBOSE")) {
        fprintf(stderr, "[aot-emit] registry_n=%d\n", g_ir_registry_n);
        for (int idx = 0; idx < g_ir_registry_n; idx++) {
            IrFunc *fn = g_ir_registry[idx];
            fprintf(stderr, "[aot-emit]   fn[%d] %s n_code=%d off=%zu\n",
                    idx, fn ? fn->name : "?", fn ? fn->n_code : -1, fn_off[idx]);
            if (fn && getenv("SXL_AOT_IRDump"))
                for (int q = 0; q < fn->n_code; q++)
                    fprintf(stderr, "[ir] pc=%d op=%d k=%d a=%d b=%d c=%d imm=%ld\n",
                            q, fn->code[q].op, fn->code[q].k, fn->code[q].a,
                            fn->code[q].b, fn->code[q].c, (long)fn->code[q].imm);
        }
    }
    /* relocation records, then function entry offsets - the boot reads
     * them straight from the image stream (Rd) */
    ab_u32(&img, (uint32_t)out->n_relocs);
    for (size_t ri = 0; ri < out->n_relocs; ri++) ab_put(&img, &out->relocs[ri], sizeof(SxlAotReloc));
    ab_i32(&img, g_ir_registry_n);
    for (int idx = 0; idx < g_ir_registry_n; idx++) ab_u32(&img, (uint32_t)fn_off[idx]);

    out->code = code.b; out->code_len = code.n;
    out->image = img.b; out->image_len = img.n;
    out->entry_idx = entry_idx;
    if (getenv("SXL_AOT_CODEDump")) {
        FILE *df = fopen("/tmp/sxls/aot_code.bin", "wb");
        if (df) { fwrite(code.b, 1, code.n, df); fclose(df); }
    }
    free(fn_off);
    return true;
}
