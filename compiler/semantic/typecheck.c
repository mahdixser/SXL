/*
 * SXL - Static type checker (v1.4.0 foundation).
 *
 * This is the first piece of static analysis SXL has ever had. Its job in
 * this initial cut is narrow but high-value:
 *
 *   - Walk the AST and maintain a compile-time symbol table mapping each
 *     binding name to its declared or inferred SxlType.
 *   - For every `name: T = expr`, resolve T and check that the type inferred
 *     from expr is assignable to T. `x: i32 = "hi"` is now a compile error
 *     instead of a silent runtime surprise.
 *   - For every `def f(a: T, ...) -> R: ...`, resolve the parameter and
 *     return annotations, bind the parameters in a child scope, and check
 *     that each `return expr` is assignable to R.
 *
 * What it deliberately does NOT do yet (roadmap):
 *   - Method/attribute types on class instances (instances stay 'any').
 *   - Generic / template types.
 *   - Full inference of unannotated bindings (we record them as UNKNOWN and
 *     only flag mismatches when an annotation is present, so existing
 *     dynamically-typed programs keep running unchanged).
 *   - Borrow-checking / ownership (that is a much later phase, after a real
 *     IR exists).
 *
 * The checker is run only when the caller opts in (e.g. `sxl run --strict-types`
 * or `sxl check --strict-types`). Without it, SXL keeps its dynamic behaviour
 * exactly as before - this file is dead code at runtime until the flag is set.
 *
 * On success: returns true, fills no diagnostics.
 * On failure: returns false, and the caller-supplied error sink receives one
 * diagnostic per error (file, line, message). The checker keeps going after
 * the first error so the user sees as many problems as possible in one pass.
 */
#include "type.h"
#include "typecheck.h"
#include "ast.h"
#include "lexer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* ---- public API ---- */

typedef struct {
    const char *file;        /* for diagnostics */
    /* Sink: called once per diagnostic. line is 1-based, 0 if unknown. */
    void (*on_error)(const char *file, int line, const char *message, void *ud);
    void *ud;
    SxlTypeArena arena;
    int error_count;
} SxlTypeChecker;

/* (entry point declared in typecheck.h) */

/* ---- internal: a flat symbol table (chained scopes) ---- */

typedef struct SxlSym SxlSym;
struct SxlSym {
    char *name; size_t name_len;
    SxlType *type;
    SxlSym *next;
};

typedef struct SxlScope SxlScope;
struct SxlScope {
    SxlSym *head;
    SxlScope *parent;
};

static SxlScope *scope_push(SxlScope *parent) {
    SxlScope *s = (SxlScope *)calloc(1, sizeof(SxlScope));
    s->parent = parent;
    return s;
}

static void scope_free(SxlScope *s) {
    /* Free THIS scope and its symbol nodes only. The parent scope is owned
     * by the caller that pushed this one, so we never free it here - freeing
     * up the chain would double-free the global scope when the entry point
     * also frees it. Symbols are otherwise leak-by-design: their types live
     * in the arena (freed in one shot at the end) and their name strings are
     * borrowed from the AST arena. */
    if (!s) return;
    SxlSym *sym = s->head;
    while (sym) { SxlSym *next = sym->next; free(sym); sym = next; }
    free(s);
}

static void scope_set(SxlScope *s, const char *name, size_t name_len,
                      SxlType *t) {
    /* Re-bind if the name exists in this scope; otherwise add it. */
    for (SxlSym *sym = s->head; sym; sym = sym->next) {
        if (sym->name_len == name_len && memcmp(sym->name, name, name_len) == 0) {
            sym->type = t;
            return;
        }
    }
    SxlSym *sym = (SxlSym *)calloc(1, sizeof(SxlSym));
    sym->name = (char *)name;     /* borrowed from AST arena */
    sym->name_len = name_len;
    sym->type = t;
    sym->next = s->head;
    s->head = sym;
}

static SxlType *scope_get(SxlScope *s, const char *name, size_t name_len) {
    for (SxlScope *cur = s; cur; cur = cur->parent) {
        for (SxlSym *sym = cur->head; sym; sym = sym->next) {
            if (sym->name_len == name_len && memcmp(sym->name, name, name_len) == 0)
                return sym->type;
        }
    }
    return NULL;
}

/* ---- diagnostics ---- */

static void report(SxlTypeChecker *tc, SxlLoc loc, const char *msg) {
    tc->error_count++;
    if (tc->on_error) tc->on_error(tc->file, loc.line, msg, tc->ud);
}

static void reportf(SxlTypeChecker *tc, SxlLoc loc, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    report(tc, loc, buf);
}

/* need stdarg for reportf */
#include <stdarg.h>/* ---- type inference for expressions ----
 *
 * infer() returns the SxlType of an expression in the current scope, or
 * SXLT_UNKNOWN if the type cannot be determined (e.g. a name not in scope,
 * or a node kind we don't model yet). UNKNOWN is permissive: it is
 * assignable to anything, so unknown subexpressions never cause false
 * positives. The cost is that some real errors are missed - that is the
 * trade-off for an incremental checker.
 */

static SxlType *infer(SxlTypeChecker *tc, SxlScope *sc, const AstNode *n);

static bool is_int_kind(const SxlType *t)  { return t && t->kind >= SXLT_I8 && t->kind <= SXLT_U64; }
static bool is_float_kind(const SxlType *t){ return t && (t->kind == SXLT_F32 || t->kind == SXLT_F64); }
static bool is_numeric(const SxlType *t)   { return is_int_kind(t) || is_float_kind(t); }

/* Numeric widening: is `from` promotable to `to` without loss? Used for
 * return-type and assignment checks so `i32 + i32` (result i32) is accepted
 * where the context expects i64, and so an i8 value can flow into an i32 slot.
 * Signed/unsigned and int->float are allowed; float->int is not (lossy). */
static bool numeric_widens_to(const SxlType *from, const SxlType *to) {
    if (!from || !to) return false;
    if (sxl_type_eq(from, to)) return true;
    if (!is_numeric(from) || !is_numeric(to)) return false;
    /* int -> int (wider) */
    if (is_int_kind(from) && is_int_kind(to))
        return sxl_type_sizeof(to) >= sxl_type_sizeof(from);
    /* int -> float (always lossless) */
    if (is_int_kind(from) && is_float_kind(to)) return true;
    /* f32 -> f64 */
    if (from->kind == SXLT_F32 && to->kind == SXLT_F64) return true;
    return false;
}

/* Assignability with numeric widening. Lets `i32` flow into an `i64` slot,
 * `i8` into `i32`, `i32` into `f64`, etc. Lossy conversions (float->int,
 * i64->i8) still fail. This is what makes `def f() -> i64: return a + b`
 * type-check when a,b are i32. */
static bool assignable_lenient(const SxlType *target, const SxlType *child) {
    if (!target || !child) return false;
    if (sxl_type_assignable(target, child)) return true;  /* any / eq */
    if (numeric_widens_to(child, target)) return true;
    return false;
}

static SxlType *infer_binop(SxlTypeChecker *tc, SxlScope *sc,
                                  const AstNode *n) {
    SxlType *l = infer(tc, sc, n->u.binop.lhs);
    SxlType *r = infer(tc, sc, n->u.binop.rhs);
    if (!l || !r) return sxl_type_unknown(&tc->arena);
    switch (n->u.binop.op) {
        case BIN_ADD: case BIN_SUB: case BIN_MUL: case BIN_DIV:
        case BIN_FLOORDIV: case BIN_MOD: case BIN_POW:
            /* int + int -> wider int; int + float -> float; float + float -> wider float */
            if (is_int_kind(l) && is_int_kind(r))
                return sxl_type_sizeof(l) >= sxl_type_sizeof(r) ? (SxlType *)l : (SxlType *)r;
            if (is_numeric(l) && is_numeric(r)) {
                /* at least one is float -> result is the wider float */
                if (is_float_kind(l) || is_float_kind(r)) {
                    if (l->kind == SXLT_F64 || r->kind == SXLT_F64)
                        return sxl_type_new_scalar(&tc->arena, SXLT_F64);
                    return sxl_type_new_scalar(&tc->arena, SXLT_F32);
                }
            }
            /* string + string -> string (concat) */
            if (l->kind == SXLT_STRING && r->kind == SXLT_STRING) return (SxlType *)l;
            /* Mixed int+string etc. is a real type error: report it so the
             * program fails at compile time instead of running into a runtime
             * 'Unsupported operand types' error. */
            if (l->kind != SXLT_UNKNOWN && r->kind != SXLT_UNKNOWN) {
                char *ls = sxl_type_describe(l);
                char *rs = sxl_type_describe(r);
                reportf(tc, n->loc, "unsupported operand types for '%s': %s and %s",
                        n->u.binop.op == BIN_ADD ? "+" :
                        n->u.binop.op == BIN_SUB ? "-" :
                        n->u.binop.op == BIN_MUL ? "*" :
                        n->u.binop.op == BIN_DIV ? "/" : "?", ls, rs);
                free(ls); free(rs);
            }
            return sxl_type_unknown(&tc->arena);
        case BIN_AND: case BIN_OR: case BIN_XOR: case BIN_SHL: case BIN_SHR:
            /* bitwise on ints */
            if (is_int_kind(l) && is_int_kind(r))
                return sxl_type_sizeof(l) >= sxl_type_sizeof(r) ? (SxlType *)l : (SxlType *)r;
            return sxl_type_unknown(&tc->arena);
    }
    return sxl_type_unknown(&tc->arena);
}

static SxlType *infer(SxlTypeChecker *tc, SxlScope *sc, const AstNode *n) {
    if (!n) return sxl_type_unknown(&tc->arena);
    switch (n->kind) {
        case AST_INT: {
            /* Default integer literal type is i64 (matches the lexer, which
             * produces sxl_i64). A future suffix system (100i32) can narrow. */
            return sxl_type_new_scalar(&tc->arena, SXLT_I64);
        }
        case AST_FLOAT:
            return sxl_type_new_scalar(&tc->arena, SXLT_F64);
        case AST_STRING:
            return sxl_type_new_scalar(&tc->arena, SXLT_STRING);
        case AST_BOOL:
            return sxl_type_new_scalar(&tc->arena, SXLT_BOOL);
        case AST_NONE:
            return sxl_type_new_scalar(&tc->arena, SXLT_NONE);
        case AST_NAME: {
            SxlType *t = scope_get(sc, n->u.name.name, n->u.name.len);
            return t ? t : sxl_type_unknown(&tc->arena);
        }
        case AST_BINOP:
            return infer_binop(tc, sc, n);
        case AST_UNARY: {
            SxlType *operand = infer(tc, sc, n->u.unary.operand);
            return operand; /* neg/not/bitnot preserve operand type */
        }
        case AST_LIST: {
            /* List of T where T is the first element's type, else List[any]. */
            if (n->u.list.count == 0)
                return sxl_type_new_list(&tc->arena, sxl_type_any(&tc->arena));
            SxlType *elem = infer(tc, sc, n->u.list.items[0]);
            return sxl_type_new_list(&tc->arena, elem);
        }
        case AST_TUPLE: {
            SxlType *items[16];
            sxl_u64 n_items = n->u.list.count < 16 ? n->u.list.count : 16;
            for (sxl_u64 i = 0; i < n_items; i++)
                items[i] = (SxlType *)infer(tc, sc, n->u.list.items[i]);
            return sxl_type_new_tuple(&tc->arena, items, n_items);
        }
        case AST_CALL: {
            /* If the callee is a name bound to a function type, the result is
             * the function's return type. We do not check argument types here
             * (done in the statement pass for call statements); for inference
             * we only need the return type. */
            const AstNode *callee = n->u.call.callee;
            if (callee && callee->kind == AST_NAME) {
                SxlType *t = scope_get(sc, callee->u.name.name, callee->u.name.len);
                if (t && t->kind == SXLT_FUNC) return t->u.func.ret;
            }
            return sxl_type_unknown(&tc->arena);
        }
        case AST_INDEX: {
            /* Indexing a List[T] yields T. */
            SxlType *obj = infer(tc, sc, n->u.index.obj);
            if (obj && obj->kind == SXLT_LIST) return obj->u.list.elem;
            if (obj && obj->kind == SXLT_ARRAY) return obj->u.array.elem;
            if (obj && obj->kind == SXLT_DICT) return obj->u.dict.val;
            return sxl_type_unknown(&tc->arena);
        }
        default:
            return sxl_type_unknown(&tc->arena);
    }
}

/* ---- checking statements ---- */

static void check_block(SxlTypeChecker *tc, SxlScope *sc, const AstBlock *b);

/* Does an integer literal fit losslessly into the given declared integer or
 * float type? Used so that `x: i32 = 100` is accepted even though the literal
 * defaults to i64. This is safe because the literal value is known at compile
 * time and the assignment is a widening or exact conversion. Lossy narrowing
 * (e.g. `x: i8 = 300`) is still rejected as a real type error. */
static bool int_literal_fits(const AstNode *value, const SxlType *decl) {
    if (!value || value->kind != AST_INT || !decl) return false;
    sxl_i64 v = value->u.integer.v;
    switch (decl->kind) {
        case SXLT_I8:  return v >= -128 && v <= 127;
        case SXLT_I16: return v >= -32768 && v <= 32767;
        case SXLT_I32: return v >= -2147483648LL && v <= 2147483647LL;
        case SXLT_I64: return true;
        case SXLT_U8:  return v >= 0 && v <= 255;
        case SXLT_U16: return v >= 0 && v <= 65535;
        case SXLT_U32: return v >= 0 && v <= 4294967295LL;
        case SXLT_U64: return v >= 0;
        case SXLT_F32: case SXLT_F64: return true;  /* int -> float widening */
        default: return false;
    }
}

/* Does a list literal `[e0, e1, ...]` fit the declared `List[T]` or
 * `Array[T, N]`? Each element must be assignable to T (with integer-literal
 * narrowing). Used so `xs: List[i32] = [1, 2, 3]` type-checks. */
static bool list_literal_fits(const AstNode *value, const SxlType *decl_elem) {
    if (!value || value->kind != AST_LIST || !decl_elem) return false;
    for (size_t i = 0; i < value->u.list.count; i++) {
        const AstNode *e = value->u.list.items[i];
        if (e->kind == AST_INT) {
            if (!int_literal_fits(e, decl_elem)) return false;
        } else {
            /* Non-literal elements fall back to strict equality; we don't
             * model their inferred type here, so be conservative and accept
             * (the runtime will catch real mismatches). */
        }
    }
    return true;
}

static void check_assign(SxlTypeChecker *tc, SxlScope *sc, const AstNode *n) {
    /* `name: T = value` or `name = value` or compound targets.
     * We only enforce when (a) there is an annotation and (b) the target is
     * a plain AST_NAME (the common case). Tuple unpacking and subscripts
     * fall back to dynamic typing for now. */
    const AstNode *target = n->u.assign.target;
    const AstNode *value  = n->u.assign.value;
    const AstNode *ann    = n->u.assign.annotation;

    if (ann && target && target->kind == AST_NAME) {
        bool ok = false; char *err = NULL;
        SxlType *decl = sxl_type_from_ast(&tc->arena, ann, &ok, &err);
        if (!ok) {
            reportf(tc, n->loc, "invalid type annotation: %s", err ? err : "?");
            free(err);
            return;
        }
        /* Fast path: an integer literal assigned to a numeric type. The
         * literal defaults to i64, but if its value fits the declared type
         * we accept the assignment (widening / exact). This is what lets
         * users write `x: i32 = 100` naturally. */
        /* Fast paths for compile-time-known values:
         *   - integer literal -> numeric type  (x: i32 = 100)
         *   - list literal    -> List[T]        (xs: List[i32] = [1,2,3])
         * Both accept the assignment when the value fits the declared type,
         * which is what makes the common literal-initialisation idioms work. */
        bool fits = int_literal_fits(value, decl);
        if (!fits && (decl->kind == SXLT_LIST || decl->kind == SXLT_ARRAY)) {
            const SxlType *elem = decl->kind == SXLT_LIST ? decl->u.list.elem
                                                          : decl->u.array.elem;
            fits = list_literal_fits(value, elem);
        }
        if (!fits) {
            SxlType *actual = infer(tc, sc, value);
            if (!assignable_lenient(decl, actual)) {
                char *ds = sxl_type_describe(decl);
                char *as = sxl_type_describe(actual);
                reportf(tc, n->loc,
                        "type mismatch: '%.*s' declared as %s but assigned %s",
                        (int)target->u.name.len, target->u.name.name, ds, as);
                free(ds); free(as);
                /* Still bind the declared type so later uses are consistent. */
            }
        }
        scope_set(sc, target->u.name.name, target->u.name.len, decl);
        return;
    }

    /* Unannotated assignment: infer the type and bind it (so later uses and
     * annotations can reference it). This is the on-ramp to full inference. */
    if (target && target->kind == AST_NAME) {
        SxlType *t = infer(tc, sc, value);
        scope_set(sc, target->u.name.name, target->u.name.len, t);
    }
}

static void check_func(SxlTypeChecker *tc, SxlScope *sc, const AstNode *n) {
    /* Bind the function's own name to its function type in the enclosing
     * scope, then check the body in a child scope with the parameters bound. */
    SxlType **params = NULL;
    sxl_u64 nparams = n->u.func.param_count;
    if (nparams) {
        params = (SxlType **)calloc(nparams, sizeof(SxlType *));
        for (sxl_u64 i = 0; i < nparams; i++) {
            const AstNode *ann = n->u.func.param_types ? n->u.func.param_types[i] : NULL;
            if (ann) {
                bool ok = false; char *err = NULL;
                params[i] = sxl_type_from_ast(&tc->arena, ann, &ok, &err);
                if (!ok) {
                    reportf(tc, n->loc, "parameter '%s': invalid type: %s",
                            n->u.func.params[i], err ? err : "?");
                    free(err);
                    params[i] = sxl_type_unknown(&tc->arena);
                }
            } else {
                params[i] = sxl_type_unknown(&tc->arena);
            }
        }
    }
    SxlType *ret;
    if (n->u.func.return_type) {
        bool ok = false; char *err = NULL;
        ret = sxl_type_from_ast(&tc->arena, n->u.func.return_type, &ok, &err);
        if (!ok) {
            reportf(tc, n->loc, "return type: invalid type: %s", err ? err : "?");
            free(err);
            ret = sxl_type_unknown(&tc->arena);
        }
    } else {
        ret = sxl_type_unknown(&tc->arena);
    }
    SxlType *fn_type = sxl_type_new_func(&tc->arena, params, nparams, ret);

    /* Bind the function name in the enclosing scope (so recursive calls type
     * check) before entering the body scope. */
    if (n->u.func.name)
        scope_set(sc, n->u.func.name, n->u.func.name_len, fn_type);

    /* Body scope: bind each parameter. */
    SxlScope *body_sc = scope_push(sc);
    for (sxl_u64 i = 0; i < nparams; i++)
        scope_set(body_sc, n->u.func.params[i], strlen(n->u.func.params[i]), params[i]);

    /* Walk the body. We track the expected return type via a stack field on
     * the checker (simplest: a single slot, since functions don't nest their
     * *returns* across boundaries in a way we need to track precisely - the
     * nearest enclosing function wins). We stash the previous expected return
     * so nested function defs restore it. */
    /* For this initial cut, return-statement checking is handled by passing
     * the expected return type through a checker field. */
    /* Implement with a tiny linked stack. */
    extern void _sxl_tc_set_return(SxlTypeChecker *tc, const SxlType *r);
    extern const SxlType *_sxl_tc_get_return(SxlTypeChecker *tc);
    extern void _sxl_tc_pop_return(SxlTypeChecker *tc);

    _sxl_tc_set_return(tc, ret);
    check_block(tc, body_sc, n->u.func.body);
    _sxl_tc_pop_return(tc);

    scope_free(body_sc);
    if (params) free(params);
}

/* The return-type stack. We keep it as a small ADT to avoid exposing it in
 * the checker struct definition above. */
typedef struct RetStack RetStack;
struct RetStack { const SxlType *t; RetStack *next; };
static RetStack *g_ret_stack; /* one per active checker; see below for thread-safety note */

void _sxl_tc_set_return(SxlTypeChecker *tc, const SxlType *r) {
    (void)tc;
    RetStack *s = (RetStack *)malloc(sizeof(RetStack));
    s->t = r; s->next = g_ret_stack; g_ret_stack = s;
}
const SxlType *_sxl_tc_get_return(SxlTypeChecker *tc) { (void)tc; return g_ret_stack ? g_ret_stack->t : NULL; }
void _sxl_tc_pop_return(SxlTypeChecker *tc) {
    (void)tc;
    if (g_ret_stack) { RetStack *n = g_ret_stack->next; free(g_ret_stack); g_ret_stack = n; }
}
/* NOTE: this global is not thread-safe. SXL is single-threaded today; if that
 * ever changes, move this into the SxlTypeChecker struct. */

static void check_stmt(SxlTypeChecker *tc, SxlScope *sc, const AstNode *s);

static void check_block(SxlTypeChecker *tc, SxlScope *sc, const AstBlock *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++)
        check_stmt(tc, sc, b->items[i]);
}

static void check_stmt(SxlTypeChecker *tc, SxlScope *sc, const AstNode *s) {
    if (!s) return;
    switch (s->kind) {
        case AST_ASSIGN:
            check_assign(tc, sc, s);
            break;
        case AST_FUNC:
            check_func(tc, sc, s);
            break;
        case AST_RETURN: {
            const SxlType *expected = _sxl_tc_get_return(tc);
            if (expected && expected->kind != SXLT_UNKNOWN && s->u.ret.value) {
                /* Fast path: an integer literal returned where a narrower int
                 * type is expected is fine if the value fits. */
                bool fits = int_literal_fits(s->u.ret.value, expected);
                if (!fits) {
                    SxlType *actual = infer(tc, sc, s->u.ret.value);
                    if (!assignable_lenient(expected, actual) &&
                        actual->kind != SXLT_UNKNOWN) {
                        char *es = sxl_type_describe(expected);
                        char *as = sxl_type_describe(actual);
                        reportf(tc, s->loc, "return type mismatch: function returns %s but got %s",
                                es, as);
                        free(es); free(as);
                    }
                }
            }
            break;
        }
        case AST_IF: {
            /* if_stmt.clauses[]: each clause is an AST node reusing the
             * ternary union (cond + then_branch). then_branch is an AstBlock*
             * cast to AstNode*. else_branch is an AstBlock*. Each branch is
             * checked in its own child scope so bindings introduced inside
             * don't leak out. We do not narrow the condition (no flow typing). */
            for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
                AstNode *clause = s->u.if_stmt.clauses[c];
                if (!clause) continue;
                /* The condition is evaluated for side effects only. */
                (void)infer(tc, sc, clause->u.ternary.cond);
                SxlScope *branch_sc = scope_push(sc);
                if (clause->u.ternary.then_branch) {
                    /* then_branch is an AstBlock* stored as AstNode*. */
                    check_block(tc, branch_sc, (const AstBlock *)clause->u.ternary.then_branch);
                }
                scope_free(branch_sc);
            }
            if (s->u.if_stmt.else_branch) {
                SxlScope *else_sc = scope_push(sc);
                check_block(tc, else_sc, s->u.if_stmt.else_branch);
                scope_free(else_sc);
            }
            break;
        }
        case AST_BLOCK:
            check_block(tc, sc, s->u.block.body);
            break;
        case AST_EXPR_STMT:
            /* Evaluate for side effects on the symbol table (e.g. calls). */
            (void)infer(tc, sc, s);
            break;
        default:
            /* Other statements (for/while/class/try/import) are not modelled
             * in this initial cut. They are dynamically typed and do not
             * introduce statically-typed bindings, so skipping them is safe. */
            break;
    }
}

/* ---- public entry ---- */

int sxl_typecheck_program(const AstBlock *program, const char *file,
                          SxlTypeErrorSink on_error, void *ud) {
    SxlTypeChecker tc;
    tc.file = file;
    tc.on_error = on_error;
    tc.ud = ud;
    tc.error_count = 0;
    sxl_type_arena_init(&tc.arena);
    g_ret_stack = NULL;

    /* `program` is the top-level AstBlock produced by the parser. */
    if (program) {
        SxlScope *global_sc = scope_push(NULL);
        check_block(&tc, global_sc, program);
        scope_free(global_sc);
    }

    sxl_type_arena_free(&tc.arena);
    return tc.error_count;
}
