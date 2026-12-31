#include "ir.h"
#include "../semantic/rt_bridge.h"
#include "../semantic/type.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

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

void sxl_ir_program_scan(AstBlock *prog);

typedef struct {
    char      *name;
    IrRegKind  k;
    s32        idx;
    s8         elem;
    bool       bool_src;
} Slot;

typedef struct {
    IrFunc   *fn;
    Slot     *slots; s32 n_slots, cap_slots;
    IrRegKind ret_kind;
    bool      failed;
    const char *fail_why;
    const char *fname;
    s32 n_i, n_f, n_o;
    s32 t_i, t_f, t_o;
    s32 brk_stack[64][16]; s32 brk_len[64];
    s32 cnt_stack[64][16]; s32 cnt_len[64];
    int loop_depth;
    SxlTypeArena types;
    bool have_types;
    struct { s64 v; s32 r; } *ic; s32 n_ic, cap_ic;
    bool is_top;
    char **caps; s32 n_caps;
    struct { char *name; s32 reg; } *cells; s32 n_cells, cap_cells;
    AstBlock *own_body;
    s32 n_params_slots;
    AstBlock *prog_root;
    bool top_has_defs, top_has_dir;
    char **top_del; s32 n_top_del, cap_top_del;
    char **gdecl; s32 n_gdecl, cap_gdecl;
} Builder;


#define BAIL(b, why) do { if (!(b)->failed) { (b)->failed = true; (b)->fail_why = (why); } } while (0)

static void push_loop(Builder *b);
static void pop_loop(Builder *b, s32 brk_pc, s32 cnt_pc);
IrFunc *sxl_ir_build_func_caps(AstNode *func_node, char **caps_names, s32 n_caps);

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
            return RK_I64;
        case SXLT_BOOL:
            return RK_OBJ;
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
        case AST_INT: return RK_I64;
        case AST_BOOL: return RK_OBJ;
        case AST_FLOAT: return RK_F64;
        case AST_STRING: case AST_LIST: case AST_TUPLE: case AST_DICT:
        case AST_SET: case AST_FSTRING: case AST_LAMBDA:
        case AST_LISTCOMP: case AST_SETCOMP: case AST_SLICE:
            return RK_OBJ;
        case AST_NONE: return RK_OBJ;
        case AST_NAME: {
            Slot *s = slot_of(b, e->u.name.name);
            if (s) { if (elem_out) *elem_out = s->elem; return s->k; }
            return RK_OBJ;
        }
        case AST_BINOP: {
            if (e->u.binop.op == BIN_DIV) return RK_F64;
            if (e->u.binop.op == BIN_POW) return RK_OBJ;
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
            if (e->u.index.obj->kind == AST_NAME) {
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

static void collect_stmt(Builder *b, AstNode *s);
static void collect_block(Builder *b, AstBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) collect_stmt(b, blk->items[i]);
}
static bool expr_is_bool(Builder *b, const AstNode *e) {
    if (!e) return false;
    if (e->kind == AST_COMPARE) return true;
    if (e->kind == AST_UNARY) return e->u.unary.op == UN_NOT;
    if (e->kind == AST_NAME) {
        Slot *bs = slot_of(b, e->u.name.name);
        return bs && bs->bool_src;
    }
    if (e->kind == AST_TERNARY) {
        return expr_is_bool(b, e->u.ternary.then_branch)
            && expr_is_bool(b, e->u.ternary.else_branch);
    }
    return false;
}

static void pin_local(Builder *b, const char *name, IrRegKind k, s8 elem, bool bsrc) {
    Slot *s = slot_of(b, name);
    if (!s) {
        if (b->n_slots >= b->cap_slots) { b->cap_slots = b->cap_slots ? b->cap_slots * 2 : 16; b->slots = realloc(b->slots, b->cap_slots * sizeof(Slot)); }
        b->slots[b->n_slots++] = (Slot){ strdup(name), k, -1, -1, false };
        s = &b->slots[b->n_slots - 1];
    }
    s->k = merge_kind(s->k, k);
    if (elem < 0) s->elem = -1;
    else if (s->elem >= 0 && s->elem != elem) s->elem = -1;
    else if (s->elem < 0) s->elem = elem;
    s->bool_src = bsrc;
}
static bool top_del_has(Builder *b, const char *name) {
    for (s32 i = 0; i < b->n_top_del; i++)
        if (strcmp(b->top_del[i], name) == 0) return true;
    return false;
}

static void top_scan_stmts(Builder *b, AstBlock *blk);

static void top_scan_expr(Builder *b, AstNode *e) {
    if (!e) return;
    switch (e->kind) {
        case AST_LAMBDA: b->top_has_defs = true; break;
        case AST_CALL: {
            AstNode *cal = e->u.call.callee;
            if (cal && cal->kind == AST_NAME) {
                const char *nm = cal->u.name.name;
                if (strcmp(nm, "dir") == 0 || strcmp(nm, "globals") == 0 ||
                    strcmp(nm, "vars") == 0 || strcmp(nm, "locals") == 0)
                    b->top_has_dir = true;
            }
            top_scan_expr(b, e->u.call.callee);
            for (size_t i = 0; i < e->u.call.arg_count; i++)
                top_scan_expr(b, e->u.call.args[i]);
            break; }
        case AST_ASSIGN:
            top_scan_expr(b, e->u.assign.target);
            top_scan_expr(b, e->u.assign.value);
            break;
        case AST_AUGASSIGN:
            top_scan_expr(b, e->u.augassign.target);
            top_scan_expr(b, e->u.augassign.value);
            break;
        case AST_BINOP:
            top_scan_expr(b, e->u.binop.lhs);
            top_scan_expr(b, e->u.binop.rhs);
            break;
        case AST_LOGICAL:
            top_scan_expr(b, e->u.logical.lhs);
            top_scan_expr(b, e->u.logical.rhs);
            break;
        case AST_COMPARE:
            top_scan_expr(b, e->u.compare.lhs);
            top_scan_expr(b, e->u.compare.rhs);
            break;
        case AST_UNARY: top_scan_expr(b, e->u.unary.operand); break;
        case AST_TERNARY:
            top_scan_expr(b, e->u.ternary.cond);
            top_scan_expr(b, e->u.ternary.then_branch);
            top_scan_expr(b, e->u.ternary.else_branch);
            break;
        case AST_INDEX:
            top_scan_expr(b, e->u.index.obj);
            if (e->u.index.index) top_scan_expr(b, e->u.index.index);
            if (e->u.index.is_slice) {
                if (e->u.index.slice_start) top_scan_expr(b, e->u.index.slice_start);
                if (e->u.index.slice_stop) top_scan_expr(b, e->u.index.slice_stop);
                if (e->u.index.slice_step) top_scan_expr(b, e->u.index.slice_step);
            }
            break;
        case AST_ATTR: top_scan_expr(b, e->u.attr.obj); break;
        case AST_LIST: case AST_TUPLE: case AST_SET: case AST_FSTRING:
            for (size_t i = 0; i < e->u.list.count; i++)
                top_scan_expr(b, e->u.list.items[i]);
            break;
        case AST_DICT:
            for (size_t i = 0; i < e->u.dict.key_count; i++) {
                top_scan_expr(b, e->u.dict.keys[i]);
                top_scan_expr(b, e->u.dict.vals[i]);
            }
            break;
        case AST_LISTCOMP: case AST_SETCOMP:
            top_scan_expr(b, e->u.listcomp.target);
            top_scan_expr(b, e->u.listcomp.iter);
            if (e->u.listcomp.cond) top_scan_expr(b, e->u.listcomp.cond);
            top_scan_expr(b, e->u.listcomp.expr);
            break;
        case AST_MOVE: top_scan_expr(b, e->u.move_expr.expr); break;
        default: break;
    }
}

static void top_scan_stmts(Builder *b, AstBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) {
        AstNode *s = blk->items[i];
        if (!s) continue;
        switch (s->kind) {
            case AST_FUNC: b->top_has_defs = true; break;
            case AST_DELETE:
                for (size_t di = 0; di < s->u.names_list.name_count; di++) {
                    const char *nm = s->u.names_list.names[di];
                    if (top_del_has(b, nm)) continue;
                    if (b->n_top_del >= b->cap_top_del) {
                        b->cap_top_del = b->cap_top_del ? b->cap_top_del * 2 : 8;
                        b->top_del = realloc(b->top_del, (size_t)b->cap_top_del * sizeof(char *));
                    }
                    b->top_del[b->n_top_del++] = strdup(nm);
                }
                break;
            case AST_EXPR_STMT:
                for (size_t k = 0; k < s->u.block.body->count; k++)
                    top_scan_expr(b, s->u.block.body->items[k]);
                break;
            case AST_ASSIGN:
                top_scan_expr(b, s->u.assign.target);
                top_scan_expr(b, s->u.assign.value);
                break;
            case AST_AUGASSIGN:
                top_scan_expr(b, s->u.augassign.target);
                top_scan_expr(b, s->u.augassign.value);
                break;
            case AST_FOR:
                top_scan_expr(b, s->u.for_stmt.iterable);
                top_scan_stmts(b, s->u.for_stmt.body);
                top_scan_stmts(b, s->u.for_stmt.else_branch);
                break;
            case AST_WHILE:
                top_scan_expr(b, s->u.while_stmt.cond);
                top_scan_stmts(b, s->u.while_stmt.body);
                top_scan_stmts(b, s->u.while_stmt.else_branch);
                break;
            case AST_IF:
                for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
                    top_scan_expr(b, s->u.if_stmt.clauses[c]->u.ternary.cond);
                    top_scan_stmts(b, (AstBlock *)s->u.if_stmt.clauses[c]->u.ternary.then_branch);
                }
                top_scan_stmts(b, s->u.if_stmt.else_branch);
                break;
            case AST_RETURN: top_scan_expr(b, s->u.ret.value); break;
            case AST_RAISE: top_scan_expr(b, s->u.raise.exc); break;
            case AST_TRY:
                top_scan_stmts(b, (AstBlock *)s->u.try_stmt.try_body);
                for (size_t hi = 0; hi < s->u.try_stmt.handler_count; hi++)
                    top_scan_stmts(b, (AstBlock *)s->u.try_stmt.handlers[hi]->u.kwarg.value);
                top_scan_stmts(b, s->u.try_stmt.else_branch);
                top_scan_stmts(b, s->u.try_stmt.finally_branch);
                break;
            case AST_CLASS:
                for (size_t bi = 0; bi < s->u.class_def.base_count; bi++)
                    top_scan_expr(b, s->u.class_def.bases[bi]);
                top_scan_stmts(b, s->u.class_def.body);
                break;
            default: break;
        }
    }
}


static s32 g_lambda_seq = 0;
static AstNode *lambda_to_func(AstNode *lam) {
    if (!lam || lam->kind != AST_LAMBDA) return NULL;
    AstNode *fn = calloc(1, sizeof(AstNode));
    fn->kind = AST_FUNC;
    char nm[32];
    snprintf(nm, sizeof(nm), "__lambda_%d", ++g_lambda_seq);
    fn->u.func.name = strdup(nm);
    fn->u.func.name_len = strlen(nm);
    fn->u.func.params = lam->u.lambda.params;
    fn->u.func.param_count = lam->u.lambda.param_count;
    fn->u.func.vararg_index = -1;
    fn->u.func.param_cap = lam->u.lambda.param_cap;
    fn->u.func.defaults = lam->u.lambda.defaults;
    fn->u.func.is_async = false;
    AstNode *ret = calloc(1, sizeof(AstNode));
    ret->kind = AST_RETURN;
    ret->u.ret.value = lam->u.lambda.body;
    ret->loc = lam->loc;
    AstBlock *blk = calloc(1, sizeof(AstBlock));
    blk->items = calloc(1, sizeof(AstNode *));
    blk->items[0] = ret;
    blk->count = 1;
    fn->u.func.body = blk;
    fn->loc = lam->loc;
    return fn;
}
static void lambda_func_free(AstNode *fn) {
    if (!fn) return;
    free((void *)fn->u.func.name);
    free((void *)fn->u.func.body->items);
    free(fn->u.func.body);
    free(fn);
}
static bool gdecl_has(Builder *b, const char *name) {
    for (s32 i = 0; i < b->n_gdecl; i++)
        if (strcmp(b->gdecl[i], name) == 0) return true;
    return false;
}
static void gdecl_add(Builder *b, const char *name) {
    if (gdecl_has(b, name)) return;
    if (b->n_gdecl >= b->cap_gdecl) {
        b->cap_gdecl = b->cap_gdecl ? b->cap_gdecl * 2 : 8;
        b->gdecl = realloc(b->gdecl, (size_t)b->cap_gdecl * sizeof(char *));
    }
    b->gdecl[b->n_gdecl++] = strdup(name);
}
static void cell_mark(Builder *b, const char *name) {
    for (s32 i = 0; i < b->n_cells; i++)
        if (strcmp(b->cells[i].name, name) == 0) return;
    if (b->n_cells >= b->cap_cells) {
        b->cap_cells = b->cap_cells ? b->cap_cells * 2 : 8;
        b->cells = realloc(b->cells, (size_t)b->cap_cells * sizeof(*b->cells));
    }
    b->cells[b->n_cells].name = strdup(name);
    b->cells[b->n_cells].reg = -1;
    b->n_cells++;
}
static s32 cell_reg(Builder *b, const char *name) {
    for (s32 i = 0; i < b->n_cells; i++)
        if (strcmp(b->cells[i].name, name) == 0) return b->cells[i].reg;
    return -1;
}

static void collect_unpack_targets(Builder *b, AstNode *tgt) {
    if (b->failed || !tgt) return;
    if (tgt->kind == AST_NAME) {
        if (!gdecl_has(b, tgt->u.name.name))
            pin_local(b, tgt->u.name.name, RK_OBJ, -1, false);
        return;
    }
    if (tgt->kind == AST_LIST || tgt->kind == AST_TUPLE) {
        for (size_t i = 0; i < tgt->u.list.count; i++)
            collect_unpack_targets(b, tgt->u.list.items[i]);
    }
}

typedef struct { char **v; s32 n, cap; } NameSet;
static void scan_assigned_stmts(AstBlock *blk, NameSet *out);
static void ns_add(NameSet *s, const char *name) {
    for (s32 i = 0; i < s->n; i++) if (strcmp(s->v[i], name) == 0) return;
    if (s->n >= s->cap) { s->cap = s->cap ? s->cap * 2 : 16; s->v = realloc(s->v, (size_t)s->cap * sizeof(char *)); }
    s->v[s->n++] = strdup(name);
}
static bool ns_has(NameSet *s, const char *name) {
    for (s32 i = 0; i < s->n; i++) if (strcmp(s->v[i], name) == 0) return true;
    return false;
}
static void ns_free(NameSet *s) {
    for (s32 i = 0; i < s->n; i++) free(s->v[i]);
    free(s->v); s->v = NULL; s->n = s->cap = 0;
}
static NameSet g_gate_modules;

static void ns_add_target(NameSet *s, AstNode *t) {
    if (!t) return;
    if (t->kind == AST_NAME) { ns_add(s, t->u.name.name); return; }
    if (t->kind == AST_LIST || t->kind == AST_TUPLE)
        for (size_t i = 0; i < t->u.list.count; i++) ns_add_target(s, t->u.list.items[i]);
}
static void collect_bound_stmts(NameSet *bound, AstBlock *blk);
static void collect_bound_expr(NameSet *bound, AstNode *e) {
    if (!e) return;
    switch (e->kind) {
        case AST_ASSIGN: ns_add_target(bound, e->u.assign.target); collect_bound_expr(bound, e->u.assign.value); break;
        case AST_AUGASSIGN: ns_add_target(bound, e->u.augassign.target); collect_bound_expr(bound, e->u.augassign.value); break;
        case AST_BINOP: collect_bound_expr(bound, e->u.binop.lhs); collect_bound_expr(bound, e->u.binop.rhs); break;
        case AST_LOGICAL: collect_bound_expr(bound, e->u.logical.lhs); collect_bound_expr(bound, e->u.logical.rhs); break;
        case AST_COMPARE: collect_bound_expr(bound, e->u.compare.lhs); collect_bound_expr(bound, e->u.compare.rhs); break;
        case AST_UNARY: collect_bound_expr(bound, e->u.unary.operand); break;
        case AST_TERNARY:
            collect_bound_expr(bound, e->u.ternary.cond);
            collect_bound_expr(bound, e->u.ternary.then_branch);
            collect_bound_expr(bound, e->u.ternary.else_branch);
            break;
        case AST_CALL:
            collect_bound_expr(bound, e->u.call.callee);
            for (size_t i = 0; i < e->u.call.arg_count; i++) collect_bound_expr(bound, e->u.call.args[i]);
            break;
        case AST_INDEX:
            collect_bound_expr(bound, e->u.index.obj);
            if (e->u.index.index) collect_bound_expr(bound, e->u.index.index);
            if (e->u.index.is_slice) {
                if (e->u.index.slice_start) collect_bound_expr(bound, e->u.index.slice_start);
                if (e->u.index.slice_stop) collect_bound_expr(bound, e->u.index.slice_stop);
                if (e->u.index.slice_step) collect_bound_expr(bound, e->u.index.slice_step);
            }
            break;
        case AST_ATTR: collect_bound_expr(bound, e->u.attr.obj); break;
        case AST_LIST: case AST_TUPLE: case AST_SET: case AST_FSTRING:
            for (size_t i = 0; i < e->u.list.count; i++) collect_bound_expr(bound, e->u.list.items[i]);
            break;
        case AST_DICT:
            for (size_t i = 0; i < e->u.dict.key_count; i++) {
                collect_bound_expr(bound, e->u.dict.keys[i]);
                collect_bound_expr(bound, e->u.dict.vals[i]);
            }
            break;
        case AST_LISTCOMP: case AST_SETCOMP:
            ns_add_target(bound, e->u.listcomp.target);
            collect_bound_expr(bound, e->u.listcomp.iter);
            if (e->u.listcomp.cond) collect_bound_expr(bound, e->u.listcomp.cond);
            collect_bound_expr(bound, e->u.listcomp.expr);
            break;
        default: break;
    }
}
static void collect_bound_stmts(NameSet *bound, AstBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) {
        AstNode *s = blk->items[i];
        if (!s) continue;
        switch (s->kind) {
            case AST_EXPR_STMT:
                for (size_t k = 0; k < s->u.block.body->count; k++)
                    collect_bound_expr(bound, s->u.block.body->items[k]);
                break;
            case AST_ASSIGN: ns_add_target(bound, s->u.assign.target); collect_bound_expr(bound, s->u.assign.value); break;
            case AST_AUGASSIGN: ns_add_target(bound, s->u.augassign.target); collect_bound_expr(bound, s->u.augassign.value); break;
            case AST_FOR:
                ns_add_target(bound, s->u.for_stmt.target);
                collect_bound_expr(bound, s->u.for_stmt.iterable);
                collect_bound_stmts(bound, s->u.for_stmt.body);
                break;
            case AST_WHILE:
                collect_bound_expr(bound, s->u.while_stmt.cond);
                collect_bound_stmts(bound, s->u.while_stmt.body);
                break;
            case AST_IF:
                for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
                    collect_bound_expr(bound, s->u.if_stmt.clauses[c]->u.ternary.cond);
                    collect_bound_stmts(bound, (AstBlock *)s->u.if_stmt.clauses[c]->u.ternary.then_branch);
                }
                collect_bound_stmts(bound, s->u.if_stmt.else_branch);
                break;
            case AST_RETURN: if (s->u.ret.value) collect_bound_expr(bound, s->u.ret.value); break;
            case AST_FUNC: ns_add(bound, s->u.func.name); break;
            case AST_GLOBAL: case AST_NONLOCAL:
                for (size_t k = 0; k < s->u.names_list.name_count; k++)
                    ns_add(bound, s->u.names_list.names[k]);
                break;
            case AST_TRY:
                collect_bound_stmts(bound, (AstBlock *)s->u.try_stmt.try_body);
                for (size_t hi = 0; hi < s->u.try_stmt.handler_count; hi++)
                    collect_bound_stmts(bound, (AstBlock *)s->u.try_stmt.handlers[hi]->u.kwarg.value);
                collect_bound_stmts(bound, s->u.try_stmt.else_branch);
                break;
            default: break;
        }
    }
}
static void refs_expr(AstNode *e, NameSet *bound, NameSet *out);
static void refs_stmt(AstNode *s, NameSet *bound, NameSet *out);
static void refs_block(AstBlock *blk, NameSet *bound, NameSet *out) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) refs_stmt(blk->items[i], bound, out);
}
static void refs_name_read(const char *name, NameSet *bound, NameSet *out) {
    if (ns_has(bound, name)) return;
    if (sxl_ir_name_is_global(name)) return;
    if (sxl_rt_builtin_lookup(name) || sxl_rt_is_builtin_name(name)) return;
    if (!ns_has(out, name)) ns_add(out, name);
}
static void refs_expr(AstNode *e, NameSet *bound, NameSet *out) {
    if (!e) return;
    switch (e->kind) {
        case AST_NAME: refs_name_read(e->u.name.name, bound, out); break;
        case AST_ASSIGN: refs_expr(e->u.assign.value, bound, out); break;
        case AST_AUGASSIGN:
            if (e->u.augassign.target->kind == AST_NAME)
                refs_name_read(e->u.augassign.target->u.name.name, bound, out);
            refs_expr(e->u.augassign.value, bound, out);
            break;
        case AST_BINOP: refs_expr(e->u.binop.lhs, bound, out); refs_expr(e->u.binop.rhs, bound, out); break;
        case AST_LOGICAL: refs_expr(e->u.logical.lhs, bound, out); refs_expr(e->u.logical.rhs, bound, out); break;
        case AST_COMPARE: refs_expr(e->u.compare.lhs, bound, out); refs_expr(e->u.compare.rhs, bound, out); break;
        case AST_UNARY: refs_expr(e->u.unary.operand, bound, out); break;
        case AST_TERNARY:
            refs_expr(e->u.ternary.cond, bound, out);
            refs_expr(e->u.ternary.then_branch, bound, out);
            refs_expr(e->u.ternary.else_branch, bound, out);
            break;
        case AST_CALL:
            refs_expr(e->u.call.callee, bound, out);
            for (size_t i = 0; i < e->u.call.arg_count; i++) refs_expr(e->u.call.args[i], bound, out);
            break;
        case AST_INDEX:
            refs_expr(e->u.index.obj, bound, out);
            if (e->u.index.index) refs_expr(e->u.index.index, bound, out);
            if (e->u.index.is_slice) {
                if (e->u.index.slice_start) refs_expr(e->u.index.slice_start, bound, out);
                if (e->u.index.slice_stop) refs_expr(e->u.index.slice_stop, bound, out);
                if (e->u.index.slice_step) refs_expr(e->u.index.slice_step, bound, out);
            }
            break;
        case AST_ATTR: refs_expr(e->u.attr.obj, bound, out); break;
        case AST_LIST: case AST_TUPLE: case AST_SET: case AST_FSTRING:
            for (size_t i = 0; i < e->u.list.count; i++) refs_expr(e->u.list.items[i], bound, out);
            break;
        case AST_DICT:
            for (size_t i = 0; i < e->u.dict.key_count; i++) {
                refs_expr(e->u.dict.keys[i], bound, out);
                refs_expr(e->u.dict.vals[i], bound, out);
            }
            break;
        case AST_LISTCOMP: case AST_SETCOMP: {
            NameSet inner = {0};
            for (s32 i = 0; i < bound->n; i++) ns_add(&inner, bound->v[i]);
            if (e->u.listcomp.target->kind == AST_NAME)
                ns_add(&inner, e->u.listcomp.target->u.name.name);
            refs_expr(e->u.listcomp.iter, &inner, out);
            if (e->u.listcomp.cond) refs_expr(e->u.listcomp.cond, &inner, out);
            refs_expr(e->u.listcomp.expr, &inner, out);
            ns_free(&inner);
            break; }
        default: break;
    }
}
static void refs_stmt(AstNode *s, NameSet *bound, NameSet *out) {
    if (!s) return;
    switch (s->kind) {
        case AST_EXPR_STMT:
            for (size_t k = 0; k < s->u.block.body->count; k++)
                refs_expr(s->u.block.body->items[k], bound, out);
            break;
        case AST_ASSIGN:
            refs_expr(s->u.assign.value, bound, out);
            break;
        case AST_AUGASSIGN:
            if (s->u.augassign.target->kind == AST_NAME)
                refs_name_read(s->u.augassign.target->u.name.name, bound, out);
            refs_expr(s->u.augassign.value, bound, out);
            break;
        case AST_FOR:
            refs_expr(s->u.for_stmt.iterable, bound, out);
            refs_block(s->u.for_stmt.body, bound, out);
            break;
        case AST_WHILE:
            refs_expr(s->u.while_stmt.cond, bound, out);
            refs_block(s->u.while_stmt.body, bound, out);
            break;
        case AST_IF:
            for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
                refs_expr(s->u.if_stmt.clauses[c]->u.ternary.cond, bound, out);
                refs_block((AstBlock *)s->u.if_stmt.clauses[c]->u.ternary.then_branch, bound, out);
            }
            refs_block(s->u.if_stmt.else_branch, bound, out);
            break;
        case AST_RETURN: if (s->u.ret.value) refs_expr(s->u.ret.value, bound, out); break;
        case AST_TRY:
            refs_block((AstBlock *)s->u.try_stmt.try_body, bound, out);
            for (size_t hi = 0; hi < s->u.try_stmt.handler_count; hi++)
                refs_block((AstBlock *)s->u.try_stmt.handlers[hi]->u.kwarg.value, bound, out);
            refs_block(s->u.try_stmt.else_branch, bound, out);
            break;
        case AST_FUNC: {
            NameSet own2 = {0};
            for (size_t i = 0; i < s->u.func.param_count; i++) ns_add(&own2, s->u.func.params[i]);
            if (s->u.func.name) ns_add(&own2, s->u.func.name);
            collect_bound_stmts(&own2, s->u.func.body);
            NameSet assigned2 = {0};
            scan_assigned_stmts(s->u.func.body, &assigned2);
            for (s32 i = 0; i < assigned2.n; i++)
                if (ns_has(bound, assigned2.v[i]) && !ns_has(out, assigned2.v[i]))
                    ns_add(out, assigned2.v[i]);
            NameSet eff2 = {0};
            for (s32 i = 0; i < own2.n; i++)
                if (!ns_has(bound, own2.v[i])) ns_add(&eff2, own2.v[i]);
            refs_block(s->u.func.body, &eff2, out);
            NameSet pass2 = {0};
            for (s32 i = 0; i < own2.n; i++) ns_add(&pass2, own2.v[i]);
            for (s32 i = 0; i < bound->n; i++) ns_add(&pass2, bound->v[i]);
            for (size_t i = 0; i < s->u.func.body->count; i++) {
                AstNode *st = s->u.func.body->items[i];
                if (st && st->kind == AST_FUNC) refs_stmt(st, &pass2, out);
            }
            ns_free(&own2); ns_free(&assigned2); ns_free(&pass2); ns_free(&eff2);
            break; }
        case AST_GLOBAL: case AST_NONLOCAL: break;
        default: break;
    }
}
static void scan_assigned_expr(AstNode *e, NameSet *out);
static void scan_assigned_targets(AstNode *t, NameSet *out);
static void scan_assigned_expr(AstNode *e, NameSet *out) {
    if (!e) return;
    switch (e->kind) {
        case AST_ASSIGN: scan_assigned_targets(e->u.assign.target, out); scan_assigned_expr(e->u.assign.value, out); break;
        case AST_AUGASSIGN: scan_assigned_targets(e->u.augassign.target, out); scan_assigned_expr(e->u.augassign.value, out); break;
        case AST_BINOP: scan_assigned_expr(e->u.binop.lhs, out); scan_assigned_expr(e->u.binop.rhs, out); break;
        case AST_LOGICAL: scan_assigned_expr(e->u.logical.lhs, out); scan_assigned_expr(e->u.logical.rhs, out); break;
        case AST_COMPARE: scan_assigned_expr(e->u.compare.lhs, out); scan_assigned_expr(e->u.compare.rhs, out); break;
        case AST_UNARY: scan_assigned_expr(e->u.unary.operand, out); break;
        case AST_TERNARY:
            scan_assigned_expr(e->u.ternary.cond, out);
            scan_assigned_expr(e->u.ternary.then_branch, out);
            scan_assigned_expr(e->u.ternary.else_branch, out);
            break;
        case AST_CALL:
            scan_assigned_expr(e->u.call.callee, out);
            for (size_t i = 0; i < e->u.call.arg_count; i++) scan_assigned_expr(e->u.call.args[i], out);
            break;
        case AST_INDEX:
            scan_assigned_expr(e->u.index.obj, out);
            if (e->u.index.index) scan_assigned_expr(e->u.index.index, out);
            if (e->u.index.is_slice) {
                if (e->u.index.slice_start) scan_assigned_expr(e->u.index.slice_start, out);
                if (e->u.index.slice_stop) scan_assigned_expr(e->u.index.slice_stop, out);
                if (e->u.index.slice_step) scan_assigned_expr(e->u.index.slice_step, out);
            }
            break;
        case AST_ATTR: scan_assigned_expr(e->u.attr.obj, out); break;
        case AST_LIST: case AST_TUPLE: case AST_SET: case AST_FSTRING:
            for (size_t i = 0; i < e->u.list.count; i++) scan_assigned_expr(e->u.list.items[i], out);
            break;
        case AST_DICT:
            for (size_t i = 0; i < e->u.dict.key_count; i++) {
                scan_assigned_expr(e->u.dict.keys[i], out);
                scan_assigned_expr(e->u.dict.vals[i], out);
            }
            break;
        case AST_LISTCOMP: case AST_SETCOMP:
            scan_assigned_targets(e->u.listcomp.target, out);
            scan_assigned_expr(e->u.listcomp.iter, out);
            if (e->u.listcomp.cond) scan_assigned_expr(e->u.listcomp.cond, out);
            scan_assigned_expr(e->u.listcomp.expr, out);
            break;
        default: break;
    }
}
static void scan_assigned_targets(AstNode *t, NameSet *out) {
    if (!t) return;
    if (t->kind == AST_NAME) { if (!ns_has(out, t->u.name.name)) ns_add(out, t->u.name.name); return; }
    if (t->kind == AST_LIST || t->kind == AST_TUPLE)
        for (size_t i = 0; i < t->u.list.count; i++) scan_assigned_targets(t->u.list.items[i], out);
}
static void scan_assigned_stmts(AstBlock *blk, NameSet *out) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) {
        AstNode *s = blk->items[i];
        if (!s) continue;
        switch (s->kind) {
            case AST_EXPR_STMT:
                for (size_t k = 0; k < s->u.block.body->count; k++)
                    scan_assigned_expr(s->u.block.body->items[k], out);
                break;
            case AST_ASSIGN: scan_assigned_targets(s->u.assign.target, out); scan_assigned_expr(s->u.assign.value, out); break;
            case AST_AUGASSIGN: scan_assigned_targets(s->u.augassign.target, out); scan_assigned_expr(s->u.augassign.value, out); break;
            case AST_FOR:
                scan_assigned_targets(s->u.for_stmt.target, out);
                scan_assigned_expr(s->u.for_stmt.iterable, out);
                scan_assigned_stmts(s->u.for_stmt.body, out);
                break;
            case AST_WHILE:
                scan_assigned_expr(s->u.while_stmt.cond, out);
                scan_assigned_stmts(s->u.while_stmt.body, out);
                break;
            case AST_IF:
                for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
                    scan_assigned_expr(s->u.if_stmt.clauses[c]->u.ternary.cond, out);
                    scan_assigned_stmts((AstBlock *)s->u.if_stmt.clauses[c]->u.ternary.then_branch, out);
                }
                scan_assigned_stmts(s->u.if_stmt.else_branch, out);
                break;
            case AST_RETURN: if (s->u.ret.value) scan_assigned_expr(s->u.ret.value, out); break;
            case AST_LISTCOMP: case AST_SETCOMP: scan_assigned_expr(s, out); break;
            case AST_TRY:
                scan_assigned_stmts((AstBlock *)s->u.try_stmt.try_body, out);
                for (size_t hi = 0; hi < s->u.try_stmt.handler_count; hi++)
                    scan_assigned_stmts((AstBlock *)s->u.try_stmt.handlers[hi]->u.kwarg.value, out);
                scan_assigned_stmts(s->u.try_stmt.else_branch, out);
                break;
            default: break;
        }
    }
}

static void closure_capture_scan(AstNode *fn, NameSet *enclosing, NameSet *out) {
    NameSet always_local = {0};
    for (size_t i = 0; i < fn->u.func.param_count; i++) ns_add(&always_local, fn->u.func.params[i]);
    if (fn->u.func.name) ns_add(&always_local, fn->u.func.name);
    NameSet assigned = {0};
    scan_assigned_stmts(fn->u.func.body, &assigned);
    for (s32 i = 0; i < assigned.n; i++)
        if (ns_has(enclosing, assigned.v[i]) && !ns_has(out, assigned.v[i]))
            ns_add(out, assigned.v[i]);
    NameSet bound = {0};
    for (s32 i = 0; i < always_local.n; i++) ns_add(&bound, always_local.v[i]);
    for (s32 i = 0; i < assigned.n; i++)
        if (!ns_has(enclosing, assigned.v[i])) ns_add(&bound, assigned.v[i]);
    refs_block(fn->u.func.body, &bound, out);
    ns_free(&always_local); ns_free(&assigned); ns_free(&bound);
}

static void top_global_mirror(Builder *b, const char *name, s32 val_reg, int line) {
    if (!b->is_top) return;
    if (slot_of(b, name) && !b->top_has_defs && !b->top_has_dir &&
        !top_del_has(b, name)) return;
    s32 ni = intern_name(b, name);
    emit(b, OP_SET_GLOBAL, RK_OBJ, val_reg, ni, 0, 0, 0, line);
}

static bool for_is_range(AstNode *s) {
    AstNode *iter = s->u.for_stmt.iterable;
    return iter->kind == AST_CALL && iter->u.call.callee->kind == AST_NAME &&
           strcmp(iter->u.call.callee->u.name.name, "range") == 0;
}

static void collect_expr(Builder *b, AstNode *e);

static void collect_comprehension(Builder *b, AstNode *e) {
    if (e->u.listcomp.target->kind == AST_NAME) {
        AstNode fake = {0};
        fake.kind = AST_FOR;
        fake.u.for_stmt.iterable = e->u.listcomp.iter;
        fake.u.for_stmt.target = e->u.listcomp.target;
        pin_local(b, e->u.listcomp.target->u.name.name,
                  for_is_range(&fake) ? RK_I64 : RK_OBJ, -1, false);
    }
    collect_expr(b, e->u.listcomp.iter);
    if (e->u.listcomp.cond) collect_expr(b, e->u.listcomp.cond);
    collect_expr(b, e->u.listcomp.expr);
    if (e->u.listcomp.next) collect_comprehension(b, e->u.listcomp.next);
}

static void collect_expr(Builder *b, AstNode *e) {
    if (!e || b->failed) return;
    switch (e->kind) {
        case AST_BINOP:
            collect_expr(b, e->u.binop.lhs);
            collect_expr(b, e->u.binop.rhs);
            break;
        case AST_LOGICAL:
            collect_expr(b, e->u.logical.lhs);
            collect_expr(b, e->u.logical.rhs);
            break;
        case AST_COMPARE:
            collect_expr(b, e->u.compare.lhs);
            collect_expr(b, e->u.compare.rhs);
            break;
        case AST_UNARY:
            collect_expr(b, e->u.unary.operand);
            break;
        case AST_TERNARY:
            collect_expr(b, e->u.ternary.cond);
            collect_expr(b, e->u.ternary.then_branch);
            collect_expr(b, e->u.ternary.else_branch);
            break;
        case AST_CALL:
            collect_expr(b, e->u.call.callee);
            for (size_t i = 0; i < e->u.call.arg_count; i++)
                collect_expr(b, e->u.call.args[i]);
            break;
        case AST_INDEX:
            collect_expr(b, e->u.index.obj);
            if (e->u.index.index) collect_expr(b, e->u.index.index);
            if (e->u.index.is_slice) {
                if (e->u.index.slice_start) collect_expr(b, e->u.index.slice_start);
                if (e->u.index.slice_stop) collect_expr(b, e->u.index.slice_stop);
                if (e->u.index.slice_step) collect_expr(b, e->u.index.slice_step);
            }
            break;
        case AST_ATTR:
            collect_expr(b, e->u.attr.obj);
            break;
        case AST_LIST: case AST_TUPLE: case AST_SET: case AST_FSTRING:
            for (size_t i = 0; i < e->u.list.count; i++)
                collect_expr(b, e->u.list.items[i]);
            break;
        case AST_DICT:
            for (size_t i = 0; i < e->u.dict.key_count; i++) {
                collect_expr(b, e->u.dict.keys[i]);
                collect_expr(b, e->u.dict.vals[i]);
            }
            break;
        case AST_LISTCOMP: case AST_SETCOMP:
            collect_comprehension(b, e);
            break;
        case AST_LAMBDA: {
            NameSet lam_bound = {0};
            for (size_t i = 0; i < e->u.lambda.param_count; i++)
                ns_add(&lam_bound, e->u.lambda.params[i]);
            NameSet encl2 = {0};
            collect_bound_stmts(&encl2, b->own_body);
            for (s32 ci = 0; ci < b->n_caps; ci++) ns_add(&encl2, b->caps[ci]);
            for (s32 pi = 0; pi < b->n_params_slots; pi++) ns_add(&encl2, b->slots[pi].name);
            NameSet lam_assigned = {0};
            scan_assigned_expr(e->u.lambda.body, &lam_assigned);
            for (s32 i = 0; i < lam_assigned.n; i++)
                if (ns_has(&encl2, lam_assigned.v[i])) cell_mark(b, lam_assigned.v[i]);
            NameSet lam_eff = {0};
            for (s32 i = 0; i < lam_bound.n; i++) ns_add(&lam_eff, lam_bound.v[i]);
            for (s32 i = 0; i < lam_assigned.n; i++)
                if (!ns_has(&encl2, lam_assigned.v[i])) ns_add(&lam_eff, lam_assigned.v[i]);
                        {
                NameSet lam_caps = {0};
                refs_expr(e->u.lambda.body, &lam_eff, &lam_caps);
                for (s32 i = 0; i < lam_caps.n; i++) {
                    if (ns_has(&encl2, lam_caps.v[i])) cell_mark(b, lam_caps.v[i]);
                    else if (sxl_ir_name_is_global(lam_caps.v[i]) || sxl_rt_builtin_lookup(lam_caps.v[i]) ||
                             sxl_rt_is_builtin_name(lam_caps.v[i])) {
                    } else {
                        b->failed = true;
                        b->fail_why = "lambda captures an outer name";
                    }
                }
                ns_free(&lam_caps);
            }
            ns_free(&lam_bound); ns_free(&encl2); ns_free(&lam_assigned); ns_free(&lam_eff);
            break; }
        default:
            break;
    }
}

static void collect_stmt(Builder *b, AstNode *s) {
    if (!s || b->failed) return;
    switch (s->kind) {
        case AST_ASSIGN: {
            collect_expr(b, s->u.assign.value);
            collect_expr(b, s->u.assign.target);
            if (b->is_top) {
                if (!b->top_has_defs && !b->top_has_dir &&
                    s->u.assign.target->kind == AST_NAME &&
                    s->u.assign.value &&
                    !gdecl_has(b, s->u.assign.target->u.name.name) &&
                    !top_del_has(b, s->u.assign.target->u.name.name)) {
                    IrRegKind k; s8 el = -1;
                    if (s->u.assign.annotation)
                        k = annot_to_kind(b, s->u.assign.annotation, &el);
                    else
                        k = infer_expr(b, s->u.assign.value, &el);
                    pin_local(b, s->u.assign.target->u.name.name, k, el, expr_is_bool(b, s->u.assign.value));
                }
                break;
            }
            if (s->u.assign.target->kind == AST_LIST || s->u.assign.target->kind == AST_TUPLE) {
                collect_unpack_targets(b, s->u.assign.target);
                break;
            }
            if (s->u.assign.target->kind != AST_NAME) break;
            IrRegKind k; s8 el = -1;
            if (s->u.assign.annotation) {
                k = annot_to_kind(b, s->u.assign.annotation, &el);
            } else {
                k = infer_expr(b, s->u.assign.value, &el);
            }
            if (!gdecl_has(b, s->u.assign.target->u.name.name))
                pin_local(b, s->u.assign.target->u.name.name, k, el, expr_is_bool(b, s->u.assign.value));
            break; }
        case AST_GLOBAL: case AST_NONLOCAL:
            if (s->kind == AST_GLOBAL)
                for (size_t k = 0; k < s->u.names_list.name_count; k++)
                    gdecl_add(b, s->u.names_list.names[k]);
            break;
        case AST_AUGASSIGN:
            collect_expr(b, s->u.augassign.value);
            if (b->is_top) break;
            if (s->u.augassign.target->kind == AST_NAME &&
                !gdecl_has(b, s->u.augassign.target->u.name.name))
                pin_local(b, s->u.augassign.target->u.name.name, infer_expr(b, s->u.augassign.value, NULL), -1, false);
            break;
        case AST_FOR:
            collect_expr(b, s->u.for_stmt.iterable);
            if (s->u.for_stmt.target->kind == AST_NAME)
                pin_local(b, s->u.for_stmt.target->u.name.name,
                          for_is_range(s) ? RK_I64 : RK_OBJ, -1, false);
            else if (s->u.for_stmt.target->kind == AST_LIST || s->u.for_stmt.target->kind == AST_TUPLE) {
                for (size_t ui = 0; ui < s->u.for_stmt.target->u.list.count; ui++)
                    if (s->u.for_stmt.target->u.list.items[ui]->kind == AST_NAME)
                        pin_local(b, s->u.for_stmt.target->u.list.items[ui]->u.name.name, RK_OBJ, -1, false);
            }
            collect_block(b, s->u.for_stmt.body);
            break;
        case AST_FUNC: {
            if (s->u.func.name) pin_local(b, s->u.func.name, RK_OBJ, -1, false);
            NameSet encl = {0};
            for (s32 pi = 0; pi < b->n_params_slots; pi++)
                ns_add(&encl, b->slots[pi].name);
            collect_bound_stmts(&encl, b->own_body);
            for (s32 ci = 0; ci < b->n_caps; ci++) ns_add(&encl, b->caps[ci]);
            NameSet caps = {0};
            closure_capture_scan(s, &encl, &caps);
            for (s32 i = 0; i < caps.n; i++) {
                if (ns_has(&encl, caps.v[i])) cell_mark(b, caps.v[i]);
                else {
                    bool own_cap = false;
                    for (s32 ci = 0; ci < b->n_caps; ci++)
                        if (strcmp(b->caps[ci], caps.v[i]) == 0) { own_cap = true; break; }
                    if (!own_cap) {
                        b->failed = true;
                        b->fail_why = "nested closure captures an outer name";
                    }
                }
            }
            ns_free(&caps);
            break; }
        case AST_CLASS:
            if (!b->is_top) { b->failed = true; b->fail_why = "class definition inside a function"; }
            break;
        case AST_LISTCOMP: case AST_SETCOMP:
            if (s->u.listcomp.target->kind == AST_NAME) {
                AstNode fake = {0};
                fake.kind = AST_FOR;
                fake.u.for_stmt.iterable = s->u.listcomp.iter;
                fake.u.for_stmt.target = s->u.listcomp.target;
                pin_local(b, s->u.listcomp.target->u.name.name,
                          for_is_range(&fake) ? RK_I64 : RK_OBJ, -1, false);
            }
            break;
        case AST_WHILE:
            collect_expr(b, s->u.while_stmt.cond);
            collect_block(b, s->u.while_stmt.body);
            break;
        case AST_TRY:
            collect_block(b, (AstBlock *)s->u.try_stmt.try_body);
            for (size_t hi = 0; hi < s->u.try_stmt.handler_count; hi++)
                collect_block(b, (AstBlock *)s->u.try_stmt.handlers[hi]->u.kwarg.value);
            collect_block(b, s->u.try_stmt.else_branch);
            collect_block(b, s->u.try_stmt.finally_branch);
            break;
        case AST_IF:
            for (size_t i = 0; i < s->u.if_stmt.clause_count; i++) {
                collect_expr(b, s->u.if_stmt.clauses[i]->u.ternary.cond);
                collect_block(b, (AstBlock *)s->u.if_stmt.clauses[i]->u.ternary.then_branch);
            }
            collect_block(b, s->u.if_stmt.else_branch);
            break;
        case AST_EXPR_STMT:
            for (size_t i = 0; i < s->u.block.body->count; i++)
                collect_expr(b, s->u.block.body->items[i]);
            break;
        case AST_RETURN:
            if (s->u.ret.value) collect_expr(b, s->u.ret.value);
            break;
        default: break;
    }
}


typedef struct { IrRegKind k; s32 r; } V;

static IrRegKind annot_to_kind(Builder *b, AstNode *ann, s8 *elem_out);
static IrRegKind infer_expr(Builder *b, AstNode *e, s8 *elem_out);
static void      pin_local(Builder *b, const char *name, IrRegKind k, s8 elem, bool bsrc);
static void      collect_stmt(Builder *b, AstNode *s);
static void      collect_block(Builder *b, AstBlock *blk);
static V         emit_expr(Builder *b, AstNode *e);
static V         emit_call(Builder *b, AstNode *e);
static void      emit_copy(Builder *b, V out, V r, int line);
static void      emit_stmt(Builder *b, AstNode *s);
static void      emit_block_stmts(Builder *b, AstBlock *blk);
static IrFunc   *fn_code(Builder *b);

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
            if (e->u.integer.is_big) {
                BAIL(b, "big integer literals run on the evaluator");
                return (V){ RK_OBJ, 0 };
            }
            return (V){ RK_I64, const_i_reg(b, e->u.integer.v) }; }
        case AST_FLOAT: {
            V v = tempv(b, RK_F64);
            emit(b, OP_LDC_F, RK_F64, v.r, 0, 0, 0, e->u.floating.v, e->loc.line);
            return v; }
        case AST_BOOL: {
            SxlValue bv = {0}; bv.kind = VAL_BOOL; bv.u.b = e->u.boolean.v;
            V v = tempv(b, RK_OBJ);
            s32 ci = intern_const(b, bv);
            emit(b, OP_LDC_OBJ, RK_OBJ, v.r, ci, 0, 0, 0, e->loc.line);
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
        case AST_FSTRING: {
            V acc = { RK_OBJ, -1 };
            for (size_t i = 0; i < e->u.list.count; i++) {
                AstNode *part = e->u.list.items[i];
                V pv;
                if (part->kind == AST_STRING) {
                    pv.k = RK_OBJ;
                    pv.r = tempv(b, RK_OBJ).r;
                    s32 c = intern_const(b, sxl_rt_make_string(part->u.string.v, part->u.string.len));
                    emit(b, OP_LDC_OBJ, RK_OBJ, pv.r, c, 0, 0, 0, e->loc.line);
                } else {
                    V raw = emit_expr(b, part);
                    if (b->failed) return (V){ RK_OBJ, 0 };
                    s32 base = b->n_o + b->t_o;
                    b->t_o += 1;
                    if (raw.k != RK_OBJ) emit(b, OP_BOX, (u8)raw.k, base, raw.r, 0, expr_is_bool(b, part) ? 1 : 0, 0, part->loc.line);
                    else emit(b, OP_MOV, RK_OBJ, base, raw.r, 0, 0, 0, part->loc.line);
                    s32 ni = intern_name(b, "str");
                    pv.k = RK_OBJ;
                    pv.r = tempv(b, RK_OBJ).r;
                    emit(b, OP_CALL_GNAME, RK_OBJ, pv.r, ni, 1, base, 0, part->loc.line);
                }
                if (acc.r < 0) acc = pv;
                else {
                    V out = tempv(b, RK_OBJ);
                    emit(b, OP_BIN_DYN, RK_OBJ, out.r, acc.r, pv.r, BIN_ADD, 0, e->loc.line);
                    acc = out;
                }
            }
            if (acc.r < 0) {
                acc.k = RK_OBJ;
                acc.r = tempv(b, RK_OBJ).r;
                s32 c = intern_const(b, sxl_rt_make_string("", 0));
                emit(b, OP_LDC_OBJ, RK_OBJ, acc.r, c, 0, 0, 0, e->loc.line);
            }
            return acc;
        }
        case AST_LIST: {
            s32 cnt = (s32)e->u.list.count;
            s32 base = b->n_o + b->t_o;
            b->t_o += cnt > 0 ? cnt : 1;
            for (size_t i = 0; i < e->u.list.count; i++) {
                V v = emit_expr(b, e->u.list.items[i]);
                if (v.k != RK_OBJ) emit(b, OP_BOX, (u8)v.k, base + (s32)i, v.r, 0, expr_is_bool(b, e->u.list.items[i]) ? 1 : 0, 0, e->loc.line);
                else emit(b, OP_MOV, RK_OBJ, base + (s32)i, v.r, 0, 0, 0, e->loc.line);
            }
            V out = tempv(b, RK_OBJ);
            emit(b, OP_BUILD_LIST, RK_OBJ, out.r, base, cnt, 0, 0, e->loc.line);
            return out; }
        case AST_TUPLE: {
            s32 cnt = (s32)e->u.list.count;
            s32 base = b->n_o + b->t_o;
            b->t_o += cnt > 0 ? cnt : 1;
            for (size_t i = 0; i < e->u.list.count; i++) {
                V v = emit_expr(b, e->u.list.items[i]);
                if (v.k != RK_OBJ) emit(b, OP_BOX, (u8)v.k, base + (s32)i, v.r, 0, expr_is_bool(b, e->u.list.items[i]) ? 1 : 0, 0, e->loc.line);
                else emit(b, OP_MOV, RK_OBJ, base + (s32)i, v.r, 0, 0, 0, e->loc.line);
            }
            V out = tempv(b, RK_OBJ);
            emit(b, OP_BUILD_TUPLE, RK_OBJ, out.r, base, cnt, 0, 0, e->loc.line);
            return out; }
        case AST_NAME: {
            {
                s32 cr = cell_reg(b, e->u.name.name);
                if (cr >= 0) {
                    V out = tempv(b, RK_OBJ);
                    emit(b, OP_CELL_GET, RK_OBJ, out.r, cr, 0, 0, 0, e->loc.line);
                    return out;
                }
            }
            if (gdecl_has(b, e->u.name.name)) {
                s32 ni = intern_name(b, e->u.name.name);
                V out = tempv(b, RK_OBJ);
                emit(b, OP_GET_GLOBAL, RK_OBJ, out.r, ni, 0, 0, 0, e->loc.line);
                return out;
            }
            Slot *s = slot_of(b, e->u.name.name);
            if (!s) {
                if (!sxl_ir_name_is_global(e->u.name.name) && !sxl_rt_is_builtin_name(e->u.name.name)) {
                    char nb[96];
                    snprintf(nb, sizeof(nb), "reference to non-local name '%s'", e->u.name.name);
                    BAIL(b, strdup(nb));
                    return (V){ RK_OBJ, 0 };
                }
                if (sxl_rt_is_builtin_name(e->u.name.name) && !sxl_ir_name_is_global(e->u.name.name)) {
                }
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
            if (l.k == RK_OBJ || r.k == RK_OBJ || want == RK_OBJ) {
            bin_dyn_fallback:;
                s32 lo = l.k == RK_OBJ ? l.r : -1, ro = r.k == RK_OBJ ? r.r : -1;
                if (lo < 0) { V t = tempv(b, RK_OBJ); emit(b, OP_BOX, l.k, t.r, l.r, 0, 0, 0, e->loc.line); lo = t.r; }
                if (ro < 0) { V t = tempv(b, RK_OBJ); emit(b, OP_BOX, r.k, t.r, r.r, 0, 0, 0, e->loc.line); ro = t.r; }
                V out = tempv(b, RK_OBJ);
                emit(b, OP_BIN_DYN, RK_OBJ, out.r, lo, ro, op, 0, e->loc.line);
                return out;
            }
            if (op == BIN_DIV) {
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
            if (op == BIN_POW) goto bin_dyn_fallback;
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
                default:
                    return v;
            }
        }
        case AST_LOGICAL: {
            V l = emit_expr(b, e->u.logical.lhs);
            IrRegKind want = merge_kind(infer_expr(b, e->u.logical.lhs, NULL),
                                        infer_expr(b, e->u.logical.rhs, NULL));
            V out = tempv(b, want == RK_OBJ ? RK_OBJ : want);
            s32 lt = emit_truthy(b, l, e->loc.line);
            if (e->u.logical.is_or) {
                s32 j = emit(b, OP_JMPIF, RK_I64, lt, 0, 0, 0, 0, e->loc.line);
                V r = emit_expr(b, e->u.logical.rhs);
                emit_copy(b, out, r, e->loc.line);
                s32 end = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, e->loc.line);
                fn_code(b)->code[j].imm = fn_code(b)->n_code;
                emit_copy(b, out, l, e->loc.line);
                fn_code(b)->code[end].imm = fn_code(b)->n_code;
            } else {
                s32 j = emit(b, OP_JMPIFNOT, RK_I64, lt, 0, 0, 0, 0, e->loc.line);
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
            if (op == CMP_IN || op == CMP_NOTIN) {
                V l = emit_expr(b, e->u.compare.lhs);
                V r = emit_expr(b, e->u.compare.rhs);
                s32 lo = l.r, ro = r.r;
                if (l.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)l.k, t, l.r, 0, 0, 0, e->loc.line); lo = t; }
                if (r.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)r.k, t, r.r, 0, 0, 0, e->loc.line); ro = t; }
                V out = tempv(b, RK_OBJ);
                emit(b, OP_IN_OP, RK_OBJ, out.r, lo, ro, op == CMP_NOTIN ? 1 : 0, 0, e->loc.line);
                return out;
            }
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
            if (want != RK_OBJ &&
                (expr_is_bool(b, e->u.ternary.then_branch) ||
                 expr_is_bool(b, e->u.ternary.else_branch)))
                want = RK_OBJ;
            V out = tempv(b, want == RK_OBJ ? RK_OBJ : want);
            s32 jelse = emit(b, OP_JMPIFNOT, RK_I64, ct, 0, 0, 0, 0, e->loc.line);
            V a = emit_expr(b, e->u.ternary.then_branch);
            if (out.k == RK_OBJ && a.k != RK_OBJ) {
                s32 t = tempv(b, RK_OBJ).r;
                emit(b, OP_BOX, (u8)a.k, t, a.r, 0, expr_is_bool(b, e->u.ternary.then_branch) ? 1 : 0, 0, e->loc.line);
                a = (V){ RK_OBJ, t };
            }
            emit_copy(b, out, a, e->loc.line);
            s32 jend = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, e->loc.line);
            fn_code(b)->code[jelse].imm = fn_code(b)->n_code;
            V cv = emit_expr(b, e->u.ternary.else_branch);
            if (out.k == RK_OBJ && cv.k != RK_OBJ) {
                s32 t = tempv(b, RK_OBJ).r;
                emit(b, OP_BOX, (u8)cv.k, t, cv.r, 0, expr_is_bool(b, e->u.ternary.else_branch) ? 1 : 0, 0, e->loc.line);
                cv = (V){ RK_OBJ, t };
            }
            emit_copy(b, out, cv, e->loc.line);
            fn_code(b)->code[jend].imm = fn_code(b)->n_code;
            return out; }
        case AST_CALL:
            return emit_call(b, e);
        case AST_INDEX: {
            if (e->u.index.is_slice) {
                V obj = emit_expr(b, e->u.index.obj);
                if (obj.k != RK_OBJ) { BAIL(b, "slice target is not an object"); return (V){ RK_OBJ, 0 }; }
                s32 flags = 0;
                s32 wins[3]; s32 nwin = 0;
                if (e->u.index.slice_start) {
                    V sv = emit_expr(b, e->u.index.slice_start);
                    s32 sr = sv.r;
                    if (sv.k != RK_I64) { s32 t = tempv(b, RK_I64).r; emit(b, sv.k == RK_OBJ ? OP_UNBOX : OP_F2I, RK_I64, t, sv.r, 0, 0, 0, e->loc.line); sr = t; }
                    wins[nwin++] = sr; flags |= 1;
                }
                if (e->u.index.slice_stop) {
                    V sv = emit_expr(b, e->u.index.slice_stop);
                    s32 sr = sv.r;
                    if (sv.k != RK_I64) { s32 t = tempv(b, RK_I64).r; emit(b, sv.k == RK_OBJ ? OP_UNBOX : OP_F2I, RK_I64, t, sv.r, 0, 0, 0, e->loc.line); sr = t; }
                    wins[nwin++] = sr; flags |= 2;
                }
                if (e->u.index.slice_step) {
                    V sv = emit_expr(b, e->u.index.slice_step);
                    s32 sr = sv.r;
                    if (sv.k != RK_I64) { s32 t = tempv(b, RK_I64).r; emit(b, sv.k == RK_OBJ ? OP_UNBOX : OP_F2I, RK_I64, t, sv.r, 0, 0, 0, e->loc.line); sr = t; }
                    wins[nwin++] = sr; flags |= 4;
                }

                s32 wbase = b->n_i + b->t_i;
                b->t_i += nwin;
                for (s32 i = 0; i < nwin; i++) {
                    if (wins[i] != wbase + i) {
                        emit(b, OP_MOV, RK_I64, wbase + i, wins[i], 0, 0, 0, e->loc.line);
                    }
                }
                V out = tempv(b, RK_OBJ);
                emit(b, OP_SLICE, RK_OBJ, out.r, obj.r, wbase, flags, 0, e->loc.line);
                return out;
            }
            V obj = emit_expr(b, e->u.index.obj);
            V idx = emit_expr(b, e->u.index.index);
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
            { s32 io = idx.r;
              if (idx.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, idx.k, t, idx.r, 0, 0, 0, e->loc.line); io = t; }
              V o = tempv(b, RK_OBJ);
              emit(b, OP_INDEX_DYN, RK_OBJ, o.r, obj.r, io, 0, 0, e->loc.line);
              return o; }
            }
        case AST_LAMBDA: {
            AstNode *fake = lambda_to_func(e);
            if (!fake) { BAIL(b, "lambda build failed"); return (V){ RK_OBJ, 0 }; }
            NameSet encl3 = {0};
            for (s32 pi = 0; pi < b->n_params_slots; pi++)
                ns_add(&encl3, b->slots[pi].name);
            collect_bound_stmts(&encl3, b->own_body);
            for (s32 ci = 0; ci < b->n_caps; ci++) ns_add(&encl3, b->caps[ci]);
            NameSet caps3 = {0};
            closure_capture_scan(fake, &encl3, &caps3);
            IrFunc *lf = sxl_ir_build_func_caps(fake, caps3.v, caps3.n);
            s32 lidx = lf ? sxl_vm_registry_last() : -1;
            ns_free(&encl3); ns_free(&caps3);
            lambda_func_free(fake);
            if (!lf || lidx < 0) { BAIL(b, "lambda not IR-lowerable"); return (V){ RK_OBJ, 0 }; }
            s32 ncl = lf->n_caps;
            s32 base3 = b->n_o + b->t_o;
            b->t_o += ncl;
            for (s32 i = 0; i < ncl; i++) {
                s32 cr = cell_reg(b, lf->names[lf->caps_name_idx[i]]);
                if (cr < 0) { BAIL(b, "lambda cell missing"); return (V){ RK_OBJ, 0 }; }
                if (cr != base3 + i) {
                    V sv = { RK_OBJ, cr }, dv = { RK_OBJ, base3 + i };
                    emit(b, OP_MOV, RK_OBJ, dv.r, sv.r, 0, 0, 0, e->loc.line);
                }
            }
            V out = tempv(b, RK_OBJ);
            emit(b, OP_MAKE_FUNC, RK_OBJ, out.r, lidx, ncl, base3, 0, e->loc.line);
            return out;
        }
        case AST_LISTCOMP: case AST_SETCOMP: {
            if (e->u.listcomp.next) { BAIL(b, "nested for clauses in comprehension"); return (V){ RK_OBJ, 0 }; }
            if (e->u.listcomp.target->kind != AST_NAME) { BAIL(b, "comprehension target unpacking"); return (V){ RK_OBJ, 0 }; }
            Slot *ti = slot_of(b, e->u.listcomp.target->u.name.name);
            if (!ti) { BAIL(b, "comprehension target is not a local"); return (V){ RK_OBJ, 0 }; }
            int line = e->loc.line;
            AstNode fake = {0};
            fake.kind = AST_FOR;
            fake.u.for_stmt.iterable = e->u.listcomp.iter;
            fake.u.for_stmt.target = e->u.listcomp.target;
            if (for_is_range(&fake) && e->u.listcomp.iter->u.call.arg_count >= 1 &&
                e->u.listcomp.iter->u.call.arg_count <= 3) {
                AstNode *riter = e->u.listcomp.iter;
                if (ti->k != RK_I64) { BAIL(b, "comprehension target is not an integer local"); return (V){ RK_OBJ, 0 }; }
                if (riter->u.call.arg_count == 3 && riter->u.call.args[2]->kind != AST_INT) {
                    BAIL(b, "non-literal range step"); return (V){ RK_OBJ, 0 };
                }
                s64 step = riter->u.call.arg_count == 3 ? riter->u.call.args[2]->u.integer.v : 1;
                bool one_arg = riter->u.call.arg_count == 1;
                V acc0;
                if (e->kind == AST_SETCOMP) {
                    acc0 = tempv(b, RK_OBJ);
                    emit(b, OP_BUILD_SET, RK_OBJ, acc0.r, 0, 0, 0, 0, line);
                } else {
                    acc0 = tempv(b, RK_OBJ);
                    emit(b, OP_BUILD_LIST, RK_OBJ, acc0.r, 0, 0, 0, 0, line);
                }
                V endv = emit_expr(b, riter->u.call.args[one_arg ? 0 : 1]);
                s32 bg;
                if (one_arg) {
                    bg = tempv(b, RK_I64).r;
                    emit(b, OP_LDC_I, RK_I64, bg, 0, 0, 0, 0, line);
                } else {
                    V begin = emit_expr(b, riter->u.call.args[0]);
                    bg = begin.k == RK_I64 ? begin.r : -1;
                    if (bg < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, begin.r, 0, 0, 0, line); bg = t.r; }
                }
                s32 en = endv.k == RK_I64 ? endv.r : -1;
                if (en < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, endv.r, 0, 0, 0, line); en = t.r; }
                s32 hid0 = tempv(b, RK_I64).r;
                emit(b, OP_MOV, RK_I64, hid0, bg, 0, 0, 0, line);
                s32 cpc = fn_code(b)->n_code;
                s32 cmpr = tempv(b, RK_I64).r;
                if (step > 0) emit(b, OP_LT_I, RK_I64, cmpr, hid0, en, 0, 0, line);
                else          emit(b, OP_GT_I, RK_I64, cmpr, hid0, en, 0, 0, line);
                s32 jend0 = emit(b, OP_JMPIFNOT, RK_I64, cmpr, 0, 0, 0, 0, line);
                push_loop(b);
                emit(b, OP_MOV, RK_I64, ti->idx, hid0, 0, 0, 0, line);
                if (b->is_top) {
                    s32 tg0 = tempv(b, RK_OBJ).r;
                    emit(b, OP_BOX, RK_I64, tg0, hid0, 0, 0, 0, line);
                    top_global_mirror(b, e->u.listcomp.target->u.name.name, tg0, line);
                }
                s32 jskip0 = -1;
                if (e->u.listcomp.cond) {
                    V c = emit_expr(b, e->u.listcomp.cond);
                    s32 ct = emit_truthy(b, c, line);
                    jskip0 = emit(b, OP_JMPIFNOT, RK_I64, ct, 0, 0, 0, 0, line);
                }
                V val0 = emit_expr(b, e->u.listcomp.expr);
                s32 vo0 = val0.r;
                if (val0.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val0.k, t, val0.r, 0, expr_is_bool(b, e->u.listcomp.expr) ? 1 : 0, 0, line); vo0 = t; }
                if (e->kind == AST_SETCOMP) emit(b, OP_SET_ADDV, RK_OBJ, acc0.r, vo0, 0, 0, 0, line);
                else emit(b, OP_APPEND, RK_OBJ, acc0.r, vo0, 0, 0, 0, line);
                s32 incr0 = fn_code(b)->n_code;
                if (jskip0 >= 0) fn_code(b)->code[jskip0].imm = incr0;
                s32 stp0 = tempv(b, RK_I64).r;
                emit(b, OP_LDC_I, RK_I64, stp0, 0, 0, step, 0, line);
                emit(b, OP_ADD_I, RK_I64, hid0, hid0, stp0, 0, 0, line);
                emit(b, OP_JMP, RK_I64, 0, 0, 0, cpc, 0, line);
                s32 end0 = fn_code(b)->n_code;
                fn_code(b)->code[jend0].imm = end0;
                pop_loop(b, end0, incr0);
                return acc0;
            }
            V acc;
            if (e->kind == AST_SETCOMP) {
                acc = tempv(b, RK_OBJ);
                emit(b, OP_BUILD_SET, RK_OBJ, acc.r, 0, 0, 0, 0, line);
            } else {
                acc = tempv(b, RK_OBJ);
                emit(b, OP_BUILD_LIST, RK_OBJ, acc.r, 0, 0, 0, 0, line);
            }
            V seqv = emit_expr(b, e->u.listcomp.iter);
            if (seqv.k != RK_OBJ) { BAIL(b, "comprehension source is not an object"); return (V){ RK_OBJ, 0 }; }
            s32 seqr = tempv(b, RK_OBJ).r;
            emit(b, OP_ITER_SEQ, RK_OBJ, seqr, seqv.r, 0, 0, 0, line);
            s32 lenr = tempv(b, RK_I64).r;
            emit(b, OP_LEN, RK_I64, lenr, seqr, 0, 0, 0, line);
            s32 idxr = tempv(b, RK_I64).r;
            emit(b, OP_LDC_I, RK_I64, idxr, 0, 0, 0, 0, line);
            s32 cond_pc = fn_code(b)->n_code;
            s32 cmp = tempv(b, RK_I64).r;
            emit(b, OP_LT_I, RK_I64, cmp, idxr, lenr, 0, 0, line);
            s32 jend = emit(b, OP_JMPIFNOT, RK_I64, cmp, 0, 0, 0, 0, line);
            push_loop(b);
            s32 ib = tempv(b, RK_OBJ).r;
            emit(b, OP_BOX, RK_I64, ib, idxr, 0, 0, 0, line);
            s32 el = tempv(b, RK_OBJ).r;
            emit(b, OP_INDEX_DYN, RK_OBJ, el, seqr, ib, 0, 0, line);
            V tdst = { ti->k, ti->idx }, tsrc = { RK_OBJ, el };
            emit_copy(b, tdst, tsrc, line);
            if (b->is_top) top_global_mirror(b, e->u.listcomp.target->u.name.name, el, line);
            if (e->u.listcomp.cond) {
                V c = emit_expr(b, e->u.listcomp.cond);
                s32 ct = emit_truthy(b, c, line);
                s32 jskip = emit(b, OP_JMPIFNOT, RK_I64, ct, 0, 0, 0, 0, line);
                V val = emit_expr(b, e->u.listcomp.expr);
                s32 vo = val.r;
                if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, expr_is_bool(b, e->u.listcomp.expr) ? 1 : 0, 0, line); vo = t; }
                if (e->kind == AST_SETCOMP) emit(b, OP_SET_ADDV, RK_OBJ, acc.r, vo, 0, 0, 0, line);
                else emit(b, OP_APPEND, RK_OBJ, acc.r, vo, 0, 0, 0, line);
                s32 incr2 = fn_code(b)->n_code;
                fn_code(b)->code[jskip].imm = incr2;
                s32 one2 = tempv(b, RK_I64).r;
                emit(b, OP_LDC_I, RK_I64, one2, 0, 0, 1, 0, line);
                emit(b, OP_ADD_I, RK_I64, idxr, idxr, one2, 0, 0, line);
                emit(b, OP_JMP, RK_I64, 0, 0, 0, cond_pc, 0, line);
                s32 end2 = fn_code(b)->n_code;
                fn_code(b)->code[jend].imm = end2;
                pop_loop(b, end2, incr2);
            } else {
                V val = emit_expr(b, e->u.listcomp.expr);
                s32 vo = val.r;
                if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, expr_is_bool(b, e->u.listcomp.expr) ? 1 : 0, 0, line); vo = t; }
                if (e->kind == AST_SETCOMP) emit(b, OP_SET_ADDV, RK_OBJ, acc.r, vo, 0, 0, 0, line);
                else emit(b, OP_APPEND, RK_OBJ, acc.r, vo, 0, 0, 0, line);
                s32 incr = fn_code(b)->n_code;
                s32 one = tempv(b, RK_I64).r;
                emit(b, OP_LDC_I, RK_I64, one, 0, 0, 1, 0, line);
                emit(b, OP_ADD_I, RK_I64, idxr, idxr, one, 0, 0, line);
                emit(b, OP_JMP, RK_I64, 0, 0, 0, cond_pc, 0, line);
                s32 end_pc = fn_code(b)->n_code;
                fn_code(b)->code[jend].imm = end_pc;
                pop_loop(b, end_pc, incr);
            }
            return acc;
        }
        case AST_SET: {
            s32 cnt = (s32)e->u.list.count;
            if (cnt > 64) { BAIL(b, "set literal too large"); return (V){ RK_OBJ, 0 }; }
            s32 base = b->n_o + b->t_o;
            b->t_o += cnt;
            for (s32 i = 0; i < cnt; i++) {
                V ev = emit_expr(b, e->u.list.items[i]);
                s32 vo = ev.r;
                if (ev.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)ev.k, t, ev.r, 0, 0, 0, e->loc.line); vo = t; }
                if (vo != base + i) {
                    V sv = { RK_OBJ, vo }, dv = { RK_OBJ, base + i };
                    emit(b, OP_MOV, RK_OBJ, dv.r, sv.r, 0, 0, 0, e->loc.line);
                }
            }
            V out = tempv(b, RK_OBJ);
            emit(b, OP_BUILD_SET, RK_OBJ, out.r, base, cnt, 0, 0, e->loc.line);
            return out;
        }
        case AST_DICT: {
            s32 cnt = (s32)e->u.dict.key_count;
            if (cnt > 64) { BAIL(b, "dict literal too large"); return (V){ RK_OBJ, 0 }; }
            s32 base = b->n_o + b->t_o;
            b->t_o += 2 * cnt;
            for (s32 i = 0; i < cnt; i++) {
                V kv[2] = { emit_expr(b, e->u.dict.keys[i]), emit_expr(b, e->u.dict.vals[i]) };
                for (int half = 0; half < 2; half++) {
                    s32 vo = kv[half].r;
                    if (kv[half].k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)kv[half].k, t, kv[half].r, 0, half == 1 && expr_is_bool(b, e->u.dict.vals[i]) ? 1 : 0, 0, e->loc.line); vo = t; }
                    if (vo != base + 2 * i + half) {
                        V sv = { RK_OBJ, vo }, dv = { RK_OBJ, base + 2 * i + half };
                        emit(b, OP_MOV, RK_OBJ, dv.r, sv.r, 0, 0, 0, e->loc.line);
                    }
                }
            }
            V out = tempv(b, RK_OBJ);
            emit(b, OP_BUILD_DICT, RK_OBJ, out.r, base, cnt, 0, 0, e->loc.line);
            return out;
        }
        case AST_ATTR: {
            V recv = emit_expr(b, e->u.attr.obj);
            if (recv.k != RK_OBJ) { BAIL(b, "attribute receiver is not an object"); return (V){ RK_OBJ, 0 }; }
            s32 mi = intern_name(b, e->u.attr.attr);
            V out = tempv(b, RK_OBJ);
            emit(b, OP_GET_ATTR, RK_OBJ, out.r, recv.r, mi, 0, 0, e->loc.line);
            return out;
        }
        case AST_MOVE: {
            return emit_expr(b, e->u.move_expr.expr);
        }
        case AST_AWAIT:
            BAIL(b, "await is not IR-lowerable (async functions run on the evaluator)");
            return (V){ RK_OBJ, 0 };
        case AST_MATCH: case AST_ENUM: case AST_TRAIT:
            BAIL(b, "match/enum/trait are not IR-lowerable (evaluator semantics)");
            return (V){ RK_OBJ, 0 };
        default: {
            char buf[80];
            snprintf(buf, sizeof(buf), "unsupported expression kind %d (line %d)", e->kind, e->loc.line);
            BAIL(b, strdup(buf));
            return (V){ RK_OBJ, 0 }; }
            return (V){ RK_OBJ, 0 };
    }
}

static void emit_copy(Builder *b, V out, V r, int line) {
    if (out.k == r.k && out.k != RK_OBJ) {
        IrOp mv = out.k == RK_F64 ? OP_MOV : OP_MOV;
        emit(b, mv, (u8)out.k, out.r, r.r, 0, 0, 0, line);
    } else if (out.k == RK_OBJ && r.k == RK_OBJ) {
        emit(b, OP_MOV, RK_OBJ, out.r, r.r, 0, 0, 0, line);
    } else if (out.k == RK_OBJ) {
        emit(b, OP_BOX, (u8)r.k, out.r, r.r, 0, 0, 0, line);
    } else if (out.k == RK_F64 && r.k == RK_I64) {
        emit(b, OP_I2F, RK_F64, out.r, r.r, 0, 0, 0, line);
    } else if (out.k == RK_I64 && r.k == RK_F64) {
        emit(b, OP_F2I, RK_I64, out.r, r.r, 0, 0, 0, line);
    } else {
        emit(b, OP_UNBOX, (u8)out.k, out.r, r.r, 0, 0, 0, line);
    }
}

static IrFunc *fn_code(Builder *b) { return b->fn; }

static void emit_unpack_target(Builder *b, AstNode *tgt, s32 seqr, int line) {
    if (b->failed) return;
    if (tgt->kind == AST_NAME) {
        Slot *us = slot_of(b, tgt->u.name.name);
        if (!us) {
            if (gdecl_has(b, tgt->u.name.name)) {
                s32 ni = intern_name(b, tgt->u.name.name);
                emit(b, OP_SET_GLOBAL, RK_OBJ, seqr, ni, 0, 0, 0, line);
                return;
            }
            if (!b->is_top || !sxl_ir_name_is_global(tgt->u.name.name)) {
                BAIL(b, "unpack target is not a local"); return;
            }
            top_global_mirror(b, tgt->u.name.name, seqr, line);
            return;
        }
        V udst = { us->k, us->idx }, usrc = { RK_OBJ, seqr };
        emit_copy(b, udst, usrc, line);
        if (b->is_top) top_global_mirror(b, tgt->u.name.name, seqr, line);
        return;
    }
    if (tgt->kind == AST_LIST || tgt->kind == AST_TUPLE) {
        size_t nn = tgt->u.list.count;
        emit(b, OP_UNPACKCHK, RK_I64, (s32)nn, seqr, 0, 0, 0, line);
        for (size_t ui = 0; ui < nn; ui++) {
            AstNode *tn = tgt->u.list.items[ui];
            if (tn->kind != AST_NAME && tn->kind != AST_LIST && tn->kind != AST_TUPLE) {
                BAIL(b, "unsupported unpack target"); return;
            }
            s32 ibx = tempv(b, RK_OBJ).r;
            emit(b, OP_BOX, RK_I64, ibx, const_i_reg(b, (s64)ui), 0, 0, 0, line);
            s32 ev = tempv(b, RK_OBJ).r;
            emit(b, OP_INDEX_DYN, RK_OBJ, ev, seqr, ibx, 0, 0, line);
            emit_unpack_target(b, tn, ev, line);
        }
        return;
    }
    BAIL(b, "unsupported unpack target");
}

static V emit_call(Builder *b, AstNode *e) {
    AstNode *callee = e->u.call.callee;
    int line = e->loc.line;

    if (e->u.call.kw_count > 0 || e->u.call.arg_count > 62) { BAIL(b, "keyword arguments"); return (V){ RK_OBJ, 0 }; }

    if (callee->kind == AST_NAME) {
        const char *nm = callee->u.name.name;
        if (strcmp(nm, "super") == 0 && e->u.call.arg_count == 0) {
            BAIL(b, "super() runs on the evaluator");
            return (V){ RK_OBJ, 0 };
        }
        Slot *sl = slot_of(b, nm);
        if (sl && sl->k == RK_OBJ) {
            s32 argc = (s32)e->u.call.arg_count;
            s32 base = b->n_o + b->t_o;
            b->t_o += argc > 0 ? argc : 1;
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                V a = emit_expr(b, e->u.call.args[i]);
                if (a.k != RK_OBJ) emit(b, OP_BOX, (u8)a.k, base + (s32)i, a.r, 0, expr_is_bool(b, e->u.call.args[i]) ? 1 : 0, 0, e->u.call.args[i]->loc.line);
                else emit(b, OP_MOV, RK_OBJ, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
            }
            if (argc == 0) base = 0;
            V out = tempv(b, RK_OBJ);
            emit(b, OP_CALL_DYN, RK_OBJ, out.r, sl->idx, argc, base, 0, line);
            return out;
        }
        SxlBuiltinFn bi = sxl_rt_builtin_lookup(nm);
        if (bi) {
            s32 argc = (s32)e->u.call.arg_count;
            s32 base = b->n_o + b->t_o;
            b->t_o += argc > 0 ? argc : 1;
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                V a = emit_expr(b, e->u.call.args[i]);
                if (a.k != RK_OBJ) emit(b, OP_BOX, (u8)a.k, base + (s32)i, a.r, 0, expr_is_bool(b, e->u.call.args[i]) ? 1 : 0, 0, e->u.call.args[i]->loc.line);
                else emit(b, OP_MOV, RK_OBJ, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
            }
            if (argc == 0) base = 0;
            V out = tempv(b, RK_OBJ);
            s32 bi_idx = intern_builtin(b, nm, bi);
            emit(b, OP_CALL_BUILTIN, RK_OBJ, out.r, bi_idx, argc, base, 0, line);
            return out;
        }
        s32 argc = (s32)e->u.call.arg_count;
        s32 base = b->n_o + b->t_o;
        b->t_o += argc > 0 ? argc : 1;
        for (size_t i = 0; i < e->u.call.arg_count; i++) {
            V a = emit_expr(b, e->u.call.args[i]);
            if (a.k != RK_OBJ) emit(b, OP_BOX, (u8)a.k, base + (s32)i, a.r, 0, expr_is_bool(b, e->u.call.args[i]) ? 1 : 0, 0, e->u.call.args[i]->loc.line);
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
        IrRegKind rk = retmap_get(nm);
        if (rk == RK_I64 || rk == RK_F64) {
            V t = tempv(b, rk);
            emit(b, OP_UNBOX, (u8)rk, t.r, out.r, 0, 0, 0, line);
            return t;
        }
        return out;
    }

    if (callee->kind == AST_LAMBDA) {
        V fv = emit_expr(b, callee);
        if (fv.k != RK_OBJ || b->failed) { BAIL(b, "lambda callee did not lower"); return (V){ RK_OBJ, 0 }; }
        s32 argc = (s32)e->u.call.arg_count;
        s32 base = b->n_o + b->t_o;
        b->t_o += argc > 0 ? argc : 1;
        for (size_t i = 0; i < e->u.call.arg_count; i++) {
            V a = emit_expr(b, e->u.call.args[i]);
            if (a.k != RK_OBJ) emit(b, OP_BOX, (u8)a.k, base + (s32)i, a.r, 0, expr_is_bool(b, e->u.call.args[i]) ? 1 : 0, 0, e->u.call.args[i]->loc.line);
            else emit(b, OP_MOV, RK_OBJ, base + (s32)i, a.r, 0, 0, 0, e->u.call.args[i]->loc.line);
        }
        if (argc == 0) base = 0;
        V out = tempv(b, RK_OBJ);
        emit(b, OP_CALL_DYN, RK_OBJ, out.r, fv.r, argc, base, 0, line);
        return out;
    }

    if (callee->kind == AST_ATTR) {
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
        s32 argc = (s32)e->u.call.arg_count;
        if (argc > 32) { BAIL(b, "too many call arguments"); return (V){ RK_OBJ, 0 }; }
        s32 argbase = b->n_o + b->t_o;
        b->t_o += argc;
        for (s32 i = 0; i < argc; i++) {
            V av = emit_expr(b, e->u.call.args[i]);
            s32 vo = av.r;
            if (av.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)av.k, t, av.r, 0, 0, 0, line); vo = t; }
            if (vo != argbase + i) {
                V srcv = { RK_OBJ, vo }, dstv = { RK_OBJ, argbase + i };
                emit(b, OP_MOV, RK_OBJ, dstv.r, srcv.r, 0, 0, 0, line);
            }
        }
        s64 packed = ((s64)mi << 20) | (s64)argbase;
        V out = tempv(b, RK_OBJ);
        emit(b, OP_CALL_METHOD, RK_OBJ, out.r, recv.r, argc, packed, 0, line);
        return out;
    }

    BAIL(b, "unsupported call form");
    return (V){ RK_OBJ, 0 };
}

static void emit_block_stmts(Builder *b, AstBlock *blk);

static void emit_assign_to(Builder *b, AstNode *target, V val, const AstNode *value_node, int line) {
    if (target->kind == AST_NAME) {
        {
            s32 cr = cell_reg(b, target->u.name.name);
            if (cr >= 0) {
                s32 vo = val.r;
                if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, expr_is_bool(b, value_node) ? 1 : 0, 0, line); vo = t; }
                emit(b, OP_CELL_SET, RK_OBJ, cr, vo, 0, 0, 0, line);
                return;
            }
        }
        Slot *s = slot_of(b, target->u.name.name);
        if (!s) {
            if (gdecl_has(b, target->u.name.name)) {
                s32 ni = intern_name(b, target->u.name.name);
                s32 vo = val.r;
                if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, expr_is_bool(b, value_node) ? 1 : 0, 0, line); vo = t; }
                emit(b, OP_SET_GLOBAL, RK_OBJ, vo, ni, 0, 0, 0, line);
                return;
            }
            if (!b->is_top || !sxl_ir_name_is_global(target->u.name.name)) { BAIL(b, "assignment to unknown local"); return; }
            s32 ni = intern_name(b, target->u.name.name);
            s32 vo = val.r;
            if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, expr_is_bool(b, value_node) ? 1 : 0, 0, line); vo = t; }
            emit(b, OP_SET_GLOBAL, RK_OBJ, vo, ni, 0, 0, 0, line);
            return;
        }
        V dst = { s->k, s->idx };
        if (dst.k == RK_OBJ && val.k != RK_OBJ) {
            s32 t = tempv(b, RK_OBJ).r;
            emit(b, OP_BOX, (u8)val.k, t, val.r, 0, expr_is_bool(b, value_node) ? 1 : 0, 0, line);
            val = (V){ RK_OBJ, t };
        }
        emit_copy(b, dst, val, line);
        return;
    }
    if (target->kind == AST_ATTR) {
        V obj = emit_expr(b, target->u.attr.obj);
        if (obj.k != RK_OBJ) { BAIL(b, "attribute assignment receiver is not an object"); return; }
        s32 mi = intern_name(b, target->u.attr.attr);
        s32 vo = val.r;
        if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, expr_is_bool(b, value_node) ? 1 : 0, 0, line); vo = t; }
        emit(b, OP_SET_ATTR, RK_OBJ, obj.r, mi, vo, 0, 0, line);
        return;
    }
    if (target->kind == AST_INDEX && !target->u.index.is_slice) {
        V obj = emit_expr(b, target->u.index.obj);
        V idx = emit_expr(b, target->u.index.index);
        if (target->u.index.obj->kind == AST_NAME) {
            Slot *s = slot_of(b, target->u.index.obj->u.name.name);
            if (s && s->elem >= 0 && s->k == RK_OBJ && obj.k == RK_OBJ) {
                s32 ir = idx.k == RK_I64 ? idx.r : -1;
                if (ir < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, idx.r, 0, 0, 0, line); ir = t.r; }
                IrOp code = s->elem == RK_I64 ? OP_SET_LIST_I : s->elem == RK_F64 ? OP_SET_LIST_F : OP_SET_LIST_O;
                if (val.k == (IrRegKind)s->elem || s->elem == RK_OBJ) {
                    emit(b, code, (u8)s->elem, obj.r, ir, val.r, 0, 0, line);
                } else if (val.k == RK_OBJ) {
                    s32 t = tempv(b, (IrRegKind)s->elem).r;
                    emit(b, OP_UNBOX, (u8)s->elem, t, val.r, 0, 0, 0, line);
                    emit(b, code, (u8)s->elem, obj.r, ir, t, 0, 0, line);
                } else {
                    s32 t = tempv(b, RK_OBJ).r;
                    emit(b, OP_BOX, (u8)val.k, t, val.r, 0, 0, 0, line);
                    emit(b, OP_SET_LIST_O, RK_OBJ, obj.r, ir, t, 0, 0, line);
                }
                return;
            }
        }
        s32 vo = val.r; if (val.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)val.k, t, val.r, 0, expr_is_bool(b, value_node) ? 1 : 0, 0, line); vo = t; }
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

static void lower_try(Builder *b, AstNode *s);
static void emit_stmt(Builder *b, AstNode *s) {
    if (b->failed || !s) return;
    switch (s->kind) {
        case AST_EXPR_STMT:
            if (s->u.block.body->count == 1)
                emit_expr(b, s->u.block.body->items[0]);
            break;
        case AST_ASSIGN: {
            if (s->u.assign.target->kind == AST_LIST || s->u.assign.target->kind == AST_TUPLE) {
                V v = emit_expr(b, s->u.assign.value);
                if (b->failed) break;
                if (v.k != RK_OBJ) {
                    s32 t = tempv(b, RK_OBJ).r;
                    emit(b, OP_BOX, (u8)v.k, t, v.r, 0, 0, 0, s->loc.line);
                    v.r = t; v.k = RK_OBJ;
                }
                emit_unpack_target(b, s->u.assign.target, v.r, s->loc.line);
                break;
            }
            if (s->u.assign.target->kind != AST_NAME && s->u.assign.target->kind != AST_INDEX &&
                s->u.assign.target->kind != AST_ATTR) { BAIL(b, "attribute assignment"); return; }
            V v = emit_expr(b, s->u.assign.value);
            emit_assign_to(b, s->u.assign.target, v, s->u.assign.value, s->loc.line);
            break; }
        case AST_AUGASSIGN: {
            BinOpKind op = s->u.augassign.op;
            AstNode *tgt = s->u.augassign.target;
            if (tgt->kind == AST_NAME) {
                if (gdecl_has(b, tgt->u.name.name)) {
                    s32 ni = intern_name(b, tgt->u.name.name);
                    V gv = tempv(b, RK_OBJ);
                    emit(b, OP_GET_GLOBAL, RK_OBJ, gv.r, ni, 0, 0, 0, s->loc.line);
                    V rhs = emit_expr(b, s->u.augassign.value);
                    s32 ro = rhs.r;
                    if (rhs.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)rhs.k, t, rhs.r, 0, 0, 0, s->loc.line); ro = t; }
                    V out = tempv(b, RK_OBJ);
                    emit(b, OP_BIN_DYN, RK_OBJ, out.r, gv.r, ro, op, 0, s->loc.line);
                    emit(b, OP_SET_GLOBAL, RK_OBJ, out.r, ni, 0, 0, 0, s->loc.line);
                    return;
                }
                {
                    s32 cr = cell_reg(b, tgt->u.name.name);
                    if (cr >= 0) {
                        V gv = tempv(b, RK_OBJ);
                        emit(b, OP_CELL_GET, RK_OBJ, gv.r, cr, 0, 0, 0, s->loc.line);
                        V rhs = emit_expr(b, s->u.augassign.value);
                        s32 ro = rhs.r;
                        if (rhs.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)rhs.k, t, rhs.r, 0, 0, 0, s->loc.line); ro = t; }
                        V out = tempv(b, RK_OBJ);
                        emit(b, OP_BIN_DYN, RK_OBJ, out.r, gv.r, ro, op, 0, s->loc.line);
                        emit(b, OP_CELL_SET, RK_OBJ, cr, out.r, 0, 0, 0, s->loc.line);
                        return;
                    }
                }
                Slot *sl = slot_of(b, tgt->u.name.name);
                if (!sl) {
                    if (!b->is_top || !sxl_ir_name_is_global(tgt->u.name.name)) { BAIL(b, "compound assign to unknown local"); return; }
                    s32 ni = intern_name(b, tgt->u.name.name);
                    V gv = tempv(b, RK_OBJ);
                    emit(b, OP_GET_GLOBAL, RK_OBJ, gv.r, ni, 0, 0, 0, s->loc.line);
                    V rhs = emit_expr(b, s->u.augassign.value);
                    s32 ro = rhs.r;
                    if (rhs.k != RK_OBJ) { s32 t = tempv(b, RK_OBJ).r; emit(b, OP_BOX, (u8)rhs.k, t, rhs.r, 0, 0, 0, s->loc.line); ro = t; }
                    V out = tempv(b, RK_OBJ);
                    emit(b, OP_BIN_DYN, RK_OBJ, out.r, gv.r, ro, op, 0, s->loc.line);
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
                if (n_ends >= 64) { BAIL(b, "too many if-branches"); return; }
                ends[n_ends++] = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, cl->loc.line);
                if (b->failed) return;
                fn_code(b)->code[jnext].imm = fn_code(b)->n_code;
            }
            if (s->u.if_stmt.else_branch) emit_block_stmts(b, s->u.if_stmt.else_branch);
            if (b->failed) return;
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
            if (b->failed) return;
            emit(b, OP_JMP, RK_I64, 0, 0, 0, cond_pc, 0, s->loc.line);
            s32 end = fn_code(b)->n_code;
            fn_code(b)->code[jend].imm = end;
            pop_loop(b, end, cond_pc);
            break; }
        case AST_FOR: {
            AstNode *iter = s->u.for_stmt.iterable;
            if (!for_is_range(s) &&
                (s->u.for_stmt.target->kind == AST_NAME ||
                 s->u.for_stmt.target->kind == AST_LIST ||
                 s->u.for_stmt.target->kind == AST_TUPLE) &&
                !s->u.for_stmt.else_branch) {
                Slot *ti = s->u.for_stmt.target->kind == AST_NAME
                     ? slot_of(b, s->u.for_stmt.target->u.name.name) : NULL;
                if (s->u.for_stmt.target->kind == AST_NAME &&
                    (!ti || ti->k != RK_OBJ)) { BAIL(b, "for target is not an object local"); return; }
                V src = emit_expr(b, iter);
                if (src.k != RK_OBJ) { BAIL(b, "for-in source is not an object"); return; }
                s32 seqr = tempv(b, RK_OBJ).r;
                emit(b, OP_ITER_SEQ, RK_OBJ, seqr, src.r, 0, 0, 0, s->loc.line);
                s32 lenr = tempv(b, RK_I64).r;
                emit(b, OP_LEN, RK_I64, lenr, seqr, 0, 0, 0, s->loc.line);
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
                emit(b, OP_INDEX_DYN, RK_OBJ, el, seqr, ib, 0, 0, s->loc.line);
                if (s->u.for_stmt.target->kind == AST_LIST || s->u.for_stmt.target->kind == AST_TUPLE) {
                    size_t nn = s->u.for_stmt.target->u.list.count;
                    emit(b, OP_UNPACKCHK, RK_I64, (s32)nn, el, 0, 0, 0, s->loc.line);
                    for (size_t ui = 0; ui < nn; ui++) {
                        AstNode *tn = s->u.for_stmt.target->u.list.items[ui];
                        if (tn->kind != AST_NAME) { BAIL(b, "nested unpack in for target"); return; }
                        Slot *us = slot_of(b, tn->u.name.name);
                        if (!us) { BAIL(b, "unpack target is not a local"); return; }
                        s32 ibx = tempv(b, RK_OBJ).r;
                        emit(b, OP_BOX, RK_I64, ibx, const_i_reg(b, (s64)ui), 0, 0, 0, s->loc.line);
                        s32 ev = tempv(b, RK_OBJ).r;
                        emit(b, OP_INDEX_DYN, RK_OBJ, ev, el, ibx, 0, 0, s->loc.line);
                        V udst = { us->k, us->idx }, usrc = { RK_OBJ, ev };
                        emit_copy(b, udst, usrc, s->loc.line);
                        if (b->is_top) top_global_mirror(b, tn->u.name.name, ev, s->loc.line);
                    }
                } else {
                V tdst = { RK_OBJ, ti->idx }, tsrc = { RK_OBJ, el };
                emit_copy(b, tdst, tsrc, s->loc.line);
                if (b->is_top) top_global_mirror(b, s->u.for_stmt.target->u.name.name, el, s->loc.line);
                }
                emit_block_stmts(b, s->u.for_stmt.body);
                s32 incr = fn_code(b)->n_code;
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
                iter->u.call.arg_count < 1 || iter->u.call.arg_count > 3) {
                BAIL(b, "for-in over non-literal range"); return;
            }
            bool rng_one = iter->u.call.arg_count == 1;
            Slot *ti = s->u.for_stmt.target->kind == AST_NAME
                     ? slot_of(b, s->u.for_stmt.target->u.name.name) : NULL;
            if (!ti || ti->k != RK_I64) { BAIL(b, "for target is not an integer local"); return; }
            V endv  = emit_expr(b, iter->u.call.args[rng_one ? 0 : 1]);
            s64 step = 1;
            if (iter->u.call.arg_count == 3) {
                if (iter->u.call.args[2]->kind != AST_INT) { BAIL(b, "non-literal range step"); return; }
                step = iter->u.call.args[2]->u.integer.v;
            }
            s32 bg;
            if (rng_one) {
                bg = tempv(b, RK_I64).r;
                emit(b, OP_LDC_I, RK_I64, bg, 0, 0, 0, 0, s->loc.line);
            } else {
                V begin = emit_expr(b, iter->u.call.args[0]);
                bg = begin.k == RK_I64 ? begin.r : -1;
                if (bg < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, begin.r, 0, 0, 0, s->loc.line); bg = t.r; }
            }
            s32 en = endv.k == RK_I64 ? endv.r : -1;
            if (en < 0) { V t = tempv(b, RK_I64); emit(b, OP_UNBOX, RK_I64, t.r, endv.r, 0, 0, 0, s->loc.line); en = t.r; }
            s32 hid = tempv(b, RK_I64).r;
            emit(b, OP_MOV, RK_I64, hid, bg, 0, 0, 0, s->loc.line);
            s32 cond_pc = fn_code(b)->n_code;
            s32 cmp = tempv(b, RK_I64).r;
            if (step > 0) emit(b, OP_LT_I, RK_I64, cmp, hid, en, 0, 0, s->loc.line);
            else          emit(b, OP_GT_I, RK_I64, cmp, hid, en, 0, 0, s->loc.line);
            s32 jend = emit(b, OP_JMPIFNOT, RK_I64, cmp, 0, 0, 0, 0, s->loc.line);
            push_loop(b);
            emit(b, OP_MOV, RK_I64, ti->idx, hid, 0, 0, 0, s->loc.line);
            {
                s32 cr = cell_reg(b, s->u.for_stmt.target->u.name.name);
                if (cr >= 0) {
                    s32 tb = tempv(b, RK_OBJ).r;
                    emit(b, OP_BOX, RK_I64, tb, hid, 0, 0, 0, s->loc.line);
                    emit(b, OP_CELL_SET, RK_OBJ, cr, tb, 0, 0, 0, s->loc.line);
                }
                if (b->is_top) {
                    s32 tg = tempv(b, RK_OBJ).r;
                    emit(b, OP_BOX, RK_I64, tg, hid, 0, 0, 0, s->loc.line);
                    top_global_mirror(b, s->u.for_stmt.target->u.name.name, tg, s->loc.line);
                }
            }
            emit_block_stmts(b, s->u.for_stmt.body);
            s32 incr = fn_code(b)->n_code;
            s32 stp = tempv(b, RK_I64).r;
            emit(b, OP_LDC_I, RK_I64, stp, 0, 0, step, 0, s->loc.line);
            emit(b, OP_ADD_I, RK_I64, hid, hid, stp, 0, 0, s->loc.line);
            emit(b, OP_JMP, RK_I64, 0, 0, 0, cond_pc, 0, s->loc.line);
            s32 end_pc = fn_code(b)->n_code;
            fn_code(b)->code[jend].imm = end_pc;
            pop_loop(b, end_pc, incr);
            break; }
        case AST_CLASS: {
            if (!b->is_top) { BAIL(b, "class definition inside a function"); return; }
            int line = s->loc.line;
            for (size_t mi = 0; mi < s->u.class_def.body->count; mi++) {
                AstNode *m = s->u.class_def.body->items[mi];
                if (!m || (m->kind != AST_FUNC && m->kind != AST_PASS)) {
                    BAIL(b, "class body with non-method statements");
                    return;
                }
            }
            s32 clsreg = tempv(b, RK_OBJ).r;
            {
                s32 ni = intern_name(b, s->u.class_def.name);
                emit(b, OP_NEW_CLASS, RK_OBJ, clsreg, ni, 0, 0, 0, line);
            }
            for (size_t mi = 0; mi < s->u.class_def.body->count; mi++) {
                AstNode *m = s->u.class_def.body->items[mi];
                if (!m || m->kind != AST_FUNC) continue;
                NameSet mcaps = {0};
                NameSet mencl = {0};
                for (size_t pi = 0; pi < m->u.func.param_count; pi++)
                    ns_add(&mencl, m->u.func.params[pi]);
                closure_capture_scan(m, &mencl, &mcaps);
                IrFunc *mf = sxl_ir_build_func_caps(m, mcaps.v, mcaps.n);
                if (!mf) {
                    char buf[256];
                    snprintf(buf, sizeof(buf), "class method not IR-lowerable: %s: %s",
                             s->u.class_def.name, sxl_ir_last_bail_why ? sxl_ir_last_bail_why : "?");
                    sxl_ir_last_bail_fn = NULL; sxl_ir_last_bail_why = NULL;
                    ns_free(&mcaps); ns_free(&mencl);
                    BAIL(b, strdup(buf));
                    return;
                }
                s32 midx = sxl_vm_registry_last();
                ns_free(&mcaps); ns_free(&mencl);
                if (midx < 0) { BAIL(b, "class method registry mismatch"); return; }
                s32 mreg = tempv(b, RK_OBJ).r;
                emit(b, OP_MAKE_FUNC, RK_OBJ, mreg, midx, 0, 0, 0, line);
                s32 mni = intern_name(b, m->u.func.name);
                emit(b, OP_ADD_METHOD, RK_OBJ, clsreg, mni, mreg, 0, 0, line);
            }
            for (size_t bi = 0; bi < s->u.class_def.base_count; bi++) {
                V bv = emit_expr(b, s->u.class_def.bases[bi]);
                if (bv.k != RK_OBJ) { BAIL(b, "base class is not an object"); return; }
                emit(b, OP_INHERIT, RK_OBJ, clsreg, bv.r, 0, 0, 0, line);
            }
            emit(b, OP_SET_GLOBAL, RK_OBJ, clsreg, intern_name(b, s->u.class_def.name), 0, 0, 0, line);
            break; }
        case AST_FUNC: {
            NameSet encl = {0};
            for (s32 pi = 0; pi < b->n_params_slots; pi++)
                ns_add(&encl, b->slots[pi].name);
            collect_bound_stmts(&encl, b->own_body);
            for (s32 ci = 0; ci < b->n_caps; ci++) ns_add(&encl, b->caps[ci]);
            NameSet caps = {0};
            closure_capture_scan(s, &encl, &caps);
            if (caps.n > 62) { ns_free(&encl); ns_free(&caps); BAIL(b, "too many closure captures"); return; }
            IrFunc *hf = sxl_ir_build_func_caps(s, caps.v, caps.n);
            if (!hf) {
                sxl_ir_last_bail_fn = NULL; sxl_ir_last_bail_why = NULL;
                ns_free(&encl); ns_free(&caps);
                BAIL(b, "nested function not IR-lowerable");
                return;
            }
            s32 hidx = sxl_vm_registry_last();
            if (hidx < 0) { ns_free(&encl); ns_free(&caps); BAIL(b, "nested function registry mismatch"); return; }
            s32 ncaps = caps.n;
            s32 base = b->n_o + b->t_o;
            b->t_o += ncaps;
            for (s32 i = 0; i < ncaps; i++) {
                s32 cr = cell_reg(b, caps.v[i]);
                if (cr < 0) { ns_free(&encl); ns_free(&caps); BAIL(b, "closure cell missing at MAKE_FUNC"); return; }
                if (cr != base + i) {
                    V sv = { RK_OBJ, cr }, dv = { RK_OBJ, base + i };
                    emit(b, OP_MOV, RK_OBJ, dv.r, sv.r, 0, 0, 0, s->loc.line);
                }
            }
            ns_free(&encl); ns_free(&caps);
            V out = tempv(b, RK_OBJ);
            emit(b, OP_MAKE_FUNC, RK_OBJ, out.r, hidx, ncaps, base, 0, s->loc.line);
            {
                Slot *ds = slot_of(b, s->u.func.name);
                if (ds) {
                    V dst = { ds->k, ds->idx }, srcv = { RK_OBJ, out.r };
                    emit_copy(b, dst, srcv, s->loc.line);
                } else {
                    s32 vo = out.r;
                    s32 ni = intern_name(b, s->u.func.name);
                    emit(b, OP_SET_GLOBAL, RK_OBJ, vo, ni, 0, 0, 0, s->loc.line);
                }
            }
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
        case AST_IMPORT:
            if (s->u.import.module) { BAIL(b, "from-import"); return; }
            {
                const char *bind_name = s->u.import.alias ? s->u.import.alias
                                                          : s->u.import.names[0];
                s32 ni = intern_name(b, s->u.import.names[0]);
                V mv = tempv(b, RK_OBJ);
                emit(b, OP_IMPORT, RK_OBJ, mv.r, ni, 0, 0, 0, s->loc.line);
                s32 bi = intern_name(b, bind_name);
                emit(b, OP_SET_GLOBAL, RK_OBJ, mv.r, bi, 0, 0, 0, s->loc.line);
            }
            break;
        case AST_TRY:
            lower_try(b, s);
            break;
        case AST_GLOBAL: case AST_NONLOCAL:
            break;
        case AST_DELETE: {
            for (size_t di = 0; di < s->u.names_list.name_count; di++) {
                const char *nm = s->u.names_list.names[di];
                if (cell_reg(b, nm) >= 0) { BAIL(b, "del of a closure-captured name"); return; }
                bool is_local = slot_of(b, nm) != NULL;
                bool is_global = gdecl_has(b, nm) || (b->is_top && sxl_ir_name_is_global(nm));
                if (!is_local && !is_global) { BAIL(b, "del of a name that is not bound"); return; }
                AstBlock *scan = (is_global && b->prog_root) ? b->prog_root : b->own_body;
                NameSet reads = {0}, bound = {0};
                refs_block(scan, &bound, &reads);
                ns_free(&bound);
                bool read_later = ns_has(&reads, nm);
                ns_free(&reads);
                if (read_later) { BAIL(b, "del of a name that is read later"); return; }
            }
            break;
        }
        default: {
            char buf[80];
            snprintf(buf, sizeof(buf), "unsupported statement kind %d", s->kind);
            BAIL(b, strdup(buf));
            break; }
    }
}

static bool stmt_escapes_try(AstNode *s);
static bool block_escapes_try(AstBlock *blk) {
    if (!blk) return false;
    for (size_t i = 0; i < blk->count; i++)
        if (stmt_escapes_try(blk->items[i])) return true;
    return false;
}
static bool stmt_escapes_try(AstNode *s) {
    if (!s) return false;
    switch (s->kind) {
        case AST_BREAK: case AST_CONTINUE: return true;
        case AST_IF:
            for (size_t c = 0; c < s->u.if_stmt.clause_count; c++)
                if (block_escapes_try((AstBlock *)s->u.if_stmt.clauses[c]->u.ternary.then_branch)) return true;
            return block_escapes_try(s->u.if_stmt.else_branch);
        case AST_TRY:
            return block_escapes_try((AstBlock *)s->u.try_stmt.try_body) ||
                   block_escapes_try(s->u.try_stmt.else_branch);
        case AST_WITH:
            return block_escapes_try((AstBlock *)s->u.try_stmt.try_body);
        default: return false;
    }
}

static void lower_try(Builder *b, AstNode *s) {
    if (s->u.try_stmt.handler_count != 1) { BAIL(b, "try with multiple/zero except clauses"); return; }
    if (s->u.try_stmt.finally_branch) { BAIL(b, "try/finally"); return; }
    if (s->u.try_stmt.else_branch) { BAIL(b, "try/else"); return; }
    if (block_escapes_try((AstBlock *)s->u.try_stmt.try_body)) {
        BAIL(b, "break/continue inside a try body"); return;
    }
    s32 push_pc = emit(b, OP_TRY_PUSH, RK_I64, 0, 0, 0, 0, 0, s->loc.line);
    emit_block_stmts(b, (AstBlock *)s->u.try_stmt.try_body);
    if (b->failed) return;
    emit(b, OP_TRY_POP, RK_I64, 0, 0, 0, 0, 0, s->loc.line);
    s32 jover = emit(b, OP_JMP, RK_I64, 0, 0, 0, 0, 0, s->loc.line);
    s32 handler_pc = fn_code(b)->n_code;
    fn_code(b)->code[push_pc].imm = handler_pc;
    AstNode *h = s->u.try_stmt.handlers[0];
    emit_block_stmts(b, (AstBlock *)h->u.kwarg.value);
    s32 end_pc = fn_code(b)->n_code;
    fn_code(b)->code[jover].imm = end_pc;
}

static void emit_block_stmts(Builder *b, AstBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count && !b->failed; i++)
        emit_stmt(b, blk->items[i]);
}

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

static void scan_unpack_names(AstNode *tgt) {
    if (!tgt) return;
    if (tgt->kind == AST_NAME) { mod_global_add(tgt->u.name.name); return; }
    if (tgt->kind == AST_LIST || tgt->kind == AST_TUPLE) {
        for (size_t i = 0; i < tgt->u.list.count; i++) scan_unpack_names(tgt->u.list.items[i]);
    }
}

static void scan_globals_stmt(AstNode *s) {
    if (!s) return;
    switch (s->kind) {
        case AST_ASSIGN:
            if (s->u.assign.target->kind == AST_NAME) mod_global_add(s->u.assign.target->u.name.name);
            if (s->u.assign.target->kind == AST_LIST || s->u.assign.target->kind == AST_TUPLE)
                scan_unpack_names(s->u.assign.target);
            break;
        case AST_AUGASSIGN:
            if (s->u.augassign.target->kind == AST_NAME) mod_global_add(s->u.augassign.target->u.name.name);
            break;
        case AST_TRY:
            scan_globals_block((AstBlock *)s->u.try_stmt.try_body);
            for (size_t hi = 0; hi < s->u.try_stmt.handler_count; hi++)
                scan_globals_block((AstBlock *)s->u.try_stmt.handlers[hi]->u.kwarg.value);
            scan_globals_block(s->u.try_stmt.else_branch);
            break;
        case AST_FOR:
            if (s->u.for_stmt.target->kind == AST_NAME) mod_global_add(s->u.for_stmt.target->u.name.name);
            scan_globals_block(s->u.for_stmt.body);
            break;
        case AST_CLASS:
            mod_global_add(s->u.class_def.name);
            break;
        case AST_IMPORT:
            if (!s->u.import.module) {
                mod_global_add(s->u.import.alias ? s->u.import.alias : s->u.import.names[0]);
            } else if (s->u.import.name_count) {
                for (size_t k = 0; k < s->u.import.name_count; k++)
                    mod_global_add(s->u.import.names[k]);
            }
            break;
        case AST_FUNC: {
            if (s->u.func.name) mod_global_add(s->u.func.name);
            AstBlock *fb = s->u.func.body;
            for (size_t k = 0; fb && k < fb->count; k++) {
                AstNode *fs = fb->items[k];
                if (fs && fs->kind == AST_GLOBAL)
                    for (size_t q = 0; q < fs->u.names_list.name_count; q++)
                        mod_global_add(fs->u.names_list.names[q]);
            }
            break; }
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
    ns_free(&g_gate_modules);
    memset(&g_gate_modules, 0, sizeof g_gate_modules);
    if (!prog) return;
    for (size_t i = 0; i < prog->count; i++) {
        AstNode *s = prog->items[i];
        if (s && s->kind == AST_IMPORT && s->u.import.names &&
            s->u.import.names[0]) {
            const char *bind = s->u.import.alias ? s->u.import.alias
                                                 : s->u.import.names[0];
            ns_add(&g_gate_modules, bind);
        }
    }
    scan_globals_block(prog);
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
                        k = RK_I64; break;
                    case SXLT_F32: case SXLT_F64: k = RK_F64; break;
                    case SXLT_BOOL:
                        k = RK_OBJ; break;
                    default: k = RK_OBJ;
                }
            }
            sxl_type_arena_free(&ta);
        }
        retmap_add(s->u.func.name, k);
    }
}

static bool node_has_yield_ir(AstNode *n) {
    if (!n) return false;
    if (n->kind == AST_YIELD) return true;
    if (n->kind == AST_FUNC || n->kind == AST_LAMBDA) return false;
    switch (n->kind) {
        case AST_BINOP: return node_has_yield_ir(n->u.binop.lhs) || node_has_yield_ir(n->u.binop.rhs);
        case AST_LOGICAL: return node_has_yield_ir(n->u.logical.lhs) || node_has_yield_ir(n->u.logical.rhs);
        case AST_UNARY: case AST_AWAIT: case AST_YIELD: return node_has_yield_ir(n->u.await_expr.expr);
        case AST_CALL: {
            if (node_has_yield_ir(n->u.call.callee)) return true;
            for (size_t i = 0; i < n->u.call.arg_count; i++)
                if (node_has_yield_ir(n->u.call.args[i])) return true;
            return false;
        }
        case AST_ASSIGN: return node_has_yield_ir(n->u.assign.value);
        case AST_AUGASSIGN: return node_has_yield_ir(n->u.augassign.value);
        case AST_EXPR_STMT: {
            AstBlock *bb = n->u.block.body;
            return bb && bb->count > 0 && node_has_yield_ir(bb->items[0]);
        }
        case AST_FOR: {
            if (node_has_yield_ir(n->u.for_stmt.iterable)) return true;
            for (size_t i = 0; i < n->u.for_stmt.body->count; i++)
                if (node_has_yield_ir(n->u.for_stmt.body->items[i])) return true;
            if (n->u.for_stmt.else_branch)
                for (size_t i = 0; i < n->u.for_stmt.else_branch->count; i++)
                    if (node_has_yield_ir(n->u.for_stmt.else_branch->items[i])) return true;
            return false;
        }
        case AST_WHILE: {
            if (node_has_yield_ir(n->u.while_stmt.cond)) return true;
            for (size_t i = 0; i < n->u.while_stmt.body->count; i++)
                if (node_has_yield_ir(n->u.while_stmt.body->items[i])) return true;
            return false;
        }
        default: return false;
    }
}

static bool stmts_have_yield_ir(AstBlock *b) {
    if (!b) return false;
    for (size_t i = 0; i < b->count; i++)
        if (node_has_yield_ir(b->items[i])) return true;
    return false;
}

IrFunc *sxl_ir_build_func(AstNode *func_node) {
    return sxl_ir_build_func_caps(func_node, NULL, 0);
}

int sxl_ir_gate_aot_lenient = 0;
static NameSet g_gate_locals;
static NameSet g_gate_globals;

static bool gate_module_pure(const char *nm) {
    return nm && strcmp(nm, "fs") != 0 && strcmp(nm, "tui") != 0;
}

static bool gate_attr_call_observable(AstNode *recv) {
    if (!recv || recv->kind != AST_NAME) return true;
    const char *rn = recv->u.name.name;
    if (ns_has(&g_gate_locals, rn)) return false;
    if (ns_has(&g_gate_modules, rn)) return !gate_module_pure(rn);
    return !sxl_ir_gate_aot_lenient;
}

static bool node_calls_module_attr(AstNode *n);
static bool block_calls_module_attr(AstBlock *bl);

static void gate_bind_targets(NameSet *out, AstNode *t) {
    if (!t) return;
    if (t->kind == AST_NAME) {
        if (ns_has(&g_gate_globals, t->u.name.name)) return;
        ns_add(out, t->u.name.name);
        return;
    }
    if (t->kind == AST_LIST || t->kind == AST_TUPLE)
        for (size_t i = 0; i < t->u.list.count; i++)
            gate_bind_targets(out, t->u.list.items[i]);
}

static void gate_bind_stmts(NameSet *out, AstBlock *blk) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) {
        AstNode *s = blk->items[i];
        if (!s) continue;
        switch (s->kind) {
            case AST_EXPR_STMT:
                if (s->u.block.body)
                    for (size_t k = 0; k < s->u.block.body->count; k++)
                        scan_assigned_expr(s->u.block.body->items[k], out);
                break;
            case AST_ASSIGN:
                gate_bind_targets(out, s->u.assign.target);
                if (s->u.assign.value) scan_assigned_expr(s->u.assign.value, out);
                break;
            case AST_AUGASSIGN:
                gate_bind_targets(out, s->u.augassign.target);
                if (s->u.augassign.value) scan_assigned_expr(s->u.augassign.value, out);
                break;
            case AST_FOR:
                gate_bind_targets(out, s->u.for_stmt.target);
                if (s->u.for_stmt.iterable)
                    scan_assigned_expr(s->u.for_stmt.iterable, out);
                gate_bind_stmts(out, s->u.for_stmt.body);
                break;
            case AST_WHILE:
                if (s->u.while_stmt.cond)
                    scan_assigned_expr(s->u.while_stmt.cond, out);
                gate_bind_stmts(out, s->u.while_stmt.body);
                break;
            case AST_IF:
                for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
                    AstNode *cl = s->u.if_stmt.clauses[c];
                    if (cl->u.ternary.cond)
                        scan_assigned_expr(cl->u.ternary.cond, out);
                    gate_bind_stmts(out, (AstBlock *)cl->u.ternary.then_branch);
                }
                gate_bind_stmts(out, (AstBlock *)s->u.if_stmt.else_branch);
                break;
            case AST_RETURN:
                if (s->u.ret.value) scan_assigned_expr(s->u.ret.value, out);
                break;
            case AST_GLOBAL:
                for (size_t k = 0; k < s->u.names_list.name_count; k++)
                    ns_add(&g_gate_globals, s->u.names_list.names[k]);
                break;
            default: break;
        }
    }
}

static void gate_setup(AstNode *func_node) {
    ns_free(&g_gate_locals); ns_free(&g_gate_globals);
    memset(&g_gate_locals, 0, sizeof g_gate_locals);
    memset(&g_gate_globals, 0, sizeof g_gate_globals);
    if (!func_node || func_node->kind != AST_FUNC) return;
    for (size_t i = 0; i < func_node->u.func.param_count; i++)
        if (func_node->u.func.params[i])
            ns_add(&g_gate_locals, func_node->u.func.params[i]);
    gate_bind_stmts(&g_gate_locals, func_node->u.func.body);
}

static void gate_teardown(void) {
    ns_free(&g_gate_locals); ns_free(&g_gate_globals);
    memset(&g_gate_locals, 0, sizeof g_gate_locals);
    memset(&g_gate_globals, 0, sizeof g_gate_globals);
}

static bool assign_target_escapes(AstNode *t) {
    if (!t || sxl_ir_gate_aot_lenient) return false;
    switch (t->kind) {
        case AST_NAME:
            return !ns_has(&g_gate_locals, t->u.name.name);
        case AST_INDEX:
            if (t->u.index.obj && t->u.index.obj->kind == AST_NAME) {
                if (!ns_has(&g_gate_locals, t->u.index.obj->u.name.name))
                    return true;
                return t->u.index.index && node_calls_module_attr(t->u.index.index);
            }
            return true;
        case AST_ATTR:
            if (t->u.attr.obj && t->u.attr.obj->kind == AST_NAME)
                return !ns_has(&g_gate_locals, t->u.attr.obj->u.name.name);
            return true;
        case AST_LIST:
            return false;
        default:
            return true;
    }
}

static bool node_calls_module_attr(AstNode *n) {
    if (!n) return false;
    switch (n->kind) {
        case AST_CALL:
            if (n->u.call.callee && n->u.call.callee->kind == AST_ATTR) {
                if (gate_attr_call_observable(n->u.call.callee->u.attr.obj))
                    return true;
            }
            for (size_t i = 0; i < n->u.call.arg_count; i++)
                if (node_calls_module_attr(n->u.call.args[i])) return true;
            return node_calls_module_attr(n->u.call.callee);
        case AST_BLOCK: {
            AstBlock *bl = (AstBlock *)n;
            for (size_t i = 0; i < bl->count; i++)
                if (node_calls_module_attr(bl->items[i])) return true;
            return false;
        }
        case AST_ASSIGN:
            if (assign_target_escapes(n->u.assign.target)) return true;
            return node_calls_module_attr(n->u.assign.value);
        case AST_AUGASSIGN:
            if (assign_target_escapes(n->u.augassign.target)) return true;
            return node_calls_module_attr(n->u.augassign.value);
        case AST_BINOP:
            return node_calls_module_attr(n->u.binop.lhs) ||
                   node_calls_module_attr(n->u.binop.rhs);
        case AST_EXPR_STMT:
            if (!n->u.block.body) return false;
            for (size_t i = 0; i < n->u.block.body->count; i++)
                if (node_calls_module_attr(n->u.block.body->items[i])) return true;
            return false;
        case AST_RETURN:
            return node_calls_module_attr(n->u.ret.value);
        case AST_IF: {
            for (size_t ci = 0; ci < n->u.if_stmt.clause_count; ci++) {
                AstNode *cl = n->u.if_stmt.clauses[ci];
                if (node_calls_module_attr(cl->u.ternary.cond) ||
                    block_calls_module_attr((AstBlock *)cl->u.ternary.then_branch)) return true;
            }
            return block_calls_module_attr((AstBlock *)n->u.if_stmt.else_branch);
        }
        case AST_WHILE:
            return node_calls_module_attr(n->u.while_stmt.cond) ||
                   block_calls_module_attr((AstBlock *)n->u.while_stmt.body);
        case AST_FOR:
            return node_calls_module_attr(n->u.for_stmt.iterable) ||
                   block_calls_module_attr((AstBlock *)n->u.for_stmt.body);
        case AST_INDEX:
            return node_calls_module_attr(n->u.index.obj) ||
                   node_calls_module_attr(n->u.index.index);
        case AST_TERNARY:
            return node_calls_module_attr(n->u.ternary.cond) ||
                   node_calls_module_attr(n->u.ternary.then_branch) ||
                   node_calls_module_attr(n->u.ternary.else_branch);
        default:
            return false;
    }
}

static bool block_calls_module_attr(AstBlock *bl) {
    if (!bl) return false;
    for (size_t i = 0; i < bl->count; i++)
        if (node_calls_module_attr(bl->items[i])) return true;
    return false;
}

int ir_func_calls_module_attr(AstNode *func_node) {
    if (!func_node || func_node->kind != AST_FUNC) return 0;
    if (!func_node->u.func.body) return 0;
    gate_setup(func_node);
    bool r = block_calls_module_attr(func_node->u.func.body);
    gate_teardown();
    return r ? 1 : 0;
}

static bool ir_side_names(AstNode *n, char **names, int n_names) {
    if (!n) return false;
    switch (n->kind) {
        case AST_CALL:
            if (n->u.call.callee && n->u.call.callee->kind == AST_NAME) {
                for (int k = 0; k < n_names; k++)
                    if (strcmp(n->u.call.callee->u.name.name, names[k]) == 0) return true;
            }
            for (size_t i = 0; i < n->u.call.arg_count; i++)
                if (ir_side_names(n->u.call.args[i], names, n_names)) return true;
            return node_calls_module_attr(n->u.call.callee);
        case AST_BLOCK: {
            for (size_t i = 0; i < ((AstBlock *)n)->count; i++)
                if (ir_side_names(((AstBlock *)n)->items[i], names, n_names)) return true;
            return false;
        }
        case AST_ASSIGN:
            return ir_side_names(n->u.assign.value, names, n_names);
        case AST_AUGASSIGN:
            return ir_side_names(n->u.augassign.value, names, n_names);
        case AST_BINOP:
            return ir_side_names(n->u.binop.lhs, names, n_names) ||
                   ir_side_names(n->u.binop.rhs, names, n_names);
        default: break;
    }
    return false;
}

int ir_func_calls_side_effect(AstNode *func_node, char **names, int n_names) {
    if (!func_node || func_node->kind != AST_FUNC) return 1;
    if (ir_func_calls_module_attr(func_node)) return 1;
    if (n_names <= 0 || !func_node->u.func.body) return 0;
    gate_setup(func_node);
    AstBlock *bl = func_node->u.func.body;
    for (size_t i = 0; i < bl->count; i++) {
        AstNode *st = bl->items[i];
        if (!st || st->kind != AST_EXPR_STMT || !st->u.block.body) continue;
        AstBlock *eb = (AstBlock *)st->u.block.body;
        for (size_t k = 0; k < eb->count; k++) {
            AstNode *e = eb->items[k];
            if (e && e->kind == AST_CALL && e->u.call.callee &&
                e->u.call.callee->kind == AST_NAME) {
                for (int q = 0; q < n_names; q++)
                    if (strcmp(e->u.call.callee->u.name.name, names[q]) == 0) {
                        gate_teardown();
                        return 1;
                    }
            }
        }
    }
    gate_teardown();
    return 0;
}

IrFunc *sxl_ir_build_func_caps(AstNode *func_node, char **caps_names, s32 n_caps) {
    if (!func_node || func_node->kind != AST_FUNC) return NULL;
    if (!sxl_vm_enabled) return NULL;
    if (func_node->u.func.is_async) return NULL;
    if (func_node->u.func.type_param_count > 0) return NULL;
    if (func_node->u.func.kwargs_name) return NULL;
    if (ir_func_calls_module_attr(func_node)) return NULL;
    if (func_node->u.func.defaults) {
        for (size_t i = 0; i < func_node->u.func.param_count; i++) {
            AstNode *d = func_node->u.func.defaults[i];
            if (!d) continue;
            if (d->kind != AST_INT && d->kind != AST_FLOAT && d->kind != AST_STRING &&
                d->kind != AST_BOOL && d->kind != AST_NONE) return NULL;
        }
    }

    Builder b; memset(&b, 0, sizeof(b));
    b.fname = func_node->u.func.name;
    b.n_caps = n_caps;
    b.caps = caps_names;
    b.fn = calloc(1, sizeof(IrFunc));
    b.fn->name = strdup(func_node->u.func.name);
    b.ret_kind = retmap_get(func_node->u.func.name);
    b.fn->ret_kind = b.ret_kind;

    b.fn->n_params = (s32)(func_node->u.func.param_count + (size_t)n_caps);
    b.fn->param_kinds = calloc(b.fn->n_params ? b.fn->n_params : 1, sizeof(IrRegKind));
    sxl_type_arena_init(&b.types); b.have_types = true;
    for (size_t i = 0; i < func_node->u.func.param_count; i++) {
        IrRegKind k = RK_OBJ;
        if (func_node->u.func.param_types && func_node->u.func.param_types[i])
            k = annot_to_kind(&b, func_node->u.func.param_types[i], NULL);
        b.fn->param_kinds[i] = k;
        if (b.n_slots >= b.cap_slots) { b.cap_slots = b.cap_slots ? b.cap_slots * 2 : 16; b.slots = realloc(b.slots, b.cap_slots * sizeof(Slot)); }
        b.slots[b.n_slots++] = (Slot){ strdup(func_node->u.func.params[i]), k, -1, -1 };
    }
    for (s32 i = 0; i < n_caps; i++) {
        b.fn->param_kinds[func_node->u.func.param_count + i] = RK_OBJ;
        if (b.n_slots >= b.cap_slots) { b.cap_slots = b.cap_slots ? b.cap_slots * 2 : 16; b.slots = realloc(b.slots, b.cap_slots * sizeof(Slot)); }
        b.slots[b.n_slots++] = (Slot){ strdup(caps_names[i]), RK_OBJ, -1, -1 };
    }
    s32 n_pslots = b.n_slots;
    b.own_body = func_node->u.func.body;
    b.n_params_slots = b.n_slots;
    if (func_node->u.func.defaults) {
        b.fn->param_has_default = calloc((size_t)(b.fn->n_params ? b.fn->n_params : 1), 1);
        b.fn->param_defaults = calloc((size_t)(b.fn->n_params ? b.fn->n_params : 1), sizeof(SxlValue));
        for (size_t i = 0; i < func_node->u.func.param_count; i++) {
            AstNode *d = func_node->u.func.defaults[i];
            if (!d) continue;
            SxlValue v = {0};
            switch (d->kind) {
                case AST_INT:    v.kind = VAL_INT; v.u.i = d->u.integer.v; break;
                case AST_FLOAT:  v.kind = VAL_FLOAT; v.u.f = d->u.floating.v; break;
                case AST_STRING: v = sxl_rt_make_string(d->u.string.v, d->u.string.len); break;
                case AST_BOOL:   v.kind = VAL_BOOL; v.u.b = d->u.boolean.v; break;
                default:         v.kind = VAL_NONE; break;
            }
            b.fn->param_has_default[i] = 1;
            b.fn->param_defaults[i] = v;
        }
    }
    if (stmts_have_yield_ir(func_node->u.func.body)) {
        b.failed = true;
        b.fail_why = "generator functions run on the evaluator";
        goto bail;
    }

    if (func_node->u.func.vararg_index >= 0) {
        b.failed = true;
        b.fail_why = "vararg (*args) functions run on the evaluator";
        goto bail;
    }

    collect_block(&b, func_node->u.func.body);
    if (b.failed) goto bail;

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

    {
        b.fn->n_caps = n_caps;
        b.fn->caps_name_idx = calloc((size_t)(n_caps ? n_caps : 1), sizeof(s32));
        for (s32 i = 0; i < n_caps; i++) {
            s32 ni = -1;
            for (s32 k = 0; k < b.fn->n_names; k++)
                if (strcmp(b.fn->names[k], caps_names[i]) == 0) { ni = k; break; }
            if (ni < 0) {
                if (b.fn->n_names >= b.fn->cap_names) {
                    b.fn->cap_names = b.fn->cap_names ? b.fn->cap_names * 2 : 8;
                    b.fn->names = realloc(b.fn->names, (size_t)b.fn->cap_names * sizeof(char *));
                }
                ni = b.fn->n_names++;
                b.fn->names[ni] = strdup(caps_names[i]);
            }
            b.fn->caps_name_idx[i] = ni;
            Slot *cs = slot_of(&b, caps_names[i]);
            s32 found = -1;
            for (s32 ci = 0; ci < b.n_cells; ci++)
                if (strcmp(b.cells[ci].name, caps_names[i]) == 0) { found = ci; break; }
            if (found >= 0) b.cells[found].reg = cs->idx;
            else {
                if (b.n_cells >= b.cap_cells) {
                    b.cap_cells = b.cap_cells ? b.cap_cells * 2 : 8;
                    b.cells = realloc(b.cells, (size_t)b.cap_cells * sizeof(*b.cells));
                }
                b.cells[b.n_cells].name = strdup(caps_names[i]);
                b.cells[b.n_cells].reg = cs->idx;
                b.n_cells++;
            }
        }
        for (s32 i = 0; i < b.n_cells; i++) {
            if (b.cells[i].reg >= 0) continue;
            Slot *ls = slot_of(&b, b.cells[i].name);
            s32 reg = tempv(&b, RK_OBJ).r;
            b.cells[i].reg = reg;
            s32 init;
            if (ls && (ls - b.slots) < n_pslots) {
                if (ls->k == RK_OBJ) {
                    init = ls->idx;
                } else {
                    init = tempv(&b, RK_OBJ).r;
                    emit(&b, OP_BOX, (u8)ls->k, init, ls->idx, 0, 0, 0, 0);
                }
            } else {
                SxlValue none = {0}; none.kind = VAL_NONE;
                init = intern_const(&b, none);
            }
            emit(&b, OP_NEW_CELL, RK_OBJ, reg, init, 0, 0, 0, 0);
        }
    }

    emit_block_stmts(&b, func_node->u.func.body);
    if (b.failed) goto bail;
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


const char *sxl_ir_last_bail_fn  = NULL;
const char *sxl_ir_last_bail_why = NULL;

IrFunc *sxl_ir_build_top(AstBlock *prog) {
    if (!sxl_vm_enabled) return NULL;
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
    b.prog_root = prog;
    b.fn = calloc(1, sizeof(IrFunc));
    b.fn->name = strdup("__top__");
    b.ret_kind = RK_OBJ;
    b.fn->ret_kind = RK_OBJ;
    b.fn->n_params = 0;
    b.fn->param_kinds = calloc(1, sizeof(IrRegKind));
    sxl_type_arena_init(&b.types); b.have_types = true;

    b.top_has_defs = b.top_has_dir = false;
    top_scan_stmts(&b, prog);

    collect_block(&b, &filtered);
    if (!b.failed) {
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
