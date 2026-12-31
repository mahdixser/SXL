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

extern IrFunc **g_ir_registry;
extern int      g_ir_registry_n;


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

enum {
    RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7,
    R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15,
};

static void rex(EmitBuf *e, bool w, bool r, bool x, bool b) {
    eb_byte(e, 0x40 | (w?8:0) | (r?4:0) | (x?2:0) | (b?1:0));
}
static void modrm(EmitBuf *e, uint8_t mod, uint8_t reg, uint8_t rm) {
    eb_byte(e, (mod << 6) | ((reg & 7) << 3) | (rm & 7));
}
static void sib(EmitBuf *e, uint8_t scale, uint8_t index, uint8_t base) {
    eb_byte(e, (scale << 6) | ((index & 7) << 3) | (base & 7));
}

static void ld_i64(EmitBuf *e, int dst, int idx) {
    rex(e, true, dst >= 8, false, true);
    eb_byte(e, 0x8B);
    modrm(e, 2, dst, 4);
    sib(e, 3, 4, R13);
    eb_dword(e, (uint32_t)(idx * 8));
}
static void st_i64(EmitBuf *e, int idx, int src) {
    rex(e, true, src >= 8, false, true);
    eb_byte(e, 0x89);
    modrm(e, 2, src, 4);
    sib(e, 3, 4, R13);
    eb_dword(e, (uint32_t)(idx * 8));
}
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

static void mov_imm64(EmitBuf *e, int dst, uint64_t imm) {
    rex(e, true, false, false, dst >= 8);
    eb_byte(e, 0xB8 + (dst & 7));
    eb_qword(e, imm);
}
static void mov_imm64_or32(EmitBuf *e, int dst, uint64_t imm) {
    if ((int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX) {
        rex(e, true, false, false, dst >= 8);
        eb_byte(e, 0xC7);
        modrm(e, 3, 0, dst & 7);
        eb_dword(e, (uint32_t)(int64_t)imm);
    } else {
        mov_imm64(e, dst, imm);
    }
}
static void mov_imm32(EmitBuf *e, int dst, uint32_t imm) {
    if (dst >= 8) { rex(e, false, false, false, true); }
    eb_byte(e, 0xB8 + (dst & 7));
    eb_dword(e, imm);
}

static void mov_rr(EmitBuf *e, int dst, int src) {
    if (dst == src) return;
    rex(e, true, src >= 8, false, dst >= 8);
    eb_byte(e, 0x89);
    modrm(e, 3, src & 7, dst & 7);
}

static void vec_movq_to_xmm(EmitBuf *e, int dst_xmm, int src_gpr) {
    eb_byte(e, 0x66);
    rex(e, true, dst_xmm >= 8, false, src_gpr >= 8);
    eb_byte(e, 0x0F); eb_byte(e, 0x6E);
    modrm(e, 3, dst_xmm, src_gpr);
}
static void vec_punpcklqdq(EmitBuf *e, int dst, int src) {
    eb_byte(e, 0x66);
    if ((dst | src) & 8) rex(e, false, dst >= 8, false, src >= 8);
    eb_byte(e, 0x0F); eb_byte(e, 0x6C);
    modrm(e, 3, dst, src);
}
static void vec_movdqu_load(EmitBuf *e, int dst_xmm, int base, int index) {
    eb_byte(e, 0xF3);
    rex(e, false, dst_xmm >= 8, index >= 8, base >= 8);
    eb_byte(e, 0x0F); eb_byte(e, 0x6F);
    modrm(e, 2, dst_xmm, 4);
    sib(e, 3, index, base);
    eb_dword(e, 0);
}
static void vec_paddq(EmitBuf *e, int dst, int src) {
    eb_byte(e, 0x66);
    rex(e, false, dst >= 8, false, src >= 8);
    eb_byte(e, 0x0F); eb_byte(e, 0xD4);
    modrm(e, 3, dst, src);
}

static void ld_stack(EmitBuf *e, int dst, int off) {
    rex(e, true, dst >= 8, false, false);
    eb_byte(e, 0x8B);
    modrm(e, 1, dst & 7, 4);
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


static void emit_prologue(EmitBuf *e) {
    eb_byte(e, 0x55);
    eb_byte(e, 0x53);
    rex(e, false, false, false, true); eb_byte(e, 0x54);
    rex(e, false, false, false, true); eb_byte(e, 0x55);
    rex(e, false, false, false, true); eb_byte(e, 0x56);
    rex(e, false, false, false, true); eb_byte(e, 0x57);
    mov_rr(e, R12, RDI);
    mov_rr(e, RBX, RSI);
    rex(e, true, true, false, false); eb_byte(e, 0x8B); modrm(e, 0, R13 & 7, RDI);
    rex(e, true, true, false, false); eb_byte(e, 0x8B);
    modrm(e, 1, R14 & 7, RDI); eb_byte(e, 8);
    rex(e, true, true, false, false); eb_byte(e, 0x8B);
    modrm(e, 1, R15 & 7, RDI); eb_byte(e, 16);
}

static void emit_epilogue(EmitBuf *e) {
    rex(e, false, false, false, true); eb_byte(e, 0x5F);
    rex(e, false, false, false, true); eb_byte(e, 0x5E);
    rex(e, false, false, false, true); eb_byte(e, 0x5D);
    rex(e, false, false, false, true); eb_byte(e, 0x5C);
    eb_byte(e, 0x5B);
    eb_byte(e, 0x5D);
    eb_byte(e, 0xC3);
}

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

typedef struct { int32_t pc; size_t off; } PcOff;
typedef struct { PcOff *items; size_t count, cap; } PcOffMap;
typedef struct { size_t site, resume; } OvfSite;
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


#define GPR_POOL_MAX 10
static const int gpr_pool[GPR_POOL_MAX] = {
    RBX, RBP, R15,
    RSI, RDI, R8, R9, R10, R11,
    R14,
};
#define GPR_N_CALLEE 3
#define GPR_N_CALLER 6

#define XMM_POOL_MAX 10
static const int xmm_pool[XMM_POOL_MAX] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };

typedef struct {
    s32 vreg;
    bool dirty;
    s32 gen;
} PhysReg;

typedef struct {
    s32 *loc_i, *loc_f;
    PhysReg gpr[GPR_POOL_MAX];
    PhysReg xmm[XMM_POOL_MAX];
    s32 n_gpr, n_xmm;
    s32 fork_gen, region_gen;
    bool n_f64_zero;
} RegAlloc;


typedef struct {
    s32 start, end;
} Interval;


typedef struct {
    EmitBuf code;
    PcOffMap pc_off;
    PatchList patches;
    OvfSite *ovf; size_t n_ovf, cap_ovf;
    IrFunc *fn;
    bool failed;
    RegAlloc *ra;
    s32 *end_i, *end_f;
    u8  *is_join;
    u8  *is_target;
    s32  cur_pc;
    int   aot_mode;
    s32   fn_idx;
    SxlAotReloc *aot; size_t n_aot, cap_aot;
} JitCompiler;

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

int sxl_jit_step(SxlVmFrame *f, IrFunc *fn, SxlScope *globals, bool *ok, SxlLoc *loc, int pc);
void sxl_jit_ovf_mark(void);
void sxl_rt_flat_kill(SxlObject *o);
int sxl_jit_op(SxlVmFrame *f, IrInstr *in, IrFunc *fn, SxlScope *globals, SxlLoc *loc, bool *ok);
int sxl_jit_call_user(SxlVmFrame *f, int dst, IrFunc *callee, int argbase, int argc, SxlScope *globals, SxlLoc *loc, bool *ok);
void sxl_jit_mov_obj(SxlVmFrame *f, int dst, int src);
void sxl_jit_ldc_obj(SxlVmFrame *f, IrFunc *fn, int dst, int ci);
void sxl_jit_box_reg(SxlVmFrame *f, int dst, int src, int kind);
SxlValue sxl_jit_box_i(s64 v);
SxlValue sxl_jit_box_f(f64 v);
SxlValue sxl_jit_box_none(void);
SxlValue sxl_jit_ret_obj(SxlVmFrame *f, int src);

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
        case SXH_FLAT_KILL: return (void *)(uintptr_t)sxl_rt_flat_kill;
    }
    return NULL;
}

static void emit_jmp_rel32(JitCompiler *c, uint8_t opc1, uint8_t opc2, int32_t target_pc) {
    if (opc1) eb_byte(&c->code, opc1);
    if (opc2) eb_byte(&c->code, opc2);
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    pl_add(&c->patches, patch, target_pc);
}

static void emit_call_addr(EmitBuf *e, uint64_t addr) {
    rex(e, true, false, false, false); eb_byte(e, 0x83);
    modrm(e, 3, 5, RSP); eb_byte(e, 8);
    mov_imm64(e, RAX, addr);
    rex(e, true, false, false, false); eb_byte(e, 0xFF);
    modrm(e, 3, 2, RAX);
    rex(e, true, false, false, false); eb_byte(e, 0x83);
    modrm(e, 3, 0, RSP); eb_byte(e, 8);
}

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
    if (c->aot_mode) aot_add(c, pos + 2, kind, a, b);
}
static void ld_frame(EmitBuf *e, int dst, uint32_t disp) {
    rex(e, true, dst >= 8, false, true);
    eb_byte(e, 0x8B);
    modrm(e, 2, dst, 4);
    sib(e, 0, 4, R12);
    eb_dword(e, disp);
}

static void emit_call_ptr(JitCompiler *c, int kind, int32_t a, int64_t b) {
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 8);
    emit_ptr(c, RAX, kind, a, b);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xFF);
    modrm(&c->code, 3, 2, RAX);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 0, RSP); eb_byte(&c->code, 8);
}

extern int sxl_jit_step(SxlVmFrame *f, IrFunc *fn, SxlScope *globals,
                        bool *ok, SxlLoc *loc, int pc);

static void emit_fallback(JitCompiler *c, int pc) {
    ra_sync_at_fork(c);
    mov_rr(&c->code, RDI, R12);
    emit_ptr(c, RSI, PREF_FN, c->fn_idx, 0);
    ld_frame(&c->code, RDX, 40);
    ld_frame(&c->code, RCX, 32);
    ld_frame(&c->code, R8, 24);
    mov_imm32(&c->code, R9, (uint32_t)pc);
    emit_call_ptr(c, PREF_HELPER, SXH_STEP, 0);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    pl_add_abs(&c->patches, patch, 0);
}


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
    ld_f64_l(c, 0, reg_idx);
    emit_call_ptr(c, PREF_HELPER, SXH_BOX_F, 0);
    emit_epilogue(&c->code);
}
static void emit_ret_obj(JitCompiler *c, int reg_idx) {
    mov_rr(&c->code, RDI, R12);
    mov_imm32(&c->code, RSI, (uint32_t)reg_idx);
    emit_call_ptr(c, PREF_HELPER, SXH_RET_OBJ, 0);
    emit_epilogue(&c->code);
}
static void emit_ret_none(JitCompiler *c) {
    emit_call_ptr(c, PREF_HELPER, SXH_BOX_NONE, 0);
    emit_epilogue(&c->code);
}

static void emit_icmp(JitCompiler *c, uint8_t setcc, IrInstr *in) {
    RegAlloc *ra = c->ra;
    if (ra) ra_ensure_i(c, in->a, false);
    s32 sb = ra ? ra->loc_i[in->b] : 0, sc = ra ? ra->loc_i[in->c] : 0;
    int db = sb ? gpr_pool[sb - 1] : -1, dc = sc ? gpr_pool[sc - 1] : -1;
    if (db >= 0 && dc >= 0) {
        rex(&c->code, true, dc >= 8, false, db >= 8);
        eb_byte(&c->code, 0x39); modrm(&c->code, 3, dc & 7, db & 7);
    } else if (db >= 0) {
        rex(&c->code, true, db >= 8, false, true);
        eb_byte(&c->code, 0x3B); modrm(&c->code, 2, db & 7, 4);
        sib(&c->code, 3, 4, R13);
        eb_dword(&c->code, (uint32_t)(in->c * 8));
    } else if (dc >= 0) {
        rex(&c->code, true, dc >= 8, false, true);
        eb_byte(&c->code, 0x39); modrm(&c->code, 2, dc & 7, 4);
        sib(&c->code, 3, 4, R13);
        eb_dword(&c->code, (uint32_t)(in->b * 8));
    } else {
        ld_i64(&c->code, RAX, in->b);
        ld_i64(&c->code, RCX, in->c);
        rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x39); modrm(&c->code, 3, RCX, RAX);
    }
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x90 | (setcc & 0xf)); modrm(&c->code, 3, 0, RAX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX);
    st_i64_l(c, in->a, RAX);
}

static const uint8_t rm_form[6] = { 0x01, 0x29, 0, 0x21, 0x09, 0x31 };
static const uint8_t reg_form[6] = { 0x03, 0x2B, 0, 0x23, 0x0B, 0x33 };

void sxl_jit_ovf_mark(void) {
    static long long g_ovf_marks = 0;
    if (getenv("SXL_OVF_TRACE")) fprintf(stderr, "[ovf] mark #%lld\n", ++g_ovf_marks);
    sxl_deopt_request();
}

static void jit_ovf_site2(JitCompiler *c, unsigned char cc) {
    if (getenv("SXL_NO_OVF_STUBS")) return;
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, cc);
    size_t site = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    if (c->n_ovf >= c->cap_ovf) {
        c->cap_ovf = c->cap_ovf ? c->cap_ovf * 2 : 16;
        c->ovf = realloc(c->ovf, c->cap_ovf * sizeof(*c->ovf));
    }
    c->ovf[c->n_ovf++] = (OvfSite){ site, eb_pos(&c->code) };
}

static void jit_emit_ovf_stubs(JitCompiler *c, size_t err_off) {
    for (size_t k = 0; k < c->n_ovf; k++) {
        size_t stub = c->code.len;
        int32_t rel = (int32_t)(stub - (c->ovf[k].site + 4));
        memcpy(c->code.buf + c->ovf[k].site, &rel, 4);
        emit_call_ptr(c, PREF_HELPER, SXH_OVF, 0);
        eb_byte(&c->code, 0xE9);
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
        rex(e, true, src_reg >= 8, false, dst >= 8);
        eb_byte(e, rm_form[op]);
        modrm(e, 3, src_reg & 7, dst & 7);
    } else {
        rex(e, true, dst >= 8, false, true);
        eb_byte(e, reg_form[op]);
        modrm(e, 2, dst & 7, 4);
        sib(e, 3, 4, R13);
        eb_dword(e, (uint32_t)(src_vreg * 8));
    }
}

static void emit_iop_form(JitCompiler *c, ArithOp op, int dst, int src_reg, int src_vreg) {
    emit_iop_form_inner(c, op, dst, src_reg, src_vreg);
    if (op == AI_ADD || op == AI_SUB || op == AI_MUL) jit_ovf_site2(c, 0x80);
}

static void emit_iarith(JitCompiler *c, ArithOp op, IrInstr *in) {
    RegAlloc *ra = c->ra;
    bool acc = (in->a == in->b) || (in->a == in->c && op != AI_SUB);
    if (ra) ra_ensure_i(c, in->a, acc);
    s32 sa = ra ? ra->loc_i[in->a] : 0, sb = ra ? ra->loc_i[in->b] : 0, sc = ra ? ra->loc_i[in->c] : 0;
    int da = sa ? gpr_pool[sa - 1] : -1, db = sb ? gpr_pool[sb - 1] : -1, dc = sc ? gpr_pool[sc - 1] : -1;
    bool comm = (op != AI_SUB);
    if (da >= 0) {
        if (da == db) emit_iop_form(c, op, da, dc, in->c);
        else if (comm && da == dc) emit_iop_form(c, op, da, db, in->b);
        else {
            if (db >= 0) mov_rr(&c->code, da, db);
            else ld_i64(&c->code, da, in->b);
            emit_iop_form(c, op, da, dc, in->c);
        }
        c->ra->gpr[sa - 1].dirty = true;
        return;
    }
    ld_i64_l(c, RAX, in->b);
    if (sc) {
        emit_iop_form(c, op, RAX, dc, -1);
    } else {
        ld_i64_l(c, RCX, in->c);
        emit_iop_form(c, op, RAX, RCX, -1);
    }
    st_i64(&c->code, in->a, RAX);
}

static void emit_farith(JitCompiler *c, uint8_t op, IrInstr *in) {
    ld_f64_l(c, 0, in->b); ld_f64_l(c, 1, in->c);
    eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, op);
    modrm(&c->code, 3, 0, 1);
    st_f64(&c->code, in->a, 0);
}

static void emit_fcmp(JitCompiler *c, bool reversed, uint8_t setcc, IrInstr *in) {
    if (reversed) {
        ld_f64_l(c, 1, in->c);
        ld_f64_l(c, 0, in->b);
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
        modrm(&c->code, 3, 1, 0);
    } else {
        ld_f64_l(c, 0, in->b);
        ld_f64_l(c, 1, in->c);
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
        modrm(&c->code, 3, 0, 1);
    }
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, setcc);
    modrm(&c->code, 3, 0, RAX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX);
    st_i64(&c->code, in->a, RAX);
}

static void emit_feq(JitCompiler *c, bool eq, IrInstr *in) {
    ld_f64_l(c, 0, in->b);
    ld_f64_l(c, 1, in->c);
    eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
    modrm(&c->code, 3, 0, 1);
    if (eq) {
        eb_byte(&c->code, 0x7A); eb_byte(&c->code, 0x05);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x94); modrm(&c->code, 3, 0, RAX);
        eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x02);
        eb_byte(&c->code, 0x31); eb_byte(&c->code, 0xC0);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX);
    } else {
        eb_byte(&c->code, 0x7A); eb_byte(&c->code, 0x05);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x95); modrm(&c->code, 3, 0, RAX);
        eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x02);
        eb_byte(&c->code, 0xB0); eb_byte(&c->code, 0x01);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xB6); modrm(&c->code, 3, 0, RAX);
    }
    st_i64(&c->code, in->a, RAX);
}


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

SxlValue sxl_jit_ret_obj(SxlVmFrame *f, int src) {
    SxlValue r = f->ro[src];
    f->ro[src].kind = VAL_NONE;
    return r;
}

int sxl_jit_call_user(SxlVmFrame *f, int dst, IrFunc *callee, int argbase,
                      int argc, SxlScope *globals, SxlLoc *loc, bool *ok) {
    bool cok = true;
    SxlValue r = sxl_vm_call(callee, &f->ro[argbase], argc, globals, *loc, &cok);
    if (!cok) { *ok = false; sxl_rt_release(r); return -1; }
    sxl_rt_release(f->ro[dst]);
    f->ro[dst] = r;
    return 0;
}

static void emit_call_user(JitCompiler *c, IrInstr *in, int pc) {
    ra_before_call(c);
    IrFunc *callee = (in->b >= 0 && in->b < g_ir_registry_n)
                     ? g_ir_registry[in->b] : NULL;
    if (!callee) { emit_fallback(c, pc); return; }
    mov_rr(&c->code, RDI, R12);
    mov_imm32(&c->code, RSI, (uint32_t)in->a);
    emit_ptr(c, RDX, PREF_FUNC, in->b, 0);
    mov_imm32(&c->code, RCX, (uint32_t)(int32_t)in->imm);
    mov_imm32(&c->code, R8, (uint32_t)in->c);
    ld_frame(&c->code, R9, 40);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 24);
    ld_frame(&c->code, RAX, 24);
    st_stack(&c->code, 0, RAX);
    ld_frame(&c->code, RAX, 32);
    st_stack(&c->code, 8, RAX);
    emit_ptr(c, RAX, PREF_HELPER, SXH_CALL_USER, 0);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xFF);
    modrm(&c->code, 3, 2, RAX);
    rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x83);
    modrm(&c->code, 3, 0, RSP); eb_byte(&c->code, 24);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    pl_add_abs(&c->patches, patch, 0);
}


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

static void jit_set_obj(SxlVmFrame *f, int i, SxlValue v) {
    sxl_rt_release(f->ro[i]);
    f->ro[i] = v;
}

extern SxlEnv *sxl_vm_builtin_env(SxlScope *globals);
extern IrFunc *sxl_vm_registry_lookup(const char *name);

int sxl_jit_op(SxlVmFrame *f, IrInstr *in, IrFunc *fn, SxlScope *globals,
               SxlLoc *loc, bool *ok) {
    switch (in->op) {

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
            callee_v = sxl_rt_retain(callee_v);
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
        return sxl_jit_step(f, fn, globals, ok, loc, (int)(in - fn->code));
    }
}

static void emit_op_helper(JitCompiler *c, IrInstr *in);

static uint32_t ro_disp(JitCompiler *c, size_t off) {
    return (uint32_t)((size_t)(c->fn->n_i64 ? c->fn->n_i64 : 1) * sizeof(s64)
                    + (size_t)(c->fn->n_f64 ? c->fn->n_f64 : 1) * sizeof(f64)
                    + off);
}
static void emit_get_list(JitCompiler *c, IrInstr *in, uint32_t elkind, bool is_f64) {
    { static const int scr[] = { RAX, RCX, RDX, R10, R11 }; ra_kill_scratch(c, scr, 5); }
    size_t sk[6]; int n_sk = 0;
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
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    ld_i64_l(c, RCX, in->c);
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
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    size_t jflat = 0, jover_flat = 0, boxed_pos = 0;
    if (!is_f64) {
        rex(&c->code, true, false, false, true);
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, RDX, 4);
        sib(&c->code, 0, 4, R11);
        eb_dword(&c->code, (uint32_t)offsetof(SxlObject, flat));
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x85);
        modrm(&c->code, 3, RDX, RDX);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
        jflat = eb_pos(&c->code); eb_dword(&c->code, 0);
        rex(&c->code, true, true, false, false);
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, R11, 4);
        sib(&c->code, 3, RCX, RDX);
        eb_dword(&c->code, 0);
        st_i64(&c->code, in->a, R11);
        eb_byte(&c->code, 0xE9);
        jover_flat = eb_pos(&c->code); eb_dword(&c->code, 0);
        boxed_pos = eb_pos(&c->code);
    }
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list));
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0xD1); modrm(&c->code, 3, 4, RCX);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, 0);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, elkind);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    rex(&c->code, true, true, false, false);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u));
    if (!is_f64) {
        st_i64(&c->code, in->a, R11);
    } else {
        eb_byte(&c->code, 0x66); rex(&c->code, true, false, false, true);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x6E);
        modrm(&c->code, 3, 0, R11);
        st_f64(&c->code, in->a, 0);
    }
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code);
    eb_dword(&c->code, 0);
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

static void emit_list_hdr(JitCompiler *c, IrInstr *in) {
    ra_flush_dirty(c);
    { static const int scr[] = { RAX, RCX, RDX, R10, R11 }; ra_kill_scratch(c, scr, 5); }
    size_t sk[2]; int n_sk = 0;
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
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list_count));
    st_i64_l(c, in->a, RAX);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, flat));
    st_i64_l(c, in->c, RDX);
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_op_helper(c, in);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jover, end_pos);
}

static void emit_get_list_ic(JitCompiler *c, IrInstr *in) {
    ra_flush_dirty(c);
    { static const int scr[] = { RAX, RCX, RDX, R10, R11 }; ra_kill_scratch(c, scr, 5); }
    s32 flat_v = (s32)(in->imm >> 32), cnt_v = (s32)(in->imm & 0xffffffffLL);
    ld_i64_l(c, RDX, flat_v);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RDX, RDX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
    size_t jflat = eb_pos(&c->code); eb_dword(&c->code, 0);
    ld_i64_l(c, RCX, in->c);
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
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x3B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, (uint32_t)(cnt_v * 8));
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
    size_t jbad = eb_pos(&c->code); eb_dword(&c->code, 0);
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

static void emit_get_list_obj(JitCompiler *c, IrInstr *in) {
    { static const int scr[] = { RAX, RCX, RDX, RDI, R8, R9, R10, R11 }; ra_kill_scratch(c, scr, 8); }
    size_t sk[8]; int n_sk = 0;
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
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    ld_i64_l(c, RCX, in->c);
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
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list));
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0xD1); modrm(&c->code, 3, 4, RCX);
    rex(&c->code, false, true, false, false);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R8 & 7, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, 0);
    rex(&c->code, true, true, false, false);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R9 & 7, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u));
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R8 & 7); eb_dword(&c->code, (uint32_t)VAL_STRING);
    eb_byte(&c->code, 0x7C); eb_byte(&c->code, 0x09);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0x39); eb_byte(&c->code, 0xFF);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x03);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0xFF); eb_byte(&c->code, 0x01);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x51);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x50);
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_STRING);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8C);
    size_t jrel = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0xFF); modrm(&c->code, 0, 1, RCX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    size_t jne_p = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, RDI, RCX);
    emit_call_ptr(c, PREF_HELPER, SXH_REL_ZERO, 0);
    size_t pop_pos = eb_pos(&c->code);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x58);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x59);
    { pl_add_abs(&c->patches, jrel, pop_pos); pl_add_abs(&c->patches, jne_p, pop_pos); }
    rex(&c->code, false, true, false, true);
    eb_byte(&c->code, 0x89);
    modrm(&c->code, 2, R8 & 7, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x89);
    modrm(&c->code, 2, R9 & 7, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_op_helper(c, in);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jover, end_pos);
}


static void emit_release_dst(JitCompiler *c, int a) {
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)a * sizeof(SxlValue)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_STRING);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8C);
    size_t jrel = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0xFF); modrm(&c->code, 0, 1, RCX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    size_t jne_p = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, RDI, RCX);
    emit_call_ptr(c, PREF_HELPER, SXH_REL_ZERO, 0);
    size_t join = eb_pos(&c->code);
    pl_add_abs(&c->patches, jrel, join);
    pl_add_abs(&c->patches, jne_p, join);
}

static void emit_bin_dyn(JitCompiler *c, IrInstr *in) {
    { static const int scr[] = { RAX, RCX, RDX, RDI, R8, R9, R10, R11 }; ra_kill_scratch(c, scr, 8); }
    size_t sk[8]; int n_sk = 0;
    if (in->imm > BIN_DIV) { emit_fallback(c, in - c->fn->code); return; }
    bool is_div = (in->imm == BIN_DIV);

    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue)));
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue)));

    size_t jfchk[2]; int n_jfchk = 0;
    if (!is_div) {
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_INT);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
        { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); jfchk[n_jfchk++] = p; }
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_INT);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
        { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); jfchk[n_jfchk++] = p; }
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
        if (in->imm == BIN_ADD) {
            rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x01); modrm(&c->code, 3, RCX & 7, RAX & 7);
        } else if (in->imm == BIN_SUB) {
            rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x29); modrm(&c->code, 3, RCX & 7, RAX & 7);
        } else {
            rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xAF); modrm(&c->code, 3, RAX & 7, RCX & 7);
        }
        jit_ovf_site2(c, 0x80);
        eb_byte(&c->code, 0x50); eb_byte(&c->code, 0x50);
        emit_release_dst(c, in->a);
        eb_byte(&c->code, 0x58); eb_byte(&c->code, 0x58);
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
        eb_byte(&c->code, 0xE9);
        size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p;
    }

    size_t fchk = eb_pos(&c->code);
    for (int i = 0; i < n_jfchk; i++) pl_add_abs(&c->patches, jfchk[i], fchk);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_INT);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x06);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_FLOAT);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_INT);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x06);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_FLOAT);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_FLOAT);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x0C);
    eb_byte(&c->code, 0xF2);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A);
    modrm(&c->code, 2, 0, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    eb_byte(&c->code, 0xEB); eb_byte(&c->code, 0x0A);
    eb_byte(&c->code, 0xF2);
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x10);
    modrm(&c->code, 2, 0, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->b * sizeof(SxlValue) + offsetof(SxlValue, u)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RDX); eb_dword(&c->code, (uint32_t)VAL_FLOAT);
    eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x0C);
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
    if (is_div) {
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0xEF);
        modrm(&c->code, 3, 2, 2);
        eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2E);
        modrm(&c->code, 3, 2, 1);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
        { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    }
    {
        static const uint8_t flop[4] = { 0x58, 0x5C, 0x59, 0x5E };
        eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F);
        eb_byte(&c->code, flop[(int)in->imm]);
        modrm(&c->code, 3, 0, 1);
    }
    eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xEC); eb_byte(&c->code, 0x10);
    eb_byte(&c->code, 0xF2);
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x11);
    modrm(&c->code, 0, 0, 4);
    sib(&c->code, 0, 4, RSP);
    emit_release_dst(c, in->a);
    eb_byte(&c->code, 0xF2);
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x10);
    modrm(&c->code, 0, 0, 4);
    sib(&c->code, 0, 4, RSP);
    eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xC4); eb_byte(&c->code, 0x10);
    mov_imm32(&c->code, RDX, (uint32_t)VAL_FLOAT);
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x89);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
    eb_byte(&c->code, 0x66);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x7E);
    modrm(&c->code, 3, 0, RDX & 7);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x89);
    modrm(&c->code, 2, RDX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
    eb_byte(&c->code, 0xE9);
    size_t jf_end = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_fallback(c, in - c->fn->code);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jf_end, end_pos);
}

static void emit_set_list(JitCompiler *c, IrInstr *in) {
    { static const int scr[] = { RAX, RCX, RDX, RDI, R8, R9, R10, R11 }; ra_kill_scratch(c, scr, 8); }
    bool is_obj = (in->op == OP_SET_LIST_O);
    size_t sk[8]; int n_sk = 0;
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue)));
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_LIST);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
    size_t jok = eb_pos(&c->code); eb_dword(&c->code, 0);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, RCX); eb_dword(&c->code, (uint32_t)VAL_TUPLE);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    { size_t ok_pos = eb_pos(&c->code); pl_add_abs(&c->patches, jok, ok_pos); }
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R11, 4);
    sib(&c->code, 0, 4, R13);
    eb_dword(&c->code, ro_disp(c, (size_t)in->a * sizeof(SxlValue) + offsetof(SxlValue, u)));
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
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
    { size_t p = eb_pos(&c->code); eb_dword(&c->code, 0); sk[n_sk++] = p; }
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, list));
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0xD1); modrm(&c->code, 3, 4, RCX);
    rex(&c->code, false, true, false, false);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R8 & 7, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, 0);
    if (in->op == OP_SET_LIST_I) {
        ld_i64_l(c, RDX, in->c);
    } else if (in->op == OP_SET_LIST_F) {
        ld_f64_l(c, 0, in->c);
        eb_byte(&c->code, 0x66);
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x7E);
        modrm(&c->code, 3, 0, RDX & 7);
    } else {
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
        rex(&c->code, false, true, false, false);
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R10 & 7); eb_dword(&c->code, (uint32_t)VAL_STRING);
        eb_byte(&c->code, 0x7C); eb_byte(&c->code, 0x09);
        eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0x39); eb_byte(&c->code, 0xFF);
        eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x03);
        eb_byte(&c->code, 0x41); eb_byte(&c->code, 0xFF); eb_byte(&c->code, 0x01);
    }
    eb_byte(&c->code, 0x50);
    eb_byte(&c->code, 0x51);
    eb_byte(&c->code, 0x52);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x50);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x53);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x51);
    rex(&c->code, false, false, false, true);
    eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R8 & 7); eb_dword(&c->code, (uint32_t)VAL_STRING);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8C);
    size_t jrel = eb_pos(&c->code); eb_dword(&c->code, 0);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RCX, 4);
    sib(&c->code, 3, RCX, RAX);
    eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u));
    rex(&c->code, false, false, false, false);
    eb_byte(&c->code, 0xFF); modrm(&c->code, 0, 1, RCX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
    size_t jne_p = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, RDI, RCX);
    emit_call_ptr(c, PREF_HELPER, SXH_REL_ZERO, 0);
    size_t join = eb_pos(&c->code);
    pl_add_abs(&c->patches, jrel, join); pl_add_abs(&c->patches, jne_p, join);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x59);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x5B);
    eb_byte(&c->code, 0x41); eb_byte(&c->code, 0x58);
    eb_byte(&c->code, 0x5A);
    eb_byte(&c->code, 0x59);
    eb_byte(&c->code, 0x58);
    if (is_obj) {
        rex(&c->code, false, true, false, true);
        eb_byte(&c->code, 0x8B);
        modrm(&c->code, 2, R8 & 7, 4);
        sib(&c->code, 0, 4, R13);
        eb_dword(&c->code, ro_disp(c, (size_t)in->c * sizeof(SxlValue)));
        rex(&c->code, false, true, false, false);
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, R8 & 7, 4);
        sib(&c->code, 3, RCX, RAX);
        eb_dword(&c->code, 0);
        rex(&c->code, true, true, false, false);
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, R9 & 7, 4);
        sib(&c->code, 3, RCX, RAX);
        eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u));
    } else {
        eb_byte(&c->code, 0xC7);
        modrm(&c->code, 2, 0, 4);
        sib(&c->code, 3, RCX, RAX);
        eb_dword(&c->code, 0);
        eb_dword(&c->code, (uint32_t)(in->op == OP_SET_LIST_I ? VAL_INT : VAL_FLOAT));
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x89);
        modrm(&c->code, 2, RDX, 4);
        sib(&c->code, 3, RCX, RAX);
        eb_dword(&c->code, (uint32_t)offsetof(SxlValue, u));
    }
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, RAX, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, flat));
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
    size_t jflatnull = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t upd_jmp[2]; int n_upd = 0;
    size_t kill_jmp[2]; int n_kill = 0;
    if (in->op == OP_SET_LIST_F) {
        eb_byte(&c->code, 0xE9);
        kill_jmp[n_kill++] = eb_pos(&c->code); eb_dword(&c->code, 0);
    } else if (is_obj) {
        rex(&c->code, false, false, false, true);
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R8 & 7); eb_dword(&c->code, (uint32_t)VAL_INT);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
        upd_jmp[n_upd++] = eb_pos(&c->code); eb_dword(&c->code, 0);
        eb_byte(&c->code, 0x81); modrm(&c->code, 3, 7, R8 & 7); eb_dword(&c->code, (uint32_t)VAL_BOOL);
        eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
        upd_jmp[n_upd++] = eb_pos(&c->code); eb_dword(&c->code, 0);
        eb_byte(&c->code, 0xE9);
        kill_jmp[n_kill++] = eb_pos(&c->code); eb_dword(&c->code, 0);
    }
    size_t upd_pos = eb_pos(&c->code);
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x8B);
    modrm(&c->code, 2, R10 & 7, 4);
    sib(&c->code, 0, 4, R11);
    eb_dword(&c->code, (uint32_t)offsetof(SxlObject, flat_cap));
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x01); modrm(&c->code, 3, R10 & 7, R10 & 7);
    rex(&c->code, true, true, false, false);
    eb_byte(&c->code, 0x39); modrm(&c->code, 3, R10 & 7, RCX & 7);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
    kill_jmp[n_kill++] = eb_pos(&c->code); eb_dword(&c->code, 0);
    if (is_obj) {
        rex(&c->code, true, true, false, false);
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
    eb_byte(&c->code, 0xE9);
    size_t jdone = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t kill_pos = eb_pos(&c->code);
    mov_rr(&c->code, RDI, R11);
    emit_call_ptr(c, PREF_HELPER, SXH_FLAT_KILL, 0);
    size_t end_of_fast = eb_pos(&c->code);
    for (int i = 0; i < n_upd; i++) pl_add_abs(&c->patches, upd_jmp[i], upd_pos);
    for (int i = 0; i < n_kill; i++) pl_add_abs(&c->patches, kill_jmp[i], kill_pos);
    pl_add_abs(&c->patches, jdone, end_of_fast);
    pl_add_abs(&c->patches, jflatnull, end_of_fast);
    eb_byte(&c->code, 0xE9);
    size_t jover = eb_pos(&c->code); eb_dword(&c->code, 0);
    size_t fb_pos = eb_pos(&c->code);
    emit_op_helper(c, in);
    size_t end_pos = eb_pos(&c->code);
    for (int i = 0; i < n_sk; i++) pl_add_abs(&c->patches, sk[i], fb_pos);
    pl_add_abs(&c->patches, jover, end_pos);
}

static void emit_op_helper(JitCompiler *c, IrInstr *in) {
    ra_sync_at_fork(c);
    mov_rr(&c->code, RDI, R12);
    emit_ptr(c, RSI, PREF_INSTR, c->fn_idx, in - c->fn->code);
    emit_ptr(c, RDX, PREF_FN, c->fn_idx, 0);
    ld_frame(&c->code, RCX, 40);
    ld_frame(&c->code, R8, 24);
    ld_frame(&c->code, R9, 32);
    emit_call_ptr(c, PREF_HELPER, SXH_OP, 0);
    if (c->ra) {
        if (in->op == OP_UNBOX) {
            if (in->k == RK_F64) ra_drop_f(c, in->a); else ra_drop_i(c, in->a);
        } else if (in->op == OP_LEN || in->op == OP_TRUTHY || in->op == OP_CMP_OBJ) {
            ra_drop_i(c, in->a);
        }
    }
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);
    size_t patch = eb_pos(&c->code);
    eb_dword(&c->code, 0);
    pl_add_abs(&c->patches, patch, 0);
}

static void ir_def_use(IrInstr *in, int file, bool *def, bool *use_b, bool *use_c) {
    *def = *use_b = *use_c = false;
    if (file == 0) {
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
            case OP_BIN_DYN: break;
            case OP_GET_LIST_I: *def = true; *use_c = true; break;
            case OP_LIST_HDR: *def = true; *use_c = true; break;
            case OP_GET_LIST_IC: *def = true; *use_c = true; break;
            case OP_SET_LIST_I: *use_b = *use_c = true; break;
            case OP_GET_STRCHAR: *use_c = true; break;
            case OP_SLICE: {
                int n = ((in->imm & 1) ? 1 : 0) + ((in->imm & 2) ? 1 : 0) + ((in->imm & 4) ? 1 : 0);
                (void)n;
                break; }
            case OP_JMPIF: case OP_JMPIFNOT: break;
            case OP_RET: if (in->k == RK_I64) *use_b = true; break;
            default: break;
        }
    } else {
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

static u8 *compute_live_in(IrFunc *fn, int file) {
    s32 n = file == 0 ? fn->n_i64 : fn->n_f64;
    if (n <= 0) return NULL;
    size_t row = (size_t)((n + 7) / 8);
    u8 *live = calloc((size_t)fn->n_code, row);
    u8 *cur   = calloc(row, 1);
    u8 *next  = calloc(row, 1);
    for (int iter = 0; iter < fn->n_code + 2; iter++) {
        bool changed = false;
        for (s32 pc = fn->n_code - 1; pc >= 0; pc--) {
            memset(next, 0, row);
            IrInstr *in = &fn->code[pc];
            bool def, ub, uc;
            ir_def_use(in, file, &def, &ub, &uc);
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
            if ((in->op == OP_JMPIF || in->op == OP_JMPIFNOT) && in->a >= 0 && in->a < n)
                next[(size_t)in->a / 8] |= (u8)(1u << (in->a % 8));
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


static int ra_gpr_of(RegAlloc *ra, s32 slot) { (void)ra; return gpr_pool[slot]; }

static void ld_i64_l(JitCompiler *c, int dst, int vreg) {
    s32 slot = c->ra ? c->ra->loc_i[vreg] : 0;
    if (slot) { int r = gpr_pool[slot - 1]; if (r != dst) mov_rr(&c->code, dst, r); }
    else ld_i64(&c->code, dst, vreg);
}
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
            eb_byte(&c->code, 0xF2);
            if ((src_xmm | x) & 8) rex(&c->code, false, (x & 8) != 0, false, (src_xmm & 8) != 0);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x11);
            modrm(&c->code, 3, x & 7, src_xmm & 7);
        }
        ra->xmm[slot - 1].dirty = true;
    } else st_f64(&c->code, vreg, src_xmm);
}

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

static void ra_kill_scratch(JitCompiler *c, const int *regs, int n) {
    RegAlloc *ra = c->ra;
    if (!ra) return;
    for (int k = 0; k < n; k++)
        for (s32 i = 0; i < ra->n_gpr; i++)
            if (ra->gpr[i].vreg >= 0 && gpr_pool[i] == regs[k]) ra_drop_i(c, ra->gpr[i].vreg);
}

static void ra_before_call(JitCompiler *c) {
    ra_flush_dirty(c);
    ra_kill_caller(c);
}

static void ra_sync_at_fork(JitCompiler *c) {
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

static void ra_ensure_i(JitCompiler *c, int vreg, bool preload) {
    RegAlloc *ra = c->ra;
    if (!ra || vreg < 0) return;
    if (ra->loc_i[vreg]) return;
    bool long_range = c->end_i && c->cur_pc < c->end_i[vreg] &&
                      (c->end_i[vreg] - c->cur_pc) > 12;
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

static void ra_prelude(JitCompiler *c, int pc) {
    RegAlloc *ra = c->ra;
    c->cur_pc = pc;
    if (!ra) return;

    if (c->is_join && c->is_join[pc]) {
        ra_kill_caller(c);
        ra_drop_post_region(c);
        ra->region_gen = ra->fork_gen;
    }
}



static bool vec_const_is(IrFunc *fn, s32 vreg, s64 imm) {
    s32 w = -1;
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        bool d, ub, uc;
        ir_def_use(&fn->code[pc], 0, &d, &ub, &uc);
        if (d && fn->code[pc].a == vreg) { if (w >= 0) return false; w = pc; }
    }
    return w >= 0 && fn->code[w].op == OP_LDC_I && fn->code[w].imm == imm;
}

static bool vec_reduce_shape(IrFunc *fn, int pc,
                             s32 *idx_v, s32 *sa_v, s32 *sb_v, s32 *lim_v,
                             s32 *flat_v, s32 *cnt_v) {
    if (pc + 10 > fn->n_code) return false;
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

static void try_vec_reduce(JitCompiler *c, IrFunc *fn, int pc) {
    s32 idx_v, sa_v, sb_v, lim_v, flat_v, cnt_v;
    if (!vec_reduce_shape(fn, pc, &idx_v, &sa_v, &sb_v, &lim_v, &flat_v, &cnt_v)) return;
    if (getenv("SXL_VEC_TRACE"))
        fprintf(stderr, "[vec] reduce header pc=%d: paddq pre-loop (idx=%d s=%d/%d flat=%d cnt=%d)\n",
                pc, idx_v, sa_v, sb_v, flat_v, cnt_v);

    ra_flush_dirty(c);
    { static const int scr[] = { RAX, RCX, RDX, RDI, R8, R9, R10, R11 }; ra_kill_scratch(c, scr, 8); }

    ld_i64_l(c, RAX, sa_v);
    vec_movq_to_xmm(&c->code, 0, RAX);
    ld_i64_l(c, RDX, sb_v);
    vec_movq_to_xmm(&c->code, 1, RDX);
    vec_punpcklqdq(&c->code, 0, 1);

    ld_i64_l(c, RDX, flat_v);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RDX, RDX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
    size_t p_flat = eb_pos(&c->code); eb_dword(&c->code, 0);
    ld_i64_l(c, RCX, idx_v);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x85); modrm(&c->code, 3, RCX, RCX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x88);
    size_t js_early = eb_pos(&c->code); eb_dword(&c->code, 0);

    ld_i64_l(c, RAX, cnt_v);
    ld_i64_l(c, R10, lim_v);
    mov_rr(&c->code, R11, RAX);
    rex(&c->code, true, false, false, true);
    eb_byte(&c->code, 0x83); modrm(&c->code, 3, 5, R11); eb_byte(&c->code, 1);
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x39); modrm(&c->code, 3, R10, R11);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8E);
    size_t jle1 = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, R11, R10);
    pl_add_abs(&c->patches, jle1, eb_pos(&c->code));
    mov_imm64_or32(&c->code, R10, (uint64_t)1 << 62);
    rex(&c->code, true, true, false, true);
    eb_byte(&c->code, 0x39); modrm(&c->code, 3, R10, R11);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8E);
    size_t jle2 = eb_pos(&c->code); eb_dword(&c->code, 0);
    mov_rr(&c->code, R11, R10);
    pl_add_abs(&c->patches, jle2, eb_pos(&c->code));

    size_t voff = eb_pos(&c->code);
    rex(&c->code, true, true, false, false);
    eb_byte(&c->code, 0x39); modrm(&c->code, 3, R11, RCX);
    eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x8D);
    size_t p_sync = eb_pos(&c->code); eb_dword(&c->code, 0);
    vec_movdqu_load(&c->code, 1, RDX, RCX);
    vec_paddq(&c->code, 0, 1);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x83); modrm(&c->code, 3, 0, RCX); eb_byte(&c->code, 2);
    eb_byte(&c->code, 0xE9);
    eb_dword(&c->code, (uint32_t)(int32_t)(voff - (eb_pos(&c->code) + 4)));

    size_t soff = eb_pos(&c->code);
    st_i64_l(c, idx_v, RCX);
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x83); modrm(&c->code, 3, 5, RSP); eb_byte(&c->code, 32);
    {
        eb_byte(&c->code, 0xF3); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x7F);
        modrm(&c->code, 0, 0, 4); sib(&c->code, 0, 4, RSP);
    }
    {
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x8B); modrm(&c->code, 0, RAX, 4); sib(&c->code, 0, 4, RSP);
    }
    {
        rex(&c->code, true, false, false, false);
        eb_byte(&c->code, 0x8B); modrm(&c->code, 1, RCX, 4); sib(&c->code, 0, 4, RSP);
        eb_byte(&c->code, 8);
    }
    rex(&c->code, true, false, false, false);
    eb_byte(&c->code, 0x83); modrm(&c->code, 3, 0, RSP); eb_byte(&c->code, 32);
    st_i64_l(c, sa_v, RAX);
    st_i64_l(c, sb_v, RCX);
    size_t eoff = eb_pos(&c->code);
    pl_add_abs(&c->patches, p_flat, eoff);
    pl_add_abs(&c->patches, js_early, eoff);
    pl_add_abs(&c->patches, p_sync, soff);
}

static void compile_instr(JitCompiler *c, IrInstr *in, int pc) {

    if (c->ra && c->is_join && c->is_join[pc]) ra_flush_dirty(c);
    if (c->ra && c->is_target && c->is_target[pc])
        ra_drop_post_region(c);
    pom_add(&c->pc_off, pc, eb_pos(&c->code));
    ra_prelude(c, pc);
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
            mov_imm64(&c->code, RAX, *(uint64_t*)&in->fimm);
            ra_ensure_f(c, in->a, false);
            s32 slot = c->ra ? c->ra->loc_f[in->a] : 0;
            if (slot) {
                int x = xmm_pool[slot - 1];
                eb_byte(&c->code, 0x66); rex(&c->code, true, (x & 8) != 0, false, false);
                eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x6E);
                modrm(&c->code, 3, x & 7, RAX);
                c->ra->xmm[slot - 1].dirty = true;
            } else {
                eb_byte(&c->code, 0x66); rex(&c->code, true, false, false, false);
                eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x6E);
                modrm(&c->code, 3, 0, RAX);
                st_f64_l(c, in->a, 0);
            }
            return;
        }
        case OP_LDC_OBJ: {
            ra_before_call(c);
            mov_rr(&c->code, RDI, R12);
            emit_ptr(c, RSI, PREF_FN, c->fn_idx, 0);
            mov_imm32(&c->code, RDX, (uint32_t)in->a);
            mov_imm32(&c->code, RCX, (uint32_t)in->b);
            emit_call_ptr(c, PREF_HELPER, SXH_LDC_OBJ, 0);
            ra_kill_caller(c);
            return;
        }
        case OP_MOV: {
            if (in->k == RK_I64) {
                s32 sa = c->ra ? c->ra->loc_i[in->a] : 0, sb = c->ra ? c->ra->loc_i[in->b] : 0;
                if (sa && sb) {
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
                    modrm(&c->code, 3, dx & 7, sx & 7);
                    c->ra->xmm[sa - 1].dirty = true;
                } else { ld_f64_l(c, 0, in->b); st_f64_l(c, in->a, 0); }
            }
            else {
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
                emit_fallback(c, pc);
                ra_kill_caller(c);
                return;
            }
            if (in->k == RK_I64 || in->k == RK_F64) {
                ra_before_call(c);
                mov_rr(&c->code, RDI, R12);
                mov_imm32(&c->code, RSI, (uint32_t)in->a);
                mov_imm32(&c->code, RDX, (uint32_t)in->b);
                mov_imm32(&c->code, RCX, (uint32_t)in->k);
                emit_call_ptr(c, PREF_HELPER, SXH_BOX_REG, 0);
                ra_kill_caller(c);
            } else {
                emit_fallback(c, pc);
                ra_kill_caller(c);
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
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xF9); eb_byte(&c->code, 0x40);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
            size_t sh_guard = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
            modrm(&c->code, 3, RDX, RAX);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xD3);
            modrm(&c->code, 3, 4, RAX);
            st_i64_l(c, in->a, RAX);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xD3);
            modrm(&c->code, 3, 7, RDX);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x39);
            modrm(&c->code, 3, RDX, RAX);
            eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x03);
            eb_byte(&c->code, 0xE9);
            size_t sh_bad = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            eb_byte(&c->code, 0xE9);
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
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xF9); eb_byte(&c->code, 0x40);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x83);
            size_t sr_guard = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xD3); modrm(&c->code, 3, 5, RAX);
            st_i64_l(c, in->a, RAX);
            eb_byte(&c->code, 0xE9);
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
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7); modrm(&c->code, 3, 3, RAX);
            jit_ovf_site2(c, 0x80);
            st_i64_l(c, in->a, RAX);
            return;
        }
        case OP_BITNOT_I: {
            ld_i64_l(c, RAX, in->b);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7); modrm(&c->code, 3, 2, RAX);
            st_i64_l(c, in->a, RAX);
            return;
        }
        case OP_DIV_I: {
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RCX, RCX);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
            size_t patch = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A); modrm(&c->code, 3, 0, RAX);
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A); modrm(&c->code, 3, 1, RCX);
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x5E);
            modrm(&c->code, 3, 0, 1);
            st_f64_l(c, in->a, 0);
            eb_byte(&c->code, 0xE9);
            size_t over = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            size_t fb_pos = eb_pos(&c->code);
            pl_add_abs(&c->patches, patch, fb_pos);
            emit_fallback(c, pc);
            pl_add_abs(&c->patches, over, eb_pos(&c->code));
            return;
        }
        case OP_FLOORDIV_I: {
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RCX, RCX);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
            size_t patch = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xF9); eb_byte(&c->code, 0xFF);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
            size_t fd_skip = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            emit_call_ptr(c, PREF_HELPER, SXH_OVF, 0);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x31); eb_byte(&c->code, 0xC0);
            st_i64_l(c, in->a, RAX);
            eb_byte(&c->code, 0xE9);
            size_t ovf_done = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            size_t fd_cont = eb_pos(&c->code);
            { int32_t rel = (int32_t)(fd_cont - (fd_skip + 4)); memcpy(c->code.buf + fd_skip, &rel, 4); }
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x99);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7);
            modrm(&c->code, 3, 7, RCX);
            st_i64_l(c, in->a, RAX);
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
            ra_sync_at_fork(c);
            ld_i64_l(c, RAX, in->b);
            ld_i64_l(c, RCX, in->c);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RCX, RCX);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x84);
            size_t patch = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x83); eb_byte(&c->code, 0xF9); eb_byte(&c->code, 0xFF);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x85);
            size_t mod_skip = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            emit_call_ptr(c, PREF_HELPER, SXH_OVF, 0);
            eb_byte(&c->code, 0x48); eb_byte(&c->code, 0x31); eb_byte(&c->code, 0xD2);
            eb_byte(&c->code, 0xE9);
            size_t mod_ovf_join = eb_pos(&c->code);
            eb_dword(&c->code, 0);
            size_t mod_cont = eb_pos(&c->code);
            { int32_t rel = (int32_t)(mod_cont - (mod_skip + 4)); memcpy(c->code.buf + mod_skip, &rel, 4); }
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x99);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0xF7);
            modrm(&c->code, 3, 7, RCX);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85);
            modrm(&c->code, 3, RDX, RDX);
            eb_byte(&c->code, 0x74); eb_byte(&c->code, 0x0B);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x89);
            modrm(&c->code, 3, RDX, RAX);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x31);
            modrm(&c->code, 3, RCX, RAX);
            eb_byte(&c->code, 0x79); eb_byte(&c->code, 0x03);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x01);
            modrm(&c->code, 3, RCX, RDX);
            {
                int32_t mj = (int32_t)(eb_pos(&c->code) - (mod_ovf_join + 4));
                memcpy(c->code.buf + mod_ovf_join, &mj, 4);
            }
            st_i64_l(c, in->a, RDX);
            eb_byte(&c->code, 0xE9);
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
            emit_fallback(c, pc);
            return;
        case OP_NEG_F: {
            ld_f64_l(c, 0, in->b);
            eb_byte(&c->code, 0x66); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x57);
            modrm(&c->code, 3, 1, 1);
            eb_byte(&c->code, 0xF2); eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x5C);
            modrm(&c->code, 3, 1, 0);
            st_f64_l(c, in->a, 1);
            return;
        }
        case OP_I2F: {
            ld_i64_l(c, RAX, in->b);
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2A); modrm(&c->code, 3, 0, RAX);
            st_f64_l(c, in->a, 0);
            return;
        }
        case OP_F2I: {
            ld_f64_l(c, 0, in->b);
            eb_byte(&c->code, 0xF2); rex(&c->code, true, false, false, false);
            eb_byte(&c->code, 0x0F); eb_byte(&c->code, 0x2C); modrm(&c->code, 3, RAX, 0);
            st_i64_l(c, in->a, RAX);
            return;
        }
        case OP_EQ_I: emit_icmp(c, 0x4, in); return;
        case OP_NE_I: emit_icmp(c, 0x5, in); return;
        case OP_LT_I: emit_icmp(c, 0xC, in); return;
        case OP_GT_I: emit_icmp(c, 0xF, in); return;
        case OP_LE_I: emit_icmp(c, 0xE, in); return;
        case OP_GE_I: emit_icmp(c, 0xD, in); return;
        case OP_EQ_F: emit_feq(c, true, in); return;
        case OP_NE_F: emit_feq(c, false, in); return;
        case OP_LT_F: emit_fcmp(c, true, 0x97, in); return;
        case OP_GT_F: emit_fcmp(c, false, 0x97, in); return;
        case OP_LE_F: emit_fcmp(c, true, 0x93, in); return;
        case OP_GE_F: emit_fcmp(c, false, 0x93, in); return;
        case OP_JMP: {
            ra_flush_dirty(c);
            if (in->imm < pc)
                ra_drop_post_region(c);
            emit_jmp_rel32(c, 0xE9, 0, (int32_t)in->imm);
            return;
        }
        case OP_JMPIF: {
            ra_flush_dirty(c);
            ra_drop_post_region(c);
            if (c->ra) c->ra->fork_gen++;
            ld_i64_l(c, RAX, in->a);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);
            emit_jmp_rel32(c, 0x0F, 0x85, (int32_t)in->imm);
            return;
        }
        case OP_JMPIFNOT: {
            ra_flush_dirty(c);
            ra_drop_post_region(c);
            if (c->ra) c->ra->fork_gen++;
            ld_i64_l(c, RAX, in->a);
            rex(&c->code, true, false, false, false); eb_byte(&c->code, 0x85); modrm(&c->code, 3, RAX, RAX);
            emit_jmp_rel32(c, 0x0F, 0x84, (int32_t)in->imm);
            return;
        }
        case OP_CALL_USER: {
            emit_call_user(c, in, pc);
            ra_kill_caller(c);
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
            emit_ret_obj(c, in->a);
            return;
        }
        case OP_GET_LIST_I: emit_get_list(c, in, (uint32_t)VAL_INT, false);
            ra_drop_i(c, in->a); return;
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
            emit_set_list(c, in);
            ra_kill_caller(c);
            return;
        case OP_APPEND: case OP_LEN: case OP_BUILD_LIST:
        case OP_TRUTHY: case OP_UNBOX: case OP_GET_STRCHAR:
        case OP_CALL_BUILTIN: case OP_CALL_GNAME:
            emit_op_helper(c, in);
            ra_kill_caller(c);
            return;
        default:
            emit_fallback(c, pc);
            ra_kill_caller(c);
            return;
    }
}


struct SxlJitCtx {
    struct JitChunk *chunks;
    SxlJitStats stats;
};

typedef struct JitChunk {
    struct JitChunk *next;
    void *mem;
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

static bool jit_compile_core(JitCompiler *c) {
    IrFunc *fn = c->fn;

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
        try_vec_reduce(c, fn, pc);
        compile_instr(c, &fn->code[pc], pc);
    }

    if (fn->n_code == 0 || fn->code[fn->n_code - 1].op != OP_RET) {
        emit_ret_none(c);
    }

    size_t err_off = eb_pos(&c->code);
    emit_ret_none(c);

    jit_emit_ovf_stubs(c, err_off);

    for (size_t i = 0; i < c->patches.count; i++) {
        Patch *p = &c->patches.items[i];
        if (p->is_abs && p->abs_off == 0) continue;
        size_t target_off = p->is_abs ? p->abs_off
                                      : pom_lookup(&c->pc_off, p->target_pc);
        int32_t disp = (int32_t)(target_off - (p->patch_pos + 4));
        c->code.buf[p->patch_pos + 0] = disp & 0xff;
        c->code.buf[p->patch_pos + 1] = (disp >> 8) & 0xff;
        c->code.buf[p->patch_pos + 2] = (disp >> 16) & 0xff;
        c->code.buf[p->patch_pos + 3] = (disp >> 24) & 0xff;
    }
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

    if (c->ra) { ra_free(c->ra); free(c->ra); c->ra = NULL; }
    free(c->end_i); c->end_i = NULL;
    free(c->end_f); c->end_f = NULL;
    free(c->is_join); c->is_join = NULL;
    free(c->is_target); c->is_target = NULL;

    return true;
}

static bool fn_has_try(IrFunc *fn) {
    for (s32 pc = 0; pc < fn->n_code; pc++)
        if (fn->code[pc].op == OP_TRY_PUSH || fn->code[pc].op == OP_TRY_POP) return true;
    return false;
}

bool sxl_jit_compile(SxlJitCtx *ctx, IrFunc *fn) {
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

    size_t stub_off = 0;
    {
        size_t pro = c.pc_off.count ? (size_t)c.pc_off.items[0].off : 0;
        stub_off = c.code.len;
        for (size_t k = 0; k < pro; k++) eb_byte(&c.code, c.code.buf[k]);
        eb_byte(&c.code, 0x49); eb_byte(&c.code, 0x8B); eb_byte(&c.code, 0x84); eb_byte(&c.code, 0x24);
        eb_dword(&c.code, (uint32_t)offsetof(SxlVmFrame, osr_target));
        eb_byte(&c.code, 0xFF); eb_byte(&c.code, 0xE0);
        fn->n_osr_map = (s32)c.pc_off.count;
        fn->osr_map = malloc((size_t)(c.pc_off.count ? c.pc_off.count : 1) * sizeof(*fn->osr_map));
        for (size_t k = 0; k < c.pc_off.count; k++) {
            fn->osr_map[k].pc = c.pc_off.items[k].pc;
            fn->osr_map[k].off = (s64)c.pc_off.items[k].off;
        }
    }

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
    entry_idx = top_idx;
    if (entry_idx < 0) entry_idx = 0;

    SxlAotImageHdr ih = { 0x494C5853u , 4 , g_ir_registry_n, entry_idx };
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
        }
        ab_i32(&img, fn->n_names);
        for (s32 k = 0; k < fn->n_names; k++) ab_str(&img, fn->names[k]);
        ab_i32(&img, fn->n_builtins);
        for (s32 k = 0; k < fn->n_builtins; k++) ab_str(&img, fn->builtins[k].name);
        ab_i32(&img, fn->n_caps);
        for (s32 k = 0; k < fn->n_caps; k++) ab_i32(&img, fn->caps_name_idx[k]);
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
