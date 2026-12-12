/*
 * SXL - AST to typed register IR lowering (Phase 1).
 *
 * Two passes per function:
 *   1. Collect: walk the body, decide every local's register kind
 *      (I64/F64/OBJ) from annotations plus HM-lite inference. A local gets a
 *      typed slot only when every assignment to it yields the same scalar
 *      kind; any conflict or dynamic value falls back to an OBJ slot.
 *   2. Lower: emit typed register ops. Expressions evaluate into
 *      (kind, register) values; mixing typed and dynamic operands boxes the
 *      typed side and takes the dynamic path, so semantics always match the
 *      tree-walking evaluator byte-for-byte.
 *
 * Any construct the IR cannot express (classes, try/except, lambdas,
 * comprehensions, slices, kwargs, defaults, ...) fails the build and the
 * function transparently stays on the tree-walking interpreter.
 */
#include "ir.h"
#include "../semantic/rt_bridge.h"
#include "../semantic/type.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

/* ---- program-level return-kind map (fills forward references) ---- */
typedef struct { char *name; IrRegKind k; } RetEntry;
static RetEntry *g_retmap; static int g_retn, g_retcap;

static void retmap_add(const char *name, IrRegKind k) {
    if (g_retn >= g_retcap) { g_retcap = g_retcap ? g_retcap * 2 : 16; g_retmap = realloc(g_retmap, g_retcap * sizeof(RetEntry)); }
    g_retmap[g_retn++] = (RetEntry){ strdup(name), k };
}
static IrRegKind retmap_get(const char *name) {
    for (int i = 0; i < g_retn; i++) if (strcmp(g_retmap[i].name, name) == 0) return g_retmap[i].k;
    return RK_OBJ;
}

/* Scan a module-level block and record every function's annotated kind. */
void sxl_ir_program_scan(AstBlock *prog);

/* ---- local slot map ---- */
typedef struct {
    char      *name;
    IrRegKind  k;          /* slot kind */
    s32        idx;        /* register index in its kind's file */
    s8         elem;       /* for annotated List[T]: element kind, -1 unknown */
} Slot;

typedef struct {
    IrFunc   *fn;
    Slot     *slots; s32 n_slots, cap_slots;
    IrRegKind ret_kind;
    bool      failed;
    const char *fail_why;
    const char *fname;
    /* register allocation: named slots first, temps after */
    s32 n_i, n_f, n_o;          /* named counts per kind (fixed after pass 1) */
    s32 t_i, t_f, t_o;          /* temp bump counters */
    /* loop patch stacks: indices of jump instructions to patch */
    s32 brk_stack[64][16]; s32 brk_len[64];
    s32 cnt_stack[64][16]; s32 cnt_len[64];
    int loop_depth;
    SxlTypeArena types;
    bool have_types;
    /* memoized literal registers (hoisted out of loops for free) */
    struct { s64 v; s32 r; } *ic; s32 n_ic, cap_ic;
    /* v1.13.0 Phase B: top-level lowering. The tree-walking evaluator runs
     * module statements with locals == globals, so assignments made at the
     * top level must land in the globals scope for functions (and other
     * backends) to see them; __top__ sets this flag. */
    bool is_top;
} Builder;


/* ---- small helpers ---- */
#define BAIL(b, why) do { if (!(b)->failed) { (b)->failed = true; (b)->fail_why = (why); } } while (0)

static void *b_alloc(Builder *b, size_t n) { void *p = calloc(1, n); if (!p) { b->failed = true; } return p; }

static s32 emit(Builder *bb, IrOp op, u8 k, s32 ra, s32 rb, s32 rc, s64 imm, f64 fimm, int line) {
    if (bb->failed) return -1;
    IrFunc *fn = bb->fn;
    if (fn->n_code >= fn->cap_code) {
        fn->cap_code = fn->cap_code ? fn->cap_code * 2 : 64;
        fn->code = realloc(fn->code, fn->cap_code * sizeof(IrInstr));
    }
    IrInstr *in = &fn->code[fn->n_code];
    memset(in, 0, sizeof(*in));
    in->op = op; in->k = k; in->a = ra; in->b = rb; in->c = rc; in->d = 0;
    in->imm = imm; in->fimm = fimm; in->line = line;
    return fn->n_code++;
}


static s32 intern_name(Builder *b, const char *s) {
    IrFunc *fn = b->fn;
    for (s32 i = 0; i < fn->n_names; i++) if (strcmp(fn->names[i], s) == 0) return i;
    if (fn->n_names >= fn->cap_names) { fn->cap_names = fn->cap_names ? fn->cap_names * 2 : 8; fn->names = realloc(fn->names, fn->cap_names * sizeof(char *)); }
    fn->names[fn->n_names] = strdup(s);
    return fn->n_names++;
}
static s32 intern_const(Builder *b, SxlValue v) {
    IrFunc *fn = b->fn;
    if (fn->n_consts >= fn->cap_consts) { fn->cap_consts = fn->cap_consts ? fn->cap_consts * 2 : 8; fn->consts = realloc(fn->consts, fn->cap_consts * sizeof(SxlValue)); }
    fn->consts[fn->n_consts] = v;
    return fn->n_consts++;
}
static s32 intern_builtin(Builder *b, const char *name, SxlBuiltinFn f) {
    IrFunc *fn = b->fn;
    for (s32 i = 0; i < fn->n_builtins; i++) if (strcmp(fn->builtins[i].name, name) == 0) return i;
    if (fn->n_builtins >= fn->cap_builtins) { fn->cap_builtins = fn->cap_builtins ? fn->cap_builtins * 2 : 8; fn->builtins = realloc(fn->builtins, fn->cap_builtins * sizeof(IrBuiltin)); }
    fn->builtins[fn->n_builtins] = (IrBuiltin){ strdup(name), f };
    return fn->n_builtins++;
}

static Slot *slot_of(Builder *b, const char *name) {
    for (s32 i = 0; i < b->n_slots; i++) if (strcmp(b->slots[i].name, name) == 0) return &b->slots[i];
    return NULL;
}

static s32 newtemp(Builder *b, IrRegKind k) {
    switch (k) {
        case RK_I64: return b->n_i + b->t_i++;
        case RK_F64: return b->n_f + b->t_f++;
        default:     return b->n_o + b->t_o++;
    }
}

static s32 const_i_reg(Builder *b, s64 v) {
    for (s32 i = 0; i < b->n_ic; i++)
        if (b->ic[i].v == v) return b->ic[i].r;
    if (b->n_ic >= b->cap_ic) { b->cap_ic = b->cap_ic ? b->cap_ic * 2 : 16; b->ic = realloc(b->ic, b->cap_ic * sizeof(*b->ic)); }
    s32 r = newtemp(b, RK_I64);
    b->ic[b->n_ic].v = v; b->ic[b->n_ic].r = r; b->n_ic++;
    return r;
}

/* ---- pass 1: kind inference ---- */

/* Infer the register kind an expression produces (RK_OBJ when dynamic). */
static IrRegKind infer_expr(Builder *b, AstNode *e, s8 *elem_out);

static IrRegKind annot_to_kind(Builder *b, AstNode *ann, s8 *elem_out) {
    if (!b->have_types) { sxl_type_arena_init(&b->types); b->have_types = true; }
    bool ok = false; char *err = NULL;
    SxlType *t = sxl_type_from_ast(&b->types, ann, &ok, &err);
    if (err) free(err);
    if (!ok || !t) return RK_OBJ;
    switch (t->kind) {
        case SXLT_I8: case SXLT_I16: case SXLT_I32: case SXLT_I64:
        case SXLT_U8: case SXLT_U16: case SXLT_U32: case SXLT_U64:
        case SXLT_BOOL:
            return RK_I64;
        case SXLT_F32: case SXLT_F64:
            return RK_F64;
        case SXLT_LIST:
            if (elem_out && t->u.list.elem) {
                switch (t->u.list.elem->kind) {
                    case SXLT_I8: case SXLT_I16: case SXLT_I32: case SXLT_I64:
                    case SXLT_U8: case SXLT_U16: case SXLT_U32: case SXLT_U64:
                    case SXLT_BOOL: *elem_out = RK_I64; break;
                    case SXLT_F32: case SXLT_F64: *elem_out = RK_F64; break;
                    default: *elem_out = RK_OBJ;
                }
            }
            return RK_OBJ;
        default:
            return RK_OBJ;
    }
}

static IrRegKind merge_kind(IrRegKind a, IrRegKind b) {
    if (a == RK_OBJ || b == RK_OBJ) return RK_OBJ;
    return a == b ? a : RK_OBJ;
}

static IrRegKind infer_expr(Builder *b, AstNode *e, s8 *elem_out) {
    if (elem_out) *elem_out = -1;
    if (!e) return RK_OBJ;
    switch (e->kind) {
        case AST_INT: case AST_BOOL: return RK_I64;
        case AST_FLOAT: return RK_F64;
        case AST_STRING: case AST_LIST: case AST_TUPLE: case AST_DICT:
        case AST_SET: case AST_FSTRING: case AST_LAMBDA:
        case AST_LISTCOMP: case AST_SETCOMP: case AST_SLICE:
            return RK_OBJ;
        case AST_NONE: return RK_OBJ;
        case AST_NAME: {
            Slot *s = slot_of(b, e->u.name.name);
            if (s) { if (elem_out) *elem_out = s->elem; return s->k; }
            return RK_OBJ;  /* globals etc */
        }
        case AST_BINOP: {
            if (e->u.binop.op == BIN_DIV) return RK_F64;   /* int/int -> float, matches evaluator */
            IrRegKind l = infer_expr(b, e->u.binop.lhs, NULL);
            IrRegKind r = infer_expr(b, e->u.binop.rhs, NULL);
            return merge_kind(l, r);
        }
        case AST_UNARY: {
            IrRegKind v = infer_expr(b, e->u.unary.operand, NULL);
            if (e->u.unary.op == UN_NOT) return RK_I64;
            return v;
        }
        case AST_LOGICAL: case AST_COMPARE: return RK_I64;
        case AST_CALL: {
            if (e->u.call.callee->kind == AST_NAME)
                return retmap_get(e->u.call.callee->u.name.name);
            return RK_OBJ;
        }
        case AST_INDEX: {
            if (e->u.index.is_slice) return RK_OBJ;
            s8 el;
            IrRegKind ok_kind = infer_expr(b, e->u.index.obj, &el);
            if ((ok_kind == RK_I64 || ok_kind == RK_F64) && e->u.index.obj->kind == AST_NAME) {
                Slot *s = slot_of(b, e->u.index.obj->u.name.name);
                if (s && s->elem >= 0) return (IrRegKind)s->elem;
            }
            (void)ok_kind;
            return RK_OBJ;
        }
        case AST_TERNARY: {
            IrRegKind a = infer_expr(b, e->u.ternary.then_branch, NULL);
            IrRegKind c = infer_expr(b, e->u.ternary.else_branch, NULL);
            return merge_kind(a, c);
        }
        case AST_ASSIGN: case AST_AUGASSIGN:
            return infer_expr(b, e->u.assign.value, NULL);
        default:
            return RK_OBJ;
    }
}

/* Walk statements, pinning every local's slot kind. */
static void collect_stmt(Builder *b, AstNode *s);
static void collect_block(Builder *b, AstBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) collect_stmt(b, blk->items[i]);
}
static void pin_local(Builder *b, const char *name, IrRegKind k, s8 elem) {
    Slot *s = slot_of(b, name);
    if (!s) {
        if (b->n_slots >= b->cap_slots) { b->cap_slots = b->cap_slots ? b->cap_slots * 2 : 16; b->slots = realloc(b->slots, b->cap_slots * sizeof(Slot)); }
        b->slots[b->n_slots++] = (Slot){ strdup(name), k, -1, -1 };
        s = &b->slots[b->n_slots - 1];
    }
    s->k = merge_kind(s->k, k);
    /* the elem kind is only trusted when EVERY assignment agrees on it */
    if (elem < 0) s->elem = -1;
    else if (s->elem >= 0 && s->elem != elem) s->elem = -1;
    else if (s->elem < 0) s->elem = elem;
}
/* v1.13.0 Phase B: does this for-loop iterate range(...)? */
static bool for_is_range(AstNode *s) {
    AstNode *iter = s->u.for_stmt.iterable;
    return iter->kind == AST_CALL && iter->u.call.callee->kind == AST_NAME &&
           strcmp(iter->u.call.callee->u.name.name, "range") == 0;
}

static void collect_stmt(Builder *b, AstNode *s) {
    if (!s || b->failed) return;
    switch (s->kind) {
        case AST_ASSIGN: {
            if (b->is_top) break;   /* top-level names are globals, not slots */
            if (s->u.assign.target->kind != AST_NAME) break;
            IrRegKind k; s8 el = -1;
            if (s->u.assign.annotation) {
                k = annot_to_kind(b, s->u.assign.annotation, &el);
            } else {
                k = infer_expr(b, s->u.assign.value, &el);
            }
            pin_local(b, s->u.assign.target->u.name.name, k, el);
            break; }
        case AST_AUGASSIGN:
            if (b->is_top) break;
            if (s->u.augassign.target->kind == AST_NAME)
                pin_local(b, s->u.augassign.target->u.name.name, infer_expr(b, s->u.augassign.value, NULL), -1);
            break;
        case AST_FOR:
            if (s->u.for_stmt.target->kind == AST_NAME)
                pin_local(b, s->u.for_stmt.target->u.name.name,
                          for_is_range(s) ? RK_I64 : RK_OBJ, -1);
            collect_block(b, s->u.for_stmt.body);
            break;
        case AST_WHILE:
            collect_block(b, s->u.while_stmt.body);
            break;
        case AST_IF:
            for (size_t i = 0; i < s->u.if_stmt.clause_count; i++)
                collect_block(b, (AstBlock *)s->u.if_stmt.clauses[i]->u.ternary.then_branch);
            collect_block(b, s->u.if_stmt.else_branch);
            break;
        case AST_EXPR_STMT: break;
        case AST_RETURN: break;
        default: break;   /* FUNC/CLASS/... bail later at lowering */
    }
}

/* ---- pass 2: lowering ---- */

typedef struct { IrRegKind k; s32 r; } V;

/* forward declarations (mutual recursion between expressions/statements) */
static IrRegKind annot_to_kind(Builder *b, AstNode *ann, s8 *elem_out);
static IrRegKind infer_expr(Builder *b, AstNode *e, s8 *elem_out);
static void      pin_local(Builder *b, const char *name, IrRegKind k, s8 elem);
static void      collect_stmt(Builder *b, AstNode *s);
static void      collect_block(Builder *b, AstBlock *blk);
static V         emit_expr(Builder *b, AstNode *e);
static V         emit_call(Builder *b, AstNode *e);
static void      emit_copy(Builder *b, V out, V r, int line);
static void      emit_stmt(Builder *b, AstNode *s);
static void      emit_block_stmts(Builder *b, AstBlock *blk);
static IrFunc   *fn_code(Builder *b);

/* Truthiness: returns an I64 reg holding 0/1. */
static s32 emit_truthy(Builder *b, V v, int line) {
    if (v.k == RK_I64) return v.r;
    if (v.k == RK_F64) {
        s32 z = newtemp(b, RK_F64);
        emit(b, OP_LDC_F, RK_F64, z, 0, 0, 0, 0.0, line);
        s32 t = newtemp(b, RK_I64);
        emit(b, OP_NE_F, RK_I64, t, v.r, z, 0, 0, line);
        return t;
    }
    s32 t = newtemp(b, RK_I64);
    emit(b, OP_TRUTHY, RK_I64, t, v.r, 0, 0, 0, line);
    return t;
}

static V tempv(Builder *b, IrRegKind k) { return (V){ k, newtemp(b, k) }; }

static V emit_expr(Builder *b, AstNode *e) {
    if (b->failed) return (V){ RK_OBJ, 0 };
    switch (e->kind) {
        case AST_INT: {
            /* literals get one register per distinct value, loaded once */
            return (V){ RK_I64, const_i_reg(b, e->u.integer.v) }; }
        case AST_FLOAT: {
            V v = tempv(b, RK_F64);
            emit(b, OP_LDC_F, RK_F64, v.r, 0, 0, 0, e->u.floating.v, e->loc.line);
            return v; }
        case AST_BOOL: {
            V v = tempv(b, RK_I64);
            emit(b, OP_LDC_I, RK_I64, v.r, 0, 0, e->u.boolean.v ? 1 : 0, 0, e->loc.line);
            return v; }
        case AST_STRING: {
            V v = tempv(b, RK_OBJ);
            s32 c = intern_const(b, sxl_rt_make_string(e->u.string.v, e->u.string.len));
            emit(b, OP_LDC_OBJ, RK_OBJ, v.r, c, 0, 0, 0, e->loc.line);
            return v; }
        case AST_NONE: {
            V v = tempv(b, RK_OBJ);
            SxlValue none = {0}; none.kind = VAL_NONE;
            s32 c = intern_const(b, none);
            emit(b, OP_LDC_OBJ, RK_OBJ, v.r, c, 0, 0, 0, e->loc.line);
            return v; }
        case AST_LIST: {
            /* [a, b, ...] - elements go into a CONTIGUOUS run of obj temps.
             * Evaluate the elements first (their own lowering allocates
             * temps), then stage each into the block. */
            s32 cnt = (s32)e->u.list.count;
            s32 base = b->n_o + b->t_o;      /* reserve the whole block now */
            b->t_o += cnt > 0 ? cnt : 1;
            for (size_t i = 0; i < e->u.list.count; i++) {
                V v = emit_expr(b, e->u.list.items[i]);
                if (v.k != RK_OBJ) emit(b, OP_BOX, (u8)v.k, base + (s32)i, v.r, 0, 0, 0, e->loc.line);
                else emit(b, OP_MOV, RK_OBJ, base + (s32)i, v.r, 0, 0, 0, e->loc.line);
            }
            V out = tempv(b, RK_OBJ);
            emit(b, OP_BUILD_LIST, RK_OBJ, out.r, base, cnt, 0, 0, e->loc.line);
            return out; }
        case AST_NAME: {
            Slot *s = slot_of(b, e->u.name.name);
            if (!s) {
                /* v1.13.0 Phase B: a MODULE-level binding -> OP_GET_GLOBAL
                 * (exact VM semantics, lowered through the shared JIT
                 * helper path). Anything else is a closure capture and
                 * keeps bailing - silently wrong output is never an
                 * option. */
                if (!sxl_ir_name_is_global(e->u.name.name)) { BAIL(b, "reference to non-local name in expression"); return (V){ RK_OBJ, 0 }; }
                s32 ni = intern_name(b, e->u.name.name);
                V out = tempv(b, RK_OBJ);
                emit(b, OP_GET_GLOBAL, RK_OBJ, out.r, ni, 0, 0, 0, e->loc.line);
                return out;
            }
            return (V){ s->k, s->idx };
        }
        case AST_BINOP: {
            BinOpKind op = e->u.binop.op;
            IrRegKind want = infer_expr(b, e, NULL);
            V l = emit_expr(b, e->u.binop.lhs);
            V r = emit_expr(b, e->u.binop.rhs);
            /* dynamic fallback when either side is OBJ */
            if (l.k == RK_OBJ || r.k == RK_OBJ || want == RK_OBJ) {
                s32 lo = l.k == RK_OBJ ? l.r : -1, ro = r.k == RK_OBJ ? r.r : -1;
                if (lo < 0) { V t = tempv(b, RK_OBJ); emit(b, OP_BOX, l.k, t.r, l.r, 0, 0, 0, e->loc.line); lo = t.r; }
                if (ro < 0) { V t = tempv(b, RK_OBJ); emit(b, OP_BOX, r.k, t.r, r.r, 0, 0, 0, e->loc.line); ro = t.r; }
                V out = tempv(b, RK_OBJ);
                emit(b, OP_BIN_DYN, RK_OBJ, out.r, lo, ro, op, 0, e->loc.line);
                return out;
            }
            if (op == BIN_DIV) {
                /* always float, matching the evaluator */
                if (l.k == RK_I64 && r.k == RK_I64) {
                    V out = tempv(b, RK_F64);
                    emit(b, OP_DIV_I, RK_F64, out.r, l.r, r.r, 0, 0, e->loc.line);
                    return out;
                }
                s32 lf = l.k == RK_F64 ? l.r : -1, rf = r.k == RK_F64 ? r.r : -1;
                if (lf < 0) { V t = tempv(b, RK_F64); emit(b, OP_I2F, RK_F64, t.r, l.r, 0, 0, 0, e->loc.line); lf = t.r; }
                if (rf < 0) { V t = tempv(b, RK_F64); emit(b, OP_I2F, RK_F64, t.r, r.r, 0, 0, 0, e->loc.line); rf = t.r; }
                V out = tempv(b, RK_F64);
                emit(b, OP_DIV_F, RK_F64, out.r, lf, rf, 0, 0, e->loc.line);
                return out;
            }
            if (l.k == RK_I64 && r.k == RK_I64) {
                IrOp table[] = { OP_ADD_I, OP_SUB_I, OP_MUL_I, OP_FLOORDIV_I, OP_MOD_I, OP_POW_I,
                                 OP_AND_I, OP_OR_I, OP_XOR_I, OP_SHL_I, OP_SHR_I };
                IrOp code = table[op == BIN_ADD ? 0 : op == BIN_SUB ? 1 : op == BIN_MUL ? 2
                                  : op == BIN_FLOORDIV ? 3 : op == BIN_MOD ? 4 : op == BIN_POW ? 5
                                  : op == BIN_AND ? 6 : op == BIN_OR ? 7 : op == BIN_XOR ? 8
                                  : op == BIN_SHL ? 9 : 10];
                V out = tempv(b, RK_I64);
                emit(b, code, RK_I64, out.r, l.r, r.r, 0, 0, e->loc.line);
                return out;
            }
            /* float path: promote ints */
            s32 lf = l.k == RK_F64 ? l.r : -1, rf = r.k == RK_F64 ? r.r : -1;
            if (lf < 0) { V t = tempv(b, RK_F64); emit(b, OP_I2F, RK_F64, t.r, l.r, 0, 0, 0, e->loc.line); lf = t.r; }
            if (rf < 0) { V t = tempv(b, RK_F64); emit(b, OP_I2F, RK_F64, t.r, r.r, 0, 0, 0, e->loc.line); rf = t.r; }
            IrOp code = op == BIN_ADD ? OP_ADD_F : op == BIN_SUB ? OP_SUB_F : op == BIN_MUL ? OP_MUL_F
                      : op == BIN_FLOORDIV ? OP_FLOORDIV_F : op == BIN_MOD ? OP_MOD_F
                      : op == BIN_POW ? OP_POW_F : OP_BIN_DYN;
            if (code == OP_BIN_DYN) { BAIL(b, "unsupported binary operator on floats"); return (V){ RK_OBJ, 0 }; }
            V out = tempv(b, RK_F64);
            emit(b, code, RK_F64, out.r, lf, rf, 0, 0, e->loc.line);
            return out;
        }
        case AST_UNARY: {
            V v = emit_expr(b, e->u.unary.operand);
            switch (e->u.unary.op) {
                case UN_NEG:
                    if (v.k == RK_I64) { V o = tempv(b, RK_I64); emit(b, OP_NEG_I, RK_I64, o.r, v.r, 0, 0, 0, e->loc.line); return o; }
                    if (v.k == RK_F64) { V o = tempv(b, RK_F64); emit(b, OP_NEG_F, RK_F64, o.r, v.r, 0, 0, 0, e->loc.line); return o; }
                    { V o = tempv(b, RK_OBJ); emit(b, OP_UN_DYN, RK_OBJ, o.r, v.r, 0, UN_NEG, 0, e->loc.line); return o; }
                case UN_BITNOT:
                    if (v.k == RK_I64) { V o = tempv(b, RK_I64); emit(b, OP_BITNOT_I, RK_I64, o.r, v.r, 0, 0, 0, e->loc.line); return o; }
                    { V o = tempv(b, RK_OBJ); emit(b, OP_UN_DYN, RK_OBJ, o.r, v.r, 0, UN_BITNOT, 0, e->loc.line); return o; }
                case UN_NOT: {
                    s32 t = emit_truthy(b, v, e->loc.line);
                    V o = tempv(b, RK_I64);
                    s32 z = newtemp(b, RK_I64);
                    emit(b, OP_LDC_I, RK_I64, z, 0, 0, 0, 0, e->loc.line);
                    emit(b, OP_EQ_I, RK_I64, o.r, t, z, 0, 0, e->loc.line);
                    return o; }
                default: /* UN_POS */
                    return v;
            }
        }
        case AST_LOGICAL: {
            /* Python value semantics: `a or b` -> a if truthy else b */
            V l = emit_expr(b, e->u.logical.lhs);
            IrRegKind want = merge_kind(infer_expr(b, e->u.logical.lhs, NULL),
                                        infer_expr(b, e->u.logical.rhs, NULL));
            V out = tempv(b, want == RK_OBJ ? RK_OBJ : want);
            s32 lt = emit_truthy(b, l, e->loc.line);
            if (e->u.logical.is_or) {
                s32 j = emit(b, OP_JMPIF, RK_I64, lt, 0, 0, 0, 0, e->loc.line);  /* truthy -> result is l */
                V r = emit_expr(b, e->u.logical.rhs);
                emit_copy(b, out, r, e->loc.line);
                s32 end = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, e->loc.line);
                fn_code(b)->code[j].imm = fn_code(b)->n_code;      /* truthy path */
                emit_copy(b, out, l, e->loc.line);
                fn_code(b)->code[end].imm = fn_code(b)->n_code;
            } else {
                s32 j = emit(b, OP_JMPIFNOT, RK_I64, lt, 0, 0, 0, 0, e->loc.line); /* falsy -> result is l */
                V r = emit_expr(b, e->u.logical.rhs);
                emit_copy(b, out, r, e->loc.line);
                s32 end = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, e->loc.line);
                fn_code(b)->code[j].imm = fn_code(b)->n_code;
                emit_copy(b, out, l, e->loc.line);
                fn_code(b)->code[end].imm = fn_code(b)->n_code;
            }
            return out; }
        case AST_COMPARE: {
            CmpOpKind op = e->u.compare.op;
            if (op == CMP_IN || op == CMP_NOTIN) { BAIL(b, "in / not-in comparison"); return (V){ RK_OBJ, 0 }; }
            V l = emit_expr(b, e->u.compare.lhs);
            V r = emit_expr(b, e->u.compare.rhs);
            if (l.k == RK_I64 && r.k == RK_I64) {
                IrOp code = op == CMP_EQ ? OP_EQ_I : op == CMP_NE ? OP_NE_I : op == CMP_LT ? OP_LT_I
                          : op == CMP_GT ? OP_GT_I : op == CMP_LE ? OP_LE_I : OP_GE_I;
                V o = tempv(b, RK_I64);
                emit(b, code, RK_I64, o.r, l.r, r.r, 0, 0, e->loc.line);
                return o;
            }
            if ((l.k == RK_F64 || r.k == RK_F64) && l.k != RK_OBJ && r.k != RK_OBJ) {
                s32 lf = l.k == RK_F64 ? l.r : -1, rf = r.k == RK_F64 ? r.r : -1;
                if (lf < 0) { V t = tempv(b, RK_F64); emit(b, OP_I2F, RK_F64, t.r, l.r, 0, 0, 0, e->loc.line); lf = t.r; }
                if (rf < 0) { V t = tempv(b, RK_F64); emit(b, OP_I2F, RK_F64, t.r, r.r, 0, 0, 0, e->loc.line); rf = t.r; }
                IrOp code = op == CMP_EQ ? OP_EQ_F : op == CMP_NE ? OP_NE_F : op == CMP_LT ? OP_LT_F
                          : op == CMP_GT ? OP_GT_F : op == CMP_LE ? OP_LE_F : OP_GE_F;
                V o = tempv(b, RK_I64);
                emit(b, code, RK_I64, o.r, lf, rf, 0, 0, e->loc.line);
                return o;
            }
            /* object compare (strings, list==int, ...) */
            s32 lo = l.r; if (l.k != RK_OBJ) { V t = tempv(b, RK_OBJ); emit(b, OP_BOX, l.k, t.r, l.r, 0, 0, 0, e->loc.line); lo = t.r; }
            s32 ro = r.r; if (r.k != RK_OBJ) { V t = tempv(b, RK_OBJ); emit(b, OP_BOX, r.k, t.r, r.r, 0, 0, 0, e->loc.line); ro = t.r; }
            V o = tempv(b, RK_I64);
            emit(b, OP_CMP_OBJ, RK_I64, o.r, lo, ro, op, 0, e->loc.line);
            return o; }
        case AST_TERNARY: {
            V c = emit_expr(b, e->u.ternary.cond);
            s32 ct = emit_truthy(b, c, e->loc.line);
            IrRegKind want = merge_kind(infer_expr(b, e->u.ternary.then_branch, NULL),
                                        infer_expr(b, e->u.ternary.else_branch, NULL));
            V out = tempv(b, want == RK_OBJ ? RK_OBJ : want);
            s32 jelse = emit(b, OP_JMPIFNOT, RK_I64, ct, 0, 0, 0, 0, e->loc.line);
            V a = emit_expr(b, e->u.ternary.then_branch);
            emit_copy(b, out, a, e->loc.line);
            s32 jend = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, e->loc.line);
            fn_code(b)->code[jelse].imm = fn_code(b)->n_code;
            V cv = emit_expr(b, e->u.ternary.else_branch);
            emit_copy(b, out, cv, e->loc.line);
            fn_code(b)->code[jend].imm = fn_code(b)->n_code;
            return out; }
        case AST_CALL:
            return emit_call(b, e);
        case AST_INDEX: {
            if (e->u.index.is_slice) { BAIL(b, "slice expression"); return (V){ RK_OBJ, 0 }; }
            V obj = emit_expr(b, e->u.index.obj);
            V idx = emit_expr(b, e->u.index.index);
            /* typed list element when the slot annotation says so */
            if (e->u.index.obj->kind == AST_NAME) {
                Slot *s = slot_of(b, e->u.index.obj->u.name.name);
                if (s && s->elem >= 0 && s->k == RK_OBJ) {
                    s32 ir = idx.k == RK_I64 ? idx.r : -1;
                    if (ir < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, idx.r, 0, 0, 0, e->loc.line); ir = t.r; }
                    V o = tempv(b, (IrRegKind)s->elem);
                    IrOp code = s->elem == RK_I64 ? OP_GET_LIST_I : s->elem == RK_F64 ? OP_GET_LIST_F : OP_GET_LIST_O;
                    emit(b, code, (u8)s->elem, o.r, obj.r, ir, 0, 0, e->loc.line);
                    return o;
                }
            }
            /* INDEX_DYN reads both operands from OBJ registers */
            { s32 io = idx.r;
              if (idx.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, idx.k, t, idx.r, 0, 0, 0, e->loc.line); io = t; }
              V o = tempv(b, RK_OBJ);
              emit(b, OP_INDEX_DYN, RK_OBJ, o.r, obj.r, io, 0, 0, e->loc.line);
              return o; }
            }
        case AST_ATTR: {
            /* v1.13.0 Phase B: attribute read - exact evaluator semantics */
            V recv = emit_expr(b, e->u.attr.obj);
            if (recv.k != RK_OBJ) { BAIL(b, "attribute receiver is not an object"); return (V){ RK_OBJ, 0 }; }
            s32 mi = intern_name(b, e->u.attr.attr);
            V out = tempv(b, RK_OBJ);
            emit(b, OP_GET_ATTR, RK_OBJ, out.r, recv.r, mi, 0, 0, e->loc.line);
            return out;
        }
        default:
            BAIL(b, "unsupported expression kind");
            return (V){ RK_OBJ, 0 };
    }
}

/* Copy r into out (both live). */
static void emit_copy(Builder *b, V out, V r, int line) {
    if (out.k == r.k && out.k != RK_OBJ) {
        IrOp mv = out.k == RK_F64 ? OP_MOV : OP_MOV;
        emit(b, mv, (u8)out.k, out.r, r.r, 0, 0, 0, line);
    } else if (out.k == RK_OBJ && r.k == RK_OBJ) {
        emit(b, OP_MOV, RK_OBJ, out.r, r.r, 0, 0, 0, line);
    } else if (out.k == RK_OBJ) {
        emit(b, OP_BOX, (u8)r.k, out.r, r.r, 0, 0, 0, line);
    } else {
        emit(b, OP_UNBOX, (u8)out.k, out.r, r.r, 0, 0, 0, line);
    }
}

/* Forward decls used earlier. */
static IrFunc *fn_code(Builder *b) { return b->fn; }

/* ---- calls ---- */
static V emit_call(Builder *b, AstNode *e) {
    AstNode *callee = e->u.call.callee;
    int line = e->loc.line;

    /* keyword args or too many args -> dynamic fallback (whole function bails) */
    if (e->u.call.kw_count > 0 || e->u.call.arg_count > 62) { BAIL(b, "keyword arguments"); return (V){ RK_OBJ, 0 }; }

    if (callee->kind == AST_NAME) {
        const char *nm = callee->u.name.name;
        /* calling a local slot's value (higher-order functions, lambdas) */
        Slot *sl = slot_of(b, nm);
        if (sl && sl->k == RK_OBJ) {
            s32 argc = (s32)e->u.call.arg_count;
            s32 base = b->n_o + b->t_o;
            b->t_o += argc > 0 ? argc : 1;
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                V a = emit_expr(b, e->u.call.args[i]);
                if (a.k != RK_OBJ) emit(b, OP_BOX, (u8)a.k, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
                else emit(b, OP_MOV, RK_OBJ, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
            }
            if (argc == 0) base = 0;
            V out = tempv(b, RK_OBJ);
            emit(b, OP_CALL_DYN, RK_OBJ, out.r, sl->idx, argc, base, 0, line);
            return out;
        }
        /* builtin? resolve the C function pointer at build time */
        SxlBuiltinFn bi = sxl_rt_builtin_lookup(nm);
        if (bi) {
            s32 argc = (s32)e->u.call.arg_count;
            /* contiguous arg window: reserve first, stage after evaluating */
            s32 base = b->n_o + b->t_o;
            b->t_o += argc > 0 ? argc : 1;
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                V a = emit_expr(b, e->u.call.args[i]);
                if (a.k != RK_OBJ) emit(b, OP_BOX, (u8)a.k, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
                else emit(b, OP_MOV, RK_OBJ, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
            }
            if (argc == 0) base = 0;
            V out = tempv(b, RK_OBJ);
            s32 bi_idx = intern_builtin(b, nm, bi);
            emit(b, OP_CALL_BUILTIN, RK_OBJ, out.r, bi_idx, argc, base, 0, line);
            return out;
        }
        /* user function: direct call when already compiled, dynamic
         * global-name call otherwise (patched later by the registry) */
        s32 argc = (s32)e->u.call.arg_count;
        s32 base = b->n_o + b->t_o;
        b->t_o += argc > 0 ? argc : 1;
        for (size_t i = 0; i < e->u.call.arg_count; i++) {
            V a = emit_expr(b, e->u.call.args[i]);
            if (a.k != RK_OBJ) emit(b, OP_BOX, (u8)a.k, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
            else emit(b, OP_MOV, RK_OBJ, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
        }
        if (argc == 0) base = 0;
        V out = tempv(b, RK_OBJ);
        s32 fn_idx = sxl_vm_registry_index(nm);
        if (fn_idx >= 0) {
            emit(b, OP_CALL_USER, RK_OBJ, out.r, fn_idx, argc, base, 0, line);
        } else {
            s32 ni = intern_name(b, nm);
            emit(b, OP_CALL_GNAME, RK_OBJ, out.r, ni, argc, base, 0, line);
        }
        /* known typed return -> unbox into a typed temp */
        IrRegKind rk = retmap_get(nm);
        if (rk == RK_I64 || rk == RK_F64) {
            V t = tempv(b, rk);
            emit(b, OP_UNBOX, (u8)rk, t.r, out.r, 0, 0, 0, line);
            return t;
        }
        return out;
    }

    if (callee->kind == AST_ATTR) {
        /* list.append(v) keeps its dedicated fast path; every other
         * attribute call lowers to GET_ATTR + CALL_DYN, which route
         * through the exact dynamic-call machinery the evaluator uses
         * (sxl_rt_call_value handles bound methods, self prepending,
         * classes and builtins identically). */
        if (strcmp(callee->u.attr.attr, "append") == 0 && e->u.call.arg_count == 1) {
            V recv = emit_expr(b, callee->u.attr.obj);
            if (recv.k != RK_OBJ) { BAIL(b, "append receiver is not an object"); return (V){ RK_OBJ, 0 }; }
            V a = emit_expr(b, e->u.call.args[0]);
            s32 item = a.r;
            if (a.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)a.k, t, a.r, 0, 0, 0, line); item = t; }
            emit(b, OP_APPEND, RK_OBJ, recv.r, item, 0, 0, 0, line);
            V out = tempv(b, RK_OBJ);
            SxlValue none = {0}; none.kind = VAL_NONE;
            s32 c = intern_const(b, none);
            emit(b, OP_LDC_OBJ, RK_OBJ, out.r, c, 0, 0, 0, line);
            return out;
        }
        V recv = emit_expr(b, callee->u.attr.obj);
        if (recv.k != RK_OBJ) { BAIL(b, "attribute call receiver is not an object"); return (V){ RK_OBJ, 0 }; }
        s32 mi = intern_name(b, callee->u.attr.attr);
        /* reserve the consecutive objreg window FIRST so argument
         * evaluation (which bumps the temp counters) can never collide
         * with the call's argbase region */
        s32 argc = (s32)e->u.call.arg_count;
        if (argc > 32) { BAIL(b, "too many call arguments"); return (V){ RK_OBJ, 0 }; }
        s32 argbase = b->n_o;
        b->n_o += argc;
        for (s32 i = 0; i < argc; i++) {
            V av = emit_expr(b, e->u.call.args[i]);
            s32 vo = av.r;
            if (av.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)av.k, t, av.r, 0, 0, 0, line); vo = t; }
            if (vo != argbase + i) {
                V srcv = { RK_OBJ, vo }, dstv = { RK_OBJ, argbase + i };
                emit(b, OP_MOV, RK_OBJ, dstv.r, srcv.r, 0, 0, 0, line);
            }
        }
        /* OP_CALL_METHOD: exact evaluator dispatch (instance callables via
         * sxl_rt_call_value, core-type builtins via sxl_rt_core_method) */
        s64 packed = ((s64)mi << 20) | (s64)argbase;
        V out = tempv(b, RK_OBJ);
        emit(b, OP_CALL_METHOD, RK_OBJ, out.r, recv.r, argc, packed, 0, line);
        return out;
    }

    BAIL(b, "unsupported call form");
    return (V){ RK_OBJ, 0 };
}

/* ---- statements ---- */
static void emit_block_stmts(Builder *b, AstBlock *blk);

static void emit_assign_to(Builder *b, AstNode *target, V val, int line) {
    if (target->kind == AST_NAME) {
        Slot *s = slot_of(b, target->u.name.name);
        if (!s) {
            /* v1.13.0 Phase B: only module-level statements bind globals.
             * Inside a function the evaluator creates a NEW local on
             * assignment to an unbound name; we cannot add named slots
             * after register assignment, so that shape keeps bailing
             * rather than silently diverging. */
            if (!b->is_top || !sxl_ir_name_is_global(target->u.name.name)) { BAIL(b, "assignment to unknown local"); return; }
            s32 ni = intern_name(b, target->u.name.name);
            s32 vo = val.r;
            if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, 0, 0, line); vo = t; }
            /* OP_SET_GLOBAL: a = value register, b = name index */
            emit(b, OP_SET_GLOBAL, RK_OBJ, vo, ni, 0, 0, 0, line);
            return;
        }
        V dst = { s->k, s->idx };
        emit_copy(b, dst, val, line);
        return;
    }
    if (target->kind == AST_ATTR) {
        /* v1.13.0 Phase B: obj.attr = v - instances only, like the evaluator */
        V obj = emit_expr(b, target->u.attr.obj);
        if (obj.k != RK_OBJ) { BAIL(b, "attribute assignment receiver is not an object"); return; }
        s32 mi = intern_name(b, target->u.attr.attr);
        s32 vo = val.r;
        if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, 0, 0, line); vo = t; }
        emit(b, OP_SET_ATTR, RK_OBJ, obj.r, mi, vo, 0, 0, line);
        return;
    }
    if (target->kind == AST_INDEX && !target->u.index.is_slice) {
        V obj = emit_expr(b, target->u.index.obj);
        V idx = emit_expr(b, target->u.index.index);
        /* typed list store */
        if (target->u.index.obj->kind == AST_NAME) {
            Slot *s = slot_of(b, target->u.index.obj->u.name.name);
            if (s && s->elem >= 0 && s->k == RK_OBJ && obj.k == RK_OBJ) {
                s32 ir = idx.k == RK_I64 ? idx.r : -1;
                if (ir < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, idx.r, 0, 0, 0, line); ir = t.r; }
                IrOp code = s->elem == RK_I64 ? OP_SET_LIST_I : s->elem == RK_F64 ? OP_SET_LIST_F : OP_SET_LIST_O;
                if (val.k == (IrRegKind)s->elem || s->elem == RK_OBJ) {
                    emit(b, code, (u8)s->elem, obj.r, ir, val.r, 0, 0, line);
                } else {
                    s32 t = tempv(b, (IrRegKind)s->elem).r;
                    emit(b, val.k == RK_OBJ ? OP_UNBOX : OP_BOX, (u8)s->elem, t, val.r, 0, 0, 0, line);
                    emit(b, code, (u8)s->elem, obj.r, ir, t, 0, 0, line);
                }
                return;
            }
        }
        /* generic indexed store */
        s32 vo = val.r; if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, 0, 0, line); vo = t; }
        s32 io = idx.r; if (idx.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)idx.k, t, idx.r, 0, 0, 0, line); io = t; }
        emit(b, OP_SET_INDEX_DYN, RK_OBJ, obj.r, io, vo, 0, 0, line);
        return;
    }
    b->failed = true;
}

static void push_loop(Builder *b) { b->loop_depth++; b->brk_len[b->loop_depth] = 0; b->cnt_len[b->loop_depth] = 0; }
static void pop_loop(Builder *b, s32 brk_target, s32 cnt_target) {
    IrInstr *code = b->fn->code;
    for (int i = 0; i < b->brk_len[b->loop_depth]; i++) code[b->brk_stack[b->loop_depth][i]].imm = brk_target;
    for (int i = 0; i < b->cnt_len[b->loop_depth]; i++) code[b->cnt_stack[b->loop_depth][i]].imm = cnt_target;
    b->loop_depth--;
}
static void mark_break(Builder *b, s32 jmp_pos) {
    if (b->brk_len[b->loop_depth] < 16) b->brk_stack[b->loop_depth][b->brk_len[b->loop_depth]++] = jmp_pos;
    else BAIL(b, "too many breaks in one loop");
}
static void mark_continue(Builder *b, s32 jmp_pos) {
    if (b->cnt_len[b->loop_depth] < 16) b->cnt_stack[b->loop_depth][b->cnt_len[b->loop_depth]++] = jmp_pos;
    else BAIL(b, "too many continues in one loop");
}

static void emit_stmt(Builder *b, AstNode *s) {
    if (b->failed || !s) return;
    switch (s->kind) {
        case AST_EXPR_STMT:
            if (s->u.block.body->count == 1)
                emit_expr(b, s->u.block.body->items[0]);
            break;
        case AST_ASSIGN: {
            if (s->u.assign.target->kind != AST_NAME && s->u.assign.target->kind != AST_INDEX) { BAIL(b, "attribute assignment"); return; }
            V v = emit_expr(b, s->u.assign.value);
            emit_assign_to(b, s->u.assign.target, v, s->loc.line);
            break; }
        case AST_AUGASSIGN: {
            BinOpKind op = s->u.augassign.op;
            AstNode *tgt = s->u.augassign.target;
            if (tgt->kind == AST_NAME) {
                Slot *sl = slot_of(b, tgt->u.name.name);
                if (!sl) {
                    /* v1.13.0 Phase B: x += v on a module-level binding,
                     * module statements only (see emit_assign_to). */
                    if (!b->is_top || !sxl_ir_name_is_global(tgt->u.name.name)) { BAIL(b, "compound assign to unknown local"); return; }
                    s32 ni = intern_name(b, tgt->u.name.name);
                    V gv = tempv(b, RK_OBJ);
                    emit(b, OP_GET_GLOBAL, RK_OBJ, gv.r, ni, 0, 0, 0, s->loc.line);
                    V rhs = emit_expr(b, s->u.augassign.value);
                    s32 ro = rhs.r;
                    if (rhs.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)rhs.k, t, rhs.r, 0, 0, 0, s->loc.line); ro = t; }
                    V out = tempv(b, RK_OBJ);
                    emit(b, OP_BIN_DYN, RK_OBJ, out.r, gv.r, ro, op, 0, s->loc.line);
                    /* OP_SET_GLOBAL: a = value register, b = name index */
                    emit(b, OP_SET_GLOBAL, RK_OBJ, out.r, ni, 0, 0, 0, s->loc.line);
                    return;
                }
                V cur = { sl->k, sl->idx };
                V rhs = emit_expr(b, s->u.augassign.value);
                if (cur.k == RK_OBJ || rhs.k == RK_OBJ) {
                    s32 lo = cur.r, ro = rhs.r;
                    if (cur.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)cur.k, t, cur.r, 0, 0, 0, s->loc.line); lo = t; }
                    if (rhs.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)rhs.k, t, rhs.r, 0, 0, 0, s->loc.line); ro = t; }
                    V out = tempv(b, RK_OBJ);
                    emit(b, OP_BIN_DYN, RK_OBJ, out.r, lo, ro, op, 0, s->loc.line);
                    V dst = { sl->k, sl->idx };
                    emit_copy(b, dst, out, s->loc.line);
                } else {
                    V out = tempv(b, cur.k);
                    IrOp code = op == BIN_ADD ? OP_ADD_I : op == BIN_SUB ? OP_SUB_I : op == BIN_MUL ? OP_MUL_I : OP_BIN_DYN;
                    if (cur.k == RK_F64) code = op == BIN_ADD ? OP_ADD_F : op == BIN_SUB ? OP_SUB_F : op == BIN_MUL ? OP_MUL_F : OP_BIN_DYN;
                    if (code == OP_BIN_DYN) { BAIL(b, "compound assign operator"); return; }
                    emit(b, code, (u8)cur.k, out.r, cur.r, rhs.r, 0, 0, s->loc.line);
                    V dst = { sl->k, sl->idx };
                    emit_copy(b, dst, out, s->loc.line);
                }
                return;
            }
            if (tgt->kind == AST_INDEX && !tgt->u.index.is_slice) {
                /* xs[i] op= v  ->  get, op, set */
                V obj = emit_expr(b, tgt->u.index.obj);
                V idx = emit_expr(b, tgt->u.index.index);
                V cur, rhs = emit_expr(b, s->u.augassign.value);
                if (obj.k == RK_OBJ) {
                    s32 io = idx.r;
                    if (idx.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, idx.k, t, idx.r, 0, 0, 0, s->loc.line); io = t; }
                    cur = tempv(b, RK_OBJ); emit(b, OP_INDEX_DYN, RK_OBJ, cur.r, obj.r, io, 0, 0, s->loc.line);
                    V out = tempv(b, RK_OBJ);
                    s32 ro = rhs.k == RK_OBJ ? rhs.r : -1;
                    if (ro < 0) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)rhs.k, t, rhs.r, 0, 0, 0, s->loc.line); ro = t; }
                    emit(b, OP_BIN_DYN, RK_OBJ, out.r, cur.r, ro, op, 0, s->loc.line);
                    emit(b, OP_SET_INDEX_DYN, RK_OBJ, obj.r, io, out.r, 0, 0, s->loc.line);
                    return;
                }
            }
            b->failed = true;
            break; }
        case AST_IF: {
            s32 ends[64]; int n_ends = 0;
            for (size_t ci = 0; ci < s->u.if_stmt.clause_count; ci++) {
                AstNode *cl = s->u.if_stmt.clauses[ci];
                V c = emit_expr(b, cl->u.ternary.cond);
                s32 ct = emit_truthy(b, c, cl->loc.line);
                s32 jnext = emit(b, OP_JMPIFNOT, RK_I64, ct, 0, 0, 0, 0, cl->loc.line);
                emit_block_stmts(b, (AstBlock *)cl->u.ternary.then_branch);
                ends[n_ends++] = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, cl->loc.line);
                fn_code(b)->code[jnext].imm = fn_code(b)->n_code;
                if (n_ends >= 64) { BAIL(b, "too many if-branches"); return; }
            }
            if (s->u.if_stmt.else_branch) emit_block_stmts(b, s->u.if_stmt.else_branch);
            s32 end = fn_code(b)->n_code;
            for (int i = 0; i < n_ends; i++) fn_code(b)->code[ends[i]].imm = end;
            break; }
        case AST_WHILE: {
            s32 cond_pc = fn_code(b)->n_code;
            push_loop(b);
            V c = emit_expr(b, s->u.while_stmt.cond);
            s32 ct = emit_truthy(b, c, s->u.while_stmt.cond->loc.line);
            s32 jend = emit(b, OP_JMPIFNOT, RK_I64, ct, 0, 0, 0, 0, s->loc.line);
            emit_block_stmts(b, s->u.while_stmt.body);
            emit(b, OP_JMP, RK_I64, 0, 0, 0, cond_pc, 0, s->loc.line);
            s32 end = fn_code(b)->n_code;
            fn_code(b)->code[jend].imm = end;
            pop_loop(b, end, cond_pc);
            break; }
        case AST_FOR: {
            /* for i in range(a, b[, step]) over typed i64 slots */
            AstNode *iter = s->u.for_stmt.iterable;
            if (!for_is_range(s) && s->u.for_stmt.target->kind == AST_NAME && !s->u.for_stmt.else_branch) {
                /* v1.13.0 Phase B: for v in <list/tuple/string> - lowered
                 * with OP_LEN + OP_INDEX_DYN, which carry the exact
                 * element-access semantics of the evaluator's iterator
                 * for those three kinds (dict/set iteration keeps
                 * bailing rather than silently diverging). */
                Slot *ti = slot_of(b, s->u.for_stmt.target->u.name.name);
                if (!ti || ti->k != RK_OBJ) { BAIL(b, "for target is not an object local"); return; }
                V src = emit_expr(b, iter);
                if (src.k != RK_OBJ) { BAIL(b, "for-in source is not an object"); return; }
                s32 lenr = tempv(b, RK_I64).r;
                emit(b, OP_LEN, RK_I64, lenr, src.r, 0, 0, 0, s->loc.line);
                s32 idxr = tempv(b, RK_I64).r;
                emit(b, OP_LDC_I, RK_I64, idxr, 0, 0, 0, 0, s->loc.line);
                s32 cond_pc = fn_code(b)->n_code;
                s32 cmp = tempv(b, RK_I64).r;
                emit(b, OP_LT_I, RK_I64, cmp, idxr, lenr, 0, 0, s->loc.line);
                s32 jend = emit(b, OP_JMPIFNOT, RK_I64, cmp, 0, 0, 0, 0, s->loc.line);
                push_loop(b);
                s32 ib = tempv(b, RK_OBJ).r;
                emit(b, OP_BOX, RK_I64, ib, idxr, 0, 0, 0, s->loc.line);
                s32 el = tempv(b, RK_OBJ).r;
                emit(b, OP_INDEX_DYN, RK_OBJ, el, src.r, ib, 0, 0, s->loc.line);
                V tdst = { RK_OBJ, ti->idx }, tsrc = { RK_OBJ, el };
                emit_copy(b, tdst, tsrc, s->loc.line);
                emit_block_stmts(b, s->u.for_stmt.body);
                s32 incr = fn_code(b)->n_code;      /* continue lands here */
                s32 one = tempv(b, RK_I64).r;
                emit(b, OP_LDC_I, RK_I64, one, 0, 0, 1, 0, s->loc.line);
                emit(b, OP_ADD_I, RK_I64, idxr, idxr, one, 0, 0, s->loc.line);
                emit(b, OP_JMP, RK_I64, 0, 0, 0, cond_pc, 0, s->loc.line);
                s32 end_pc = fn_code(b)->n_code;
                fn_code(b)->code[jend].imm = end_pc;
                pop_loop(b, end_pc, incr);
                break;
            }
            if (iter->kind != AST_CALL || iter->u.call.callee->kind != AST_NAME ||
                strcmp(iter->u.call.callee->u.name.name, "range") != 0 ||
                s->u.for_stmt.else_branch || s->u.for_stmt.target->kind != AST_NAME ||
                iter->u.call.arg_count < 2 || iter->u.call.arg_count > 3) {
                BAIL(b, "for-in over non-literal range"); return;
            }
            Slot *ti = slot_of(b, s->u.for_stmt.target->u.name.name);
            if (!ti || ti->k != RK_I64) { BAIL(b, "for target is not an integer local"); return; }
            V begin = emit_expr(b, iter->u.call.args[0]);
            V endv  = emit_expr(b, iter->u.call.args[1]);
            /* step must be a literal for now */
            s64 step = 1;
            if (iter->u.call.arg_count == 3) {
                if (iter->u.call.args[2]->kind != AST_INT) { BAIL(b, "non-literal range step"); return; }
                step = iter->u.call.args[2]->u.integer.v;
            }
            s32 bg = begin.k == RK_I64 ? begin.r : -1;
            if (bg < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, begin.r, 0, 0, 0, s->loc.line); bg = t.r; }
            s32 en = endv.k == RK_I64 ? endv.r : -1;
            if (en < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, endv.r, 0, 0, 0, s->loc.line); en = t.r; }
            emit(b, OP_MOV, RK_I64, ti->idx, bg, 0, 0, 0, s->loc.line);
            s32 cond_pc = fn_code(b)->n_code;
            s32 cmp = tempv(b, RK_I64).r;
            if (step > 0) emit(b, OP_LT_I, RK_I64, cmp, ti->idx, en, 0, 0, s->loc.line);
            else          emit(b, OP_GT_I, RK_I64, cmp, ti->idx, en, 0, 0, s->loc.line);
            s32 jend = emit(b, OP_JMPIFNOT, RK_I64, cmp, 0, 0, 0, 0, s->loc.line);
            push_loop(b);
            emit_block_stmts(b, s->u.for_stmt.body);
            s32 incr = fn_code(b)->n_code;      /* continue lands here */
            s32 stp = tempv(b, RK_I64).r;
            emit(b, OP_LDC_I, RK_I64, stp, 0, 0, step, 0, s->loc.line);
            emit(b, OP_ADD_I, RK_I64, ti->idx, ti->idx, stp, 0, 0, s->loc.line);
            emit(b, OP_JMP, RK_I64, 0, 0, 0, cond_pc, 0, s->loc.line);
            s32 end_pc = fn_code(b)->n_code;
            fn_code(b)->code[jend].imm = end_pc;
            pop_loop(b, end_pc, incr);
            break; }
        case AST_RETURN: {
            if (!s->u.ret.value) { emit(b, OP_RET, IR_RET_NONE, 0, 0, 0, 0, 0, s->loc.line); return; }
            V v = emit_expr(b, s->u.ret.value);
            if (b->ret_kind == RK_I64) {
                if (v.k == RK_OBJ) { s32 t = tempv(b, RK_I64).r; emit(b, OP_UNBOX, RK_I64, t, v.r, 0, 0, 0, s->loc.line); emit(b, OP_RET, RK_I64, t, 0, 0, 0, 0, s->loc.line); }
                else if (v.k == RK_F64) { BAIL(b, "float returned from integer function"); return; }
                else emit(b, OP_RET, RK_I64, v.r, 0, 0, 0, 0, s->loc.line);
            } else if (b->ret_kind == RK_F64) {
                if (v.k == RK_OBJ) { s32 t = tempv(b, RK_F64).r; emit(b, OP_UNBOX, RK_F64, t, v.r, 0, 0, 0, s->loc.line); emit(b, OP_RET, RK_F64, t, 0, 0, 0, 0, s->loc.line); }
                else if (v.k == RK_I64) { s32 t = tempv(b, RK_F64).r; emit(b, OP_I2F, RK_F64, t, v.r, 0, 0, 0, s->loc.line); emit(b, OP_RET, RK_F64, t, 0, 0, 0, 0, s->loc.line); }
                else emit(b, OP_RET, RK_F64, v.r, 0, 0, 0, 0, s->loc.line);
            } else {
                s32 o = v.r;
                if (v.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)v.k, t, v.r, 0, 0, 0, s->loc.line); o = t; }
                emit(b, OP_RET, RK_OBJ, o, 0, 0, 0, 0, s->loc.line);
            }
            break; }
        case AST_PASS: break;
        case AST_BREAK: { s32 j = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, s->loc.line); mark_break(b, j); break; }
        case AST_CONTINUE: { s32 j = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, s->loc.line); mark_continue(b, j); break; }
        default:
            BAIL(b, "unsupported statement kind (class/import/try/...)");
            break;
    }
}

static void emit_block_stmts(Builder *b, AstBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) emit_stmt(b, blk->items[i]);
}

/* ---- entry ---- */
/* v1.13.0 Phase B: names bound at MODULE level. The evaluator runs
 * module statements with locals == globals, so these names (and only
 * these) are safe to lower to OP_GET_GLOBAL / OP_SET_GLOBAL; a function
 * referencing anything else is a closure capture and must keep bailing -
 * silently wrong output is worse than an honest rejection. */
static char **g_mod_globals; static int g_mod_gn, g_mod_gcap;
static void mod_global_add(const char *name) {
    for (int i = 0; i < g_mod_gn; i++) if (strcmp(g_mod_globals[i], name) == 0) return;
    if (g_mod_gn >= g_mod_gcap) { g_mod_gcap = g_mod_gcap ? g_mod_gcap * 2 : 32; g_mod_globals = realloc(g_mod_globals, (size_t)g_mod_gcap * sizeof(char *)); }
    g_mod_globals[g_mod_gn++] = strdup(name);
}
bool sxl_ir_name_is_global(const char *name) {
    for (int i = 0; i < g_mod_gn; i++) if (strcmp(g_mod_globals[i], name) == 0) return true;
    return false;
}
static void scan_globals_block(AstBlock *blk);

static void scan_globals_stmt(AstNode *s) {
    if (!s) return;
    switch (s->kind) {
        case AST_ASSIGN:
            if (s->u.assign.target->kind == AST_NAME) mod_global_add(s->u.assign.target->u.name.name);
            break;
        case AST_AUGASSIGN:
            if (s->u.augassign.target->kind == AST_NAME) mod_global_add(s->u.augassign.target->u.name.name);
            break;
        case AST_FOR:
            if (s->u.for_stmt.target->kind == AST_NAME) mod_global_add(s->u.for_stmt.target->u.name.name);
            scan_globals_block(s->u.for_stmt.body);
            break;
        case AST_WHILE:
            scan_globals_block(s->u.while_stmt.body);
            break;
        case AST_IF: {
            for (size_t i = 0; i < s->u.if_stmt.clause_count; i++)
                scan_globals_block((AstBlock *)s->u.if_stmt.clauses[i]->u.ternary.then_branch);
            scan_globals_block(s->u.if_stmt.else_branch);
            break; }
        default: break;
    }
}
static void scan_globals_block(AstBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) scan_globals_stmt(blk->items[i]);
}

void sxl_ir_program_scan(AstBlock *prog) {
    g_retn = 0;
    g_mod_gn = 0;
    if (!prog) return;
    scan_globals_block(prog);   /* module-level bindings (funcs skipped) */
    for (size_t i = 0; i < prog->count; i++) {
        AstNode *s = prog->items[i];
        if (s->kind != AST_FUNC) continue;
        IrRegKind k = RK_OBJ;
        if (s->u.func.return_type) {
            SxlTypeArena ta; sxl_type_arena_init(&ta);
            bool ok = false; char *err = NULL;
            SxlType *t = sxl_type_from_ast(&ta, s->u.func.return_type, &ok, &err);
            if (err) free(err);
            if (ok && t) {
                switch (t->kind) {
                    case SXLT_I8: case SXLT_I16: case SXLT_I32: case SXLT_I64:
                    case SXLT_U8: case SXLT_U16: case SXLT_U32: case SXLT_U64:
                    case SXLT_BOOL: k = RK_I64; break;
                    case SXLT_F32: case SXLT_F64: k = RK_F64; break;
                    default: k = RK_OBJ;
                }
            }
            sxl_type_arena_free(&ta);
        }
        retmap_add(s->u.func.name, k);
    }
}

IrFunc *sxl_ir_build_func(AstNode *func_node) {
    if (!func_node || func_node->kind != AST_FUNC) return NULL;
    if (!sxl_vm_enabled) return NULL;
    if (func_node->u.func.is_async) return NULL;
    /* default parameters and closures are interpreter territory for now */
    for (size_t i = 0; i < func_node->u.func.param_count; i++)
        if (func_node->u.func.defaults[i]) return NULL;

    Builder b; memset(&b, 0, sizeof(b));
    b.fname = func_node->u.func.name;
    b.fn = calloc(1, sizeof(IrFunc));
    b.fn->name = strdup(func_node->u.func.name);
    b.ret_kind = retmap_get(func_node->u.func.name);
    b.fn->ret_kind = b.ret_kind;

    /* parameters */
    b.fn->n_params = (s32)func_node->u.func.param_count;
    b.fn->param_kinds = calloc(b.fn->n_params ? b.fn->n_params : 1, sizeof(IrRegKind));
    sxl_type_arena_init(&b.types); b.have_types = true;
    for (size_t i = 0; i < func_node->u.func.param_count; i++) {
        IrRegKind k = RK_OBJ;
        if (func_node->u.func.param_types[i])
            k = annot_to_kind(&b, func_node->u.func.param_types[i], NULL);
        b.fn->param_kinds[i] = k;
        /* a parameter is a named slot in its kind's register file */
        if (b.n_slots >= b.cap_slots) { b.cap_slots = b.cap_slots ? b.cap_slots * 2 : 16; b.slots = realloc(b.slots, b.cap_slots * sizeof(Slot)); }
        b.slots[b.n_slots++] = (Slot){ strdup(func_node->u.func.params[i]), k, -1, -1 };
    }
    /* collect locals (pass 1) */
    collect_block(&b, func_node->u.func.body);
    if (b.failed) goto bail;

    /* assign register indices per kind, in discovery order */
    s32 ci = 0, cf = 0, co = 0;
    for (s32 i = 0; i < b.n_slots; i++) {
        switch (b.slots[i].k) {
            case RK_I64: b.slots[i].idx = ci++; break;
            case RK_F64: b.slots[i].idx = cf++; break;
            default:     b.slots[i].idx = co++; break;
        }
    }
    b.n_i = ci; b.n_f = cf; b.n_o = co;
    b.fn->n_i64 = ci; b.fn->n_f64 = cf; b.fn->n_obj = co;

    /* lower (pass 2) */
    emit_block_stmts(&b, func_node->u.func.body);
    if (b.failed) goto bail;
    /* implicit `return None` */
    emit(&b, OP_RET, IR_RET_NONE, 0, 0, 0, 0, 0, func_node->loc.line);

    b.fn->n_i64 = b.n_i + b.t_i;
    b.fn->n_f64 = b.n_f + b.t_f;
    b.fn->n_obj = b.n_o + b.t_o;
    b.fn->n_const_i = b.n_ic;
    b.fn->const_i_vals = malloc(b.n_ic ? b.n_ic * sizeof(s64) : 1);
    b.fn->const_i_regs = malloc(b.n_ic ? b.n_ic * sizeof(s32) : 1);
    for (s32 i = 0; i < b.n_ic; i++) {
        b.fn->const_i_vals[i] = b.ic[i].v;
        b.fn->const_i_regs[i] = b.ic[i].r;
    }
    sxl_type_arena_free(&b.types);
    if (!getenv("SXL_NO_OPT")) sxl_ir_opt(b.fn);
    sxl_vm_registry_add(b.fn);
    return b.fn;

bail:
    sxl_ir_last_bail_fn = b.fname;
    sxl_ir_last_bail_why = b.fail_why ? b.fail_why : "?";
    if (sxl_ir_stats)
        fprintf(stderr, "[ir] %s: not compiled - %s\n", b.fname, b.fail_why ? b.fail_why : "?");
    if (b.have_types) sxl_type_arena_free(&b.types);
    free(b.fn->name); free(b.fn->code); free(b.fn->consts);
    for (s32 i = 0; i < b.fn->n_names; i++) free(b.fn->names[i]);
    free(b.fn->names);
    for (s32 i = 0; i < b.fn->n_builtins; i++) free(b.fn->builtins[i].name);
    free(b.fn->builtins);
    free(b.fn->param_kinds);
    free(b.fn);
    for (s32 i = 0; i < b.n_slots; i++) free(b.slots[i].name);
    free(b.slots);
    return NULL;
}


/* ---- v1.12.0: top-level program lowering ----
 * `sxl run` always executes top-level statements on the tree-walking
 * evaluator; the AOT compiler has no evaluator, so the program's
 * top-level statements are lowered into a synthetic zero-parameter
 * function (`__top__`) by the same builder. Function definitions are
 * lowered separately; anything else the IR cannot express (class defs,
 * imports, ...) bails and `sxl build` rejects the program with the
 * reason - it never falls back to another backend. */
const char *sxl_ir_last_bail_fn  = NULL;
const char *sxl_ir_last_bail_why = NULL;

IrFunc *sxl_ir_build_top(AstBlock *prog) {
    if (!sxl_vm_enabled) return NULL;
    /* filter out function definitions; everything else stays */
    AstBlock filtered = {0};
    for (size_t i = 0; i < prog->count; i++)
        if (prog->items[i]->kind != AST_FUNC) {
            if (filtered.count >= filtered.capacity) {
                filtered.capacity = filtered.capacity ? filtered.capacity * 2 : 16;
                filtered.items = realloc(filtered.items, filtered.capacity * sizeof(AstNode *));
            }
            filtered.items[filtered.count++] = prog->items[i];
        }

    Builder b; memset(&b, 0, sizeof(b));
    b.fname = "__top__";
    b.is_top = true;
    b.fn = calloc(1, sizeof(IrFunc));
    b.fn->name = strdup("__top__");
    b.ret_kind = RK_OBJ;
    b.fn->ret_kind = RK_OBJ;
    b.fn->n_params = 0;
    b.fn->param_kinds = calloc(1, sizeof(IrRegKind));
    sxl_type_arena_init(&b.types); b.have_types = true;

    collect_block(&b, &filtered);
    if (!b.failed) {
        /* assign register indices per kind, in discovery order - same as
         * sxl_ir_build_func; without this every slot keeps idx -1 and the
         * emitted code indexes garbage registers */
        s32 ci = 0, cf = 0, co = 0;
        for (s32 i = 0; i < b.n_slots; i++) {
            switch (b.slots[i].k) {
                case RK_I64: b.slots[i].idx = ci++; break;
                case RK_F64: b.slots[i].idx = cf++; break;
                default:     b.slots[i].idx = co++; break;
            }
        }
        b.n_i = ci; b.n_f = cf; b.n_o = co;
        emit_block_stmts(&b, &filtered);
    }
    free(filtered.items);
    if (b.failed) {
        sxl_ir_last_bail_fn = "__top__";
        sxl_ir_last_bail_why = b.fail_why ? b.fail_why : "unsupported top-level statement";
        sxl_type_arena_free(&b.types);
        free(b.fn->name); free(b.fn->code); free(b.fn->consts);
        for (s32 i = 0; i < b.fn->n_names; i++) free(b.fn->names[i]);
        free(b.fn->names);
        for (s32 i = 0; i < b.fn->n_builtins; i++) free(b.fn->builtins[i].name);
        free(b.fn->builtins);
        free(b.fn->param_kinds);
        free(b.fn);
        for (s32 i = 0; i < b.n_slots; i++) free(b.slots[i].name);
        free(b.slots);
        return NULL;
    }
    emit(&b, OP_RET, IR_RET_NONE, 0, 0, 0, 0, 0, 1);
    b.fn->n_i64 = b.n_i + b.t_i;
    b.fn->n_f64 = b.n_f + b.t_f;
    b.fn->n_obj = b.n_o + b.t_o;
    b.fn->n_const_i = b.n_ic;
    b.fn->const_i_vals = malloc(b.n_ic ? b.n_ic * sizeof(s64) : 1);
    b.fn->const_i_regs = malloc(b.n_ic ? b.n_ic * sizeof(s32) : 1);
    for (s32 i = 0; i < b.n_ic; i++) {
        b.fn->const_i_vals[i] = b.ic[i].v;
        b.fn->const_i_regs[i] = b.ic[i].r;
    }
    sxl_type_arena_free(&b.types);
    if (!getenv("SXL_NO_OPT")) sxl_ir_opt(b.fn);
    sxl_vm_registry_add(b.fn);
    return b.fn;
}
