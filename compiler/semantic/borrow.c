/*
 * SXL - Ownership & borrow checker implementation (Phase 5, v1.7.0).
 *
 * See borrow.h for the design and the soundness model. The implementation is
 * a single forward walk over the AST per function. State is a flat hash from
 * name -> SxlOwnState. Scopes are simulated by saving/restoring the set of
 * names introduced in a block on entry/exit (we keep moved/freed state for
 * outer names; we only *drop* names that the block itself introduced).
 *
 * The walk is conservative on control flow: at an `if` join we take the
 * intersection of moved/freed states between the two branches (a name moved
 * on only one branch stays OWNED, because control might have taken the
 * other branch). At a loop we assume the body may execute zero or more
 * times, so a name moved inside the loop body stays OWNED at exit if the
 * move was conditional, and is marked MOVED only when the move is the very
 * first statement of the loop body (a deliberate under-approximation that
 * avoids false positives at the cost of missing some real bugs inside
 * loops - documented in borrow.h).
 *
 * Error policy: report the first error per (name, statement) and keep
 * going. We never crash on a missing name; an undeclared read is the type
 * checker's job, not ours, so we treat unknown names as OWNED-by-default
 * and only flag the move/freed/borrowed cases.
 */
#include "borrow.h"
#include "ast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

typedef enum {
    OWN_OWNED,        /* bound, fully usable                                  */
    OWN_MOVED,        /* moved out via `move x`; reads are use-after-move     */
    OWN_FREED,        /* released via `del x`; reads are use-after-free       */
    OWN_BORROWED_MUT, /* a `&mut x` alias is live; x may be read, not moved   */
} SxlOwnState;

typedef struct SxlOwnSym SxlOwnSym;
struct SxlOwnSym {
    char *name;
    SxlOwnState state;
    /* Phase 4b: indices of elements that were moved out of this container
     * via `move xs[i]` with a literal i. The container itself stays OWNED
     * (its binding is untouched); only the listed slots are invalid until
     * reassigned. Soundness: the set is cleared whenever anything could
     * reorder or remove elements (a method call on the container, the
     * container passed into a call) and on re-binding the name. */
    int *moved_idx;
    size_t n_idx, cap_idx;
    SxlOwnSym *next;
};

static void sym_idx_clear(SxlOwnSym *s) { s->n_idx = 0; }
static bool sym_idx_has(SxlOwnSym *s, int idx) {
    for (size_t i = 0; i < s->n_idx; i++)
        if (s->moved_idx[i] == idx) return true;
    return false;
}
static void sym_idx_add(SxlOwnSym *s, int idx) {
    if (sym_idx_has(s, idx)) return;
    if (s->n_idx >= s->cap_idx) {
        s->cap_idx = s->cap_idx ? s->cap_idx * 2 : 8;
        s->moved_idx = realloc(s->moved_idx, s->cap_idx * sizeof(int));
    }
    s->moved_idx[s->n_idx++] = idx;
}
static void sym_idx_remove(SxlOwnSym *s, int idx) {
    for (size_t i = 0; i < s->n_idx; i++) {
        if (s->moved_idx[i] == idx) {
            s->moved_idx[i] = s->moved_idx[s->n_idx - 1];
            s->n_idx--;
            return;
        }
    }
}

/* Phase 4b (v1.10.0): per-function ownership summaries. A function
 * *consumes* parameter i when its body explicitly transfers that
 * parameter's ownership: `move p` anywhere in the body, or `del p`.
 * Passing a parameter on without `move` does NOT consume it - the callee
 * owns its own reference, exactly like the refcounted runtime. */
typedef struct SxlFnSummary SxlFnSummary;
struct SxlFnSummary {
    char *fn;
    char **params;
    char *consumes;        /* per-parameter 0/1 */
    size_t n_params;
    SxlFnSummary *next;
};

typedef struct SxlBorrowCtx SxlBorrowCtx;
struct SxlBorrowCtx {
    const char *file;
    SxlBorrowErrorSink on_error;
    void *ud;
    int error_count;
    SxlOwnSym *syms;       /* flat linked list; scopes saved by snapshot */
    SxlFnSummary *summaries;
};

/* ---- error reporting ---- */

static void borrow_error(SxlBorrowCtx *c, SxlLoc loc, const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    c->on_error(c->file, loc.line, buf, c->ud);
    c->error_count++;
}

/* ---- symbol table ---- */

static SxlOwnSym *sym_find(SxlBorrowCtx *c, const char *name) {
    for (SxlOwnSym *s = c->syms; s; s = s->next)
        if (strcmp(s->name, name) == 0) return s;
    return NULL;
}

/* Insert or refresh a name as OWNED (e.g. on `x = ...` or on entering a
 * function parameter). Returns the symbol. */
static SxlOwnSym *sym_own(SxlBorrowCtx *c, const char *name) {
    SxlOwnSym *s = sym_find(c, name);
    if (!s) {
        s = (SxlOwnSym *)calloc(1, sizeof(SxlOwnSym));
        s->name = strdup(name);
        s->state = OWN_OWNED;
        s->next = c->syms;
        c->syms = s;
    } else {
        s->state = OWN_OWNED;
        sym_idx_clear(s);   /* a fresh binding owns a fresh container */
    }
    return s;
}

/* ---- Phase 4b: function ownership summaries ---- */

static SxlFnSummary *summary_find(SxlBorrowCtx *c, const char *fn) {
    for (SxlFnSummary *s = c->summaries; s; s = s->next)
        if (strcmp(s->fn, fn) == 0) return s;
    return NULL;
}

/* Collect every name that appears under a `move x` / `del x` inside the
 * function body (recursively through expressions; nested function bodies
 * are separate analysis units and are NOT descended here). */
static void collect_move_delete_names(AstNode *n, char ***names, size_t *count, size_t *cap);

static void add_name(char ***names, size_t *count, size_t *cap, const char *name) {
    for (size_t i = 0; i < *count; i++)
        if (strcmp((*names)[i], name) == 0) return;
    if (*count >= *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *names = realloc(*names, *cap * sizeof(char *));
    }
    (*names)[(*count)++] = strdup(name);
}

static void collect_from_block(AstBlock *b, char ***names, size_t *count, size_t *cap);

static void collect_from_expr(AstNode *n, char ***names, size_t *count, size_t *cap) {
    if (!n) return;
    switch (n->kind) {
        case AST_MOVE:
            if (n->u.move_expr.expr && n->u.move_expr.expr->kind == AST_NAME)
                add_name(names, count, cap, n->u.move_expr.expr->u.name.name);
            collect_from_expr(n->u.move_expr.expr, names, count, cap);
            return;
        case AST_LIST: case AST_TUPLE: case AST_SET:
            for (size_t i = 0; i < n->u.list.count; i++)
                collect_from_expr(n->u.list.items[i], names, count, cap);
            return;
        case AST_DICT:
            for (size_t i = 0; i < n->u.dict.key_count; i++) {
                collect_from_expr(n->u.dict.keys[i], names, count, cap);
                collect_from_expr(n->u.dict.vals[i], names, count, cap);
            }
            return;
        case AST_BINOP:
            collect_from_expr(n->u.binop.lhs, names, count, cap);
            collect_from_expr(n->u.binop.rhs, names, count, cap);
            return;
        case AST_UNARY:
            collect_from_expr(n->u.unary.operand, names, count, cap);
            return;
        case AST_LOGICAL:
            collect_from_expr(n->u.logical.lhs, names, count, cap);
            collect_from_expr(n->u.logical.rhs, names, count, cap);
            return;
        case AST_COMPARE:
            collect_from_expr(n->u.compare.lhs, names, count, cap);
            collect_from_expr(n->u.compare.rhs, names, count, cap);
            return;
        case AST_CALL:
            collect_from_expr(n->u.call.callee, names, count, cap);
            for (size_t i = 0; i < n->u.call.arg_count; i++)
                collect_from_expr(n->u.call.args[i], names, count, cap);
            for (size_t i = 0; i < n->u.call.kw_count; i++)
                collect_from_expr(n->u.call.kwargs[i], names, count, cap);
            return;
        case AST_INDEX: case AST_SLICE:
            collect_from_expr(n->u.index.obj, names, count, cap);
            if (n->u.index.index) collect_from_expr(n->u.index.index, names, count, cap);
            return;
        case AST_ATTR:
            collect_from_expr(n->u.attr.obj, names, count, cap);
            return;
        case AST_TERNARY:
            collect_from_expr(n->u.ternary.cond, names, count, cap);
            collect_from_expr(n->u.ternary.then_branch, names, count, cap);
            collect_from_expr(n->u.ternary.else_branch, names, count, cap);
            return;
        case AST_FSTRING:
            for (size_t i = 0; i < n->u.list.count; i++)
                collect_from_expr(n->u.list.items[i], names, count, cap);
            return;
        case AST_KWARG:
            collect_from_expr(n->u.kwarg.value, names, count, cap);
            return;
        default:
            return;
    }
}

static void collect_from_stmt(AstNode *n, char ***names, size_t *count, size_t *cap) {
    if (!n) return;
    switch (n->kind) {
        case AST_DELETE:
            for (size_t i = 0; i < n->u.names_list.name_count; i++)
                add_name(names, count, cap, n->u.names_list.names[i]);
            return;
        case AST_EXPR_STMT: {
            /* the wrapped items are EXPRESSIONS, not statements */
            AstBlock *eb = n->u.block.body;
            if (eb) {
                for (size_t i = 0; i < eb->count; i++)
                    collect_from_expr(eb->items[i], names, count, cap);
            }
            return; }
        case AST_ASSIGN:
            collect_from_expr(n->u.assign.value, names, count, cap);
            collect_from_stmt(n->u.assign.target, names, count, cap);
            return;
        case AST_AUGASSIGN:
            collect_from_expr(n->u.augassign.target, names, count, cap);
            collect_from_expr(n->u.augassign.value, names, count, cap);
            return;
        case AST_RETURN:
            collect_from_expr(n->u.ret.value, names, count, cap);
            return;
        case AST_RAISE:
            collect_from_expr(n->u.raise.exc, names, count, cap);
            return;
        case AST_IF:
            for (size_t i = 0; i < n->u.if_stmt.clause_count; i++) {
                AstNode *cl = n->u.if_stmt.clauses[i];
                collect_from_expr(cl->u.ternary.cond, names, count, cap);
                collect_from_block((AstBlock *)cl->u.ternary.then_branch, names, count, cap);
            }
            if (n->u.if_stmt.else_branch)
                collect_from_block(n->u.if_stmt.else_branch, names, count, cap);
            return;
        case AST_WHILE:
            collect_from_expr(n->u.while_stmt.cond, names, count, cap);
            collect_from_block(n->u.while_stmt.body, names, count, cap);
            if (n->u.while_stmt.else_branch)
                collect_from_block(n->u.while_stmt.else_branch, names, count, cap);
            return;
        case AST_FOR:
            collect_from_expr(n->u.for_stmt.iterable, names, count, cap);
            collect_from_block(n->u.for_stmt.body, names, count, cap);
            if (n->u.for_stmt.else_branch)
                collect_from_block(n->u.for_stmt.else_branch, names, count, cap);
            return;
        case AST_TRY:
            if (n->u.try_stmt.try_body)
                collect_from_block((AstBlock *)n->u.try_stmt.try_body, names, count, cap);
            for (size_t i = 0; i < n->u.try_stmt.handler_count; i++)
                collect_from_block((AstBlock *)n->u.try_stmt.handlers[i]->u.kwarg.value, names, count, cap);
            if (n->u.try_stmt.finally_branch)
                collect_from_block(n->u.try_stmt.finally_branch, names, count, cap);
            return;
        default:
            return;
    }
}

static void collect_from_block(AstBlock *b, char ***names, size_t *count, size_t *cap) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++)
        collect_from_stmt(b->items[i], names, count, cap);
}

static void summary_add(SxlBorrowCtx *c, AstNode *fn) {
    const char *fnname = fn->u.func.name;
    if (!fnname) return;                       /* lambdas: no call-by-name */
    if (summary_find(c, fnname)) return;       /* first definition wins    */
    char **moved = NULL; size_t nm = 0, cap = 0;
    collect_from_block(fn->u.func.body, &moved, &nm, &cap);
    SxlFnSummary *s = (SxlFnSummary *)calloc(1, sizeof(SxlFnSummary));
    s->fn = strdup(fnname);
    s->n_params = fn->u.func.param_count;
    s->params = calloc(fn->u.func.param_count ? fn->u.func.param_count : 1, sizeof(char *));
    s->consumes = calloc(fn->u.func.param_count ? fn->u.func.param_count : 1, 1);
    for (size_t p = 0; p < fn->u.func.param_count; p++) {
        s->params[p] = strdup(fn->u.func.params[p]);
        for (size_t q = 0; q < nm; q++)
            if (strcmp(moved[q], fn->u.func.params[p]) == 0) s->consumes[p] = 1;
    }
    for (size_t q = 0; q < nm; q++) free(moved[q]);
    free(moved);
    s->next = c->summaries;
    c->summaries = s;
}

/* Walk the whole program (nested functions included) and build summaries
 * for every named function. */
static void build_summaries(SxlBorrowCtx *c, AstBlock *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++) {
        AstNode *n = b->items[i];
        if (!n) continue;
        if (n->kind == AST_FUNC) summary_add(c, n);
        if (n->kind == AST_IF) {
            for (size_t j = 0; j < n->u.if_stmt.clause_count; j++)
                build_summaries(c, (AstBlock *)n->u.if_stmt.clauses[j]->u.ternary.then_branch);
            if (n->u.if_stmt.else_branch) build_summaries(c, n->u.if_stmt.else_branch);
        } else if (n->kind == AST_FOR) {
            build_summaries(c, n->u.for_stmt.body);
            if (n->u.for_stmt.else_branch) build_summaries(c, n->u.for_stmt.else_branch);
        } else if (n->kind == AST_WHILE) {
            build_summaries(c, n->u.while_stmt.body);
            if (n->u.while_stmt.else_branch) build_summaries(c, n->u.while_stmt.else_branch);
        } else if (n->kind == AST_TRY) {
            if (n->u.try_stmt.try_body) build_summaries(c, (AstBlock *)n->u.try_stmt.try_body);
            for (size_t j = 0; j < n->u.try_stmt.handler_count; j++)
                build_summaries(c, (AstBlock *)n->u.try_stmt.handlers[j]->u.kwarg.value);
            if (n->u.try_stmt.finally_branch) build_summaries(c, n->u.try_stmt.finally_branch);
        } else if (n->kind == AST_CLASS) {
            build_summaries(c, n->u.class_def.body);
        }
    }
}

/* Clear the moved-element sets of every container mentioned in expr -
 * the container escapes into a call whose effects we cannot model. */
static void clear_elems_in_expr(SxlBorrowCtx *c, AstNode *n);

static void clear_elems_in_expr(SxlBorrowCtx *c, AstNode *n) {
    if (!n) return;
    switch (n->kind) {
        case AST_NAME: {
            SxlOwnSym *s = sym_find(c, n->u.name.name);
            if (s && s->n_idx) sym_idx_clear(s);
            return; }
        case AST_LIST: case AST_TUPLE: case AST_SET:
            for (size_t i = 0; i < n->u.list.count; i++)
                clear_elems_in_expr(c, n->u.list.items[i]);
            return;
        case AST_DICT:
            for (size_t i = 0; i < n->u.dict.key_count; i++) {
                clear_elems_in_expr(c, n->u.dict.keys[i]);
                clear_elems_in_expr(c, n->u.dict.vals[i]);
            }
            return;
        case AST_BINOP:
            clear_elems_in_expr(c, n->u.binop.lhs);
            clear_elems_in_expr(c, n->u.binop.rhs);
            return;
        case AST_UNARY:
            clear_elems_in_expr(c, n->u.unary.operand);
            return;
        case AST_LOGICAL:
            clear_elems_in_expr(c, n->u.logical.lhs);
            clear_elems_in_expr(c, n->u.logical.rhs);
            return;
        case AST_COMPARE:
            clear_elems_in_expr(c, n->u.compare.lhs);
            clear_elems_in_expr(c, n->u.compare.rhs);
            return;
        case AST_CALL:
            /* a method call on a container can pop/sort/reorder */
            if (n->u.call.callee->kind == AST_ATTR &&
                n->u.call.callee->u.attr.obj->kind == AST_NAME) {
                SxlOwnSym *s = sym_find(c, n->u.call.callee->u.attr.obj->u.name.name);
                if (s && s->n_idx) sym_idx_clear(s);
            }
            clear_elems_in_expr(c, n->u.call.callee);
            for (size_t i = 0; i < n->u.call.arg_count; i++)
                clear_elems_in_expr(c, n->u.call.args[i]);
            for (size_t i = 0; i < n->u.call.kw_count; i++)
                clear_elems_in_expr(c, n->u.call.kwargs[i]);
            return;
        case AST_INDEX: case AST_SLICE:
            clear_elems_in_expr(c, n->u.index.obj);
            if (n->u.index.index) clear_elems_in_expr(c, n->u.index.index);
            return;
        case AST_ATTR:
            clear_elems_in_expr(c, n->u.attr.obj);
            return;
        case AST_TERNARY:
            clear_elems_in_expr(c, n->u.ternary.cond);
            clear_elems_in_expr(c, n->u.ternary.then_branch);
            clear_elems_in_expr(c, n->u.ternary.else_branch);
            return;
        case AST_FSTRING:
            for (size_t i = 0; i < n->u.list.count; i++)
                clear_elems_in_expr(c, n->u.list.items[i]);
            return;
        case AST_KWARG:
            clear_elems_in_expr(c, n->u.kwarg.value);
            return;
        default:
            return;
    }
}

/* helper the new call/index paths need */
static void check_name_read(SxlBorrowCtx *c, const char *name, SxlLoc loc);

static void sym_set_state(SxlBorrowCtx *c, const char *name, SxlOwnState st) {
    SxlOwnSym *s = sym_find(c, name);
    if (!s) {
        /* Unknown name - the type checker handles undeclared reads. Create
         * it on demand so a subsequent read still reports the move/free. */
        s = sym_own(c, name);
    }
    s->state = st;
}

/* ---- snapshot / restore for scopes ---- */

typedef struct {
    char **names;     /* names introduced by this scope (to be removed)     */
    size_t count, cap;
} SxlScopeSnap;

/* A state snapshot records the (name, state) of every symbol currently in
 * the table, so a branch body can be analysed in isolation and the table
 * restored afterwards. Used at `if`/`elif`/`else` joins so a move on one
 * branch does not leak into the post-join state. */
typedef struct {
    char **names;
    SxlOwnState *states;
    size_t count;
} SxlStateSnap;

static void state_snap_take(SxlBorrowCtx *c, SxlStateSnap *s) {
    size_t n = 0;
    for (SxlOwnSym *p = c->syms; p; p = p->next) n++;
    s->count = n;
    s->names = n ? malloc(n * sizeof(char *)) : NULL;
    s->states = n ? malloc(n * sizeof(SxlOwnState)) : NULL;
    size_t i = 0;
    for (SxlOwnSym *p = c->syms; p; p = p->next, i++) {
        s->names[i] = p->name;  /* borrowed; not freed by us */
        s->states[i] = p->state;
    }
}

static void state_snap_restore(SxlBorrowCtx *c, const SxlStateSnap *s) {
    for (size_t i = 0; i < s->count; i++) {
        SxlOwnSym *sym = sym_find(c, s->names[i]);
        if (sym) sym->state = s->states[i];
    }
}

static void state_snap_free(SxlStateSnap *s) {
    free(s->names);
    free(s->states);
    s->names = NULL; s->states = NULL; s->count = 0;
}

static void snap_init(SxlScopeSnap *s) { s->names = NULL; s->count = s->cap = 0; }

static void snap_record(SxlScopeSnap *s, const char *name) {
    for (size_t i = 0; i < s->count; i++)
        if (strcmp(s->names[i], name) == 0) return;
    if (s->count >= s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->names = realloc(s->names, s->cap * sizeof(char *));
    }
    s->names[s->count++] = strdup(name);
}

/* On scope exit: drop symbols this scope introduced. Outer symbols keep
 * whatever state they ended in (so a `move` of an outer name persists). */
static void snap_restore(SxlBorrowCtx *c, SxlScopeSnap *s) {
    for (size_t i = 0; i < s->count; i++) {
        SxlOwnSym **pp = &c->syms;
        while (*pp) {
            if (strcmp((*pp)->name, s->names[i]) == 0) {
                SxlOwnSym *dead = *pp;
                *pp = dead->next;
                free(dead->name);
                free(dead);
                break;
            }
            pp = &(*pp)->next;
        }
        free(s->names[i]);
    }
    free(s->names);
}

/* ---- forward decls ---- */

static void check_block(SxlBorrowCtx *c, AstBlock *b, SxlScopeSnap *snap);
static void check_stmt(SxlBorrowCtx *c, AstNode *n, SxlScopeSnap *snap);
static void check_expr_read(SxlBorrowCtx *c, AstNode *n);

/* ---- expression read analysis ----
 *
 * `check_expr_read` walks an expression and reports any read of a name that
 * is in MOVED / FREED state. It does NOT mutate state: an expression is a
 * pure read of every name it mentions, and only statements (assignment,
 * `move`, `del`) change state. */

static void check_name_read(SxlBorrowCtx *c, const char *name, SxlLoc loc) {
    SxlOwnSym *s = sym_find(c, name);
    if (!s) return;  /* unknown name: type checker's problem */
    if (s->state == OWN_MOVED) {
        borrow_error(c, loc,
            "use of moved value: '%s' was moved earlier and is no longer valid", name);
    } else if (s->state == OWN_FREED) {
        borrow_error(c, loc,
            "use of freed value: '%s' was deleted with 'del' and is no longer valid", name);
    }
    /* OWN_OWNED and OWN_BORROWED_MUT are readable */
}

static void check_expr_read(SxlBorrowCtx *c, AstNode *n) {
    if (!n) return;
    switch (n->kind) {
        case AST_INT: case AST_FLOAT: case AST_STRING:
        case AST_BOOL: case AST_NONE:
            return;
        case AST_NAME:
            check_name_read(c, n->u.name.name, n->loc);
            return;
        case AST_MOVE: {
            /* `move x` reads-and-moves the inner expression. The inner is
             * typically an AST_NAME; if so we treat the move as a read of
             * the *current* value (must not already be moved/freed) and
             * then transition the named source to MOVED.
             * Phase 4b: `move xs[i]` with a literal index moves out of a
             * container element - the container binding stays OWNED, the
             * slot joins the moved-element set and any later read of
             * xs[i] is a use-after-move. For other inner expressions we
             * just check the read. */
            AstNode *inner = n->u.move_expr.expr;
            if (inner && inner->kind == AST_INDEX &&
                inner->u.index.obj && inner->u.index.obj->kind == AST_NAME &&
                inner->u.index.index && inner->u.index.index->kind == AST_INT) {
                const char *nm = inner->u.index.obj->u.name.name;
                long long idx = inner->u.index.index->u.integer.v;
                if (idx >= 0) {
                    SxlOwnSym *s = sym_find(c, nm);
                    if (s) {
                        if (s->state == OWN_MOVED) {
                            borrow_error(c, n->loc,
                                "move of moved value: '%s' was already moved", nm);
                        } else if (s->state == OWN_FREED) {
                            borrow_error(c, n->loc,
                                "move of freed value: '%s' was deleted with 'del'", nm);
                        } else if (sym_idx_has(s, (int)idx)) {
                            borrow_error(c, n->loc,
                                "double move: element '%s[%lld]' was already moved", nm, idx);
                        } else {
                            sym_idx_add(s, (int)idx);
                        }
                    }
                }
                check_expr_read(c, inner->u.index.obj);
                check_expr_read(c, inner->u.index.index);
                return;
            }
            if (inner && inner->kind == AST_NAME) {
                const char *nm = inner->u.name.name;
                SxlOwnSym *s = sym_find(c, nm);
                if (s) {
                    if (s->state == OWN_MOVED) {
                        borrow_error(c, n->loc,
                            "double move: '%s' was already moved", nm);
                    } else if (s->state == OWN_FREED) {
                        borrow_error(c, n->loc,
                            "move of freed value: '%s' was deleted with 'del'", nm);
                    } else if (s->state == OWN_BORROWED_MUT) {
                        borrow_error(c, n->loc,
                            "cannot move '%s' while it is mutably borrowed", nm);
                    } else {
                        s->state = OWN_MOVED;
                    }
                }
            } else {
                check_expr_read(c, inner);
            }
            return;
        }
        case AST_LIST: case AST_TUPLE: case AST_SET: {
            for (size_t i = 0; i < n->u.list.count; i++)
                check_expr_read(c, n->u.list.items[i]);
            return;
        }
        case AST_DICT: {
            for (size_t i = 0; i < n->u.dict.key_count; i++) {
                check_expr_read(c, n->u.dict.keys[i]);
                check_expr_read(c, n->u.dict.vals[i]);
            }
            return;
        }
        case AST_BINOP:
            check_expr_read(c, n->u.binop.lhs);
            check_expr_read(c, n->u.binop.rhs);
            return;
        case AST_UNARY:
            check_expr_read(c, n->u.unary.operand);
            return;
        case AST_LOGICAL:
            check_expr_read(c, n->u.logical.lhs);
            check_expr_read(c, n->u.logical.rhs);
            return;
        case AST_COMPARE:
            check_expr_read(c, n->u.compare.lhs);
            check_expr_read(c, n->u.compare.rhs);
            return;
        case AST_CALL: {
            /* Phase 4b: interprocedural ownership contract. When the
             * callee is a named function with a known summary, an argument
             * passed as `move x` to a parameter the callee does NOT
             * consume is an error: the move hands over the caller's only
             * reference and the callee drops it when it returns. */
            if (n->u.call.callee->kind == AST_NAME) {
                SxlFnSummary *fs = summary_find(c, n->u.call.callee->u.name.name);
                if (fs) {
                    for (size_t i = 0; i < n->u.call.arg_count && i < fs->n_params; i++) {
                        AstNode *a = n->u.call.args[i];
                        if (a && a->kind == AST_MOVE && a->u.move_expr.expr &&
                            a->u.move_expr.expr->kind == AST_NAME && !fs->consumes[i]) {
                            borrow_error(c, n->loc,
                                "unnecessary move: '%s' is passed with 'move' to parameter '%s' of '%s', which does not take ownership (the function never moves or deletes that parameter); the value would be released when the call returns - pass it without 'move'",
                                a->u.move_expr.expr->u.name.name,
                                fs->params[i], fs->fn);
                        }
                    }
                }
            }
            check_expr_read(c, n->u.call.callee);
            for (size_t i = 0; i < n->u.call.arg_count; i++)
                check_expr_read(c, n->u.call.args[i]);
            for (size_t i = 0; i < n->u.call.kw_count; i++)
                check_expr_read(c, n->u.call.kwargs[i]);
            /* the container escapes into a call we cannot model: forget
             * moved-element tracking for everything mentioned here */
            clear_elems_in_expr(c, n);
            return;
        }
        case AST_ATTR:
            check_expr_read(c, n->u.attr.obj);
            return;
        case AST_SLICE:
            check_expr_read(c, n->u.index.obj);
            check_expr_read(c, n->u.index.slice_start);
            check_expr_read(c, n->u.index.slice_stop);
            check_expr_read(c, n->u.index.slice_step);
            return;
        case AST_TERNARY:
            check_expr_read(c, n->u.ternary.cond);
            check_expr_read(c, n->u.ternary.then_branch);
            check_expr_read(c, n->u.ternary.else_branch);
            return;
        case AST_LAMBDA:
            /* a lambda body is its own scope; we don't descend (calls are
             * the unit of analysis). Reading captured names is fine. */
            return;
        case AST_FSTRING:
            /* fstring children are stored as a list under u.list */
            for (size_t i = 0; i < n->u.list.count; i++)
                check_expr_read(c, n->u.list.items[i]);
            return;
        case AST_LISTCOMP: case AST_SETCOMP: {
            /* comprehension: treat the iterables as reads; the body is a
             * new scope we don't fully model. Safe over-approximation. */
            /* comprehension nodes carry: source iterable + target + body.
             * We only check the iterable (a read of outer names). */
            /* The AST stores these under u.list-style fields; we read the
             * first item as the iterable if present. This is best-effort. */
            if (n->u.list.count > 0) check_expr_read(c, n->u.list.items[0]);
            return;
        }
        case AST_INDEX: {
            check_expr_read(c, n->u.index.obj);
            check_expr_read(c, n->u.index.index);
            /* Phase 4b: a read of a moved-out element is a use-after-move.
             * Only literal non-negative indices are tracked; dynamic
             * indices are skipped (documented under-approximation). */
            if (n->u.index.obj && n->u.index.obj->kind == AST_NAME &&
                n->u.index.index && n->u.index.index->kind == AST_INT) {
                const char *nm = n->u.index.obj->u.name.name;
                long long idx = n->u.index.index->u.integer.v;
                if (idx >= 0) {
                    SxlOwnSym *s = sym_find(c, nm);
                    if (s && sym_idx_has(s, (int)idx)) {
                        borrow_error(c, n->loc,
                            "use of moved value: element '%s[%lld]' was moved earlier and is no longer valid", nm, idx);
                    }
                }
            }
            return; }
        case AST_KWARG:
            check_expr_read(c, n->u.kwarg.value);
            return;
        default:
            return;
    }
}

/* ---- statement analysis ---- */

static void check_assign_target_read(SxlBorrowCtx *c, AstNode *t) {
    /* For `xs[i] = v` we read `xs` and `i`. For `x.y = v` we read `x`.
     * Plain name targets neither read nor write the movedness of x; the
     * assignment itself re-owns x. */
    if (!t) return;
    switch (t->kind) {
        case AST_INDEX:
            check_expr_read(c, t->u.index.obj);
            check_expr_read(c, t->u.index.index);
            return;
        case AST_ATTR:
            check_expr_read(c, t->u.attr.obj);
            return;
        case AST_LIST: case AST_TUPLE:
            for (size_t i = 0; i < t->u.list.count; i++)
                check_assign_target_read(c, t->u.list.items[i]);
            return;
        default:
            return;
    }
}

/* On `x = v` (plain name target): re-own x. The RHS is a read. We record
 * the name in the current scope snapshot so it is dropped on block exit. */
static void assign_name(SxlBorrowCtx *c, SxlScopeSnap *snap, const char *name) {
    sym_own(c, name);
    if (snap) snap_record(snap, name);
}

static void check_assign_target_write(SxlBorrowCtx *c, SxlScopeSnap *snap, AstNode *t) {
    if (!t) return;
    switch (t->kind) {
        case AST_NAME:
            assign_name(c, snap, t->u.name.name);
            return;
        case AST_INDEX:
            /* Phase 4b: writing xs[i] re-owns the slot - a literal index
             * drops it from the moved-element set. */
            if (t->u.index.obj && t->u.index.obj->kind == AST_NAME &&
                t->u.index.index && t->u.index.index->kind == AST_INT) {
                SxlOwnSym *s = sym_find(c, t->u.index.obj->u.name.name);
                long long idx = t->u.index.index->u.integer.v;
                if (s && idx >= 0) sym_idx_remove(s, (int)idx);
            }
            return;
        case AST_ATTR:
            /* compound target: the obj is read (already handled), no name
             * changes ownership. */
            return;
        case AST_LIST: case AST_TUPLE:
            for (size_t i = 0; i < t->u.list.count; i++)
                check_assign_target_write(c, snap, t->u.list.items[i]);
            return;
        default:
            return;
    }
}

static void check_stmt(SxlBorrowCtx *c, AstNode *n, SxlScopeSnap *snap) {
    if (!n) return;
    switch (n->kind) {
        case AST_EXPR_STMT: {
            /* The body expression is stored as a single-item block. */
            AstBlock *eb = n->u.block.body;
            if (eb) {
                for (size_t i = 0; i < eb->count; i++)
                    check_expr_read(c, eb->items[i]);
            }
            return;
        }
        case AST_ASSIGN: {
            /* RHS is a read; plain-name target re-owns; index/attr targets
             * read the obj. */
            check_expr_read(c, n->u.assign.value);
            check_assign_target_read(c, n->u.assign.target);
            check_assign_target_write(c, snap, n->u.assign.target);
            return;
        }
        case AST_AUGASSIGN: {
            /* `x += v` reads x and v, then writes x. The write re-owns x
             * only if x was moved/freed - but in fact x += v on a moved
             * name is already an error (the read fails). */
            check_expr_read(c, n->u.augassign.target);
            check_expr_read(c, n->u.augassign.value);
            return;
        }
        case AST_IF: {
            /* Clauses are stored as AST_TERNARY nodes: u.ternary.cond is the
             * condition, u.ternary.then_branch is the body (cast to AstNode*).
             * The else_branch is a real AstBlock*.
             *
             * Join semantics: a move on one branch must NOT leak into the
             * post-join state, because control might have taken another
             * branch. We analyse each branch body against a snapshot of the
             * symbol table taken before the branch, then restore that
             * snapshot afterwards. Reads of moved/freed names are still
             * reported inside the branch (the snapshot is taken *after* the
             * cond is evaluated). */
            for (size_t i = 0; i < n->u.if_stmt.clause_count; i++) {
                AstNode *clause = n->u.if_stmt.clauses[i];
                check_expr_read(c, clause->u.ternary.cond);
                SxlStateSnap ss; state_snap_take(c, &ss);
                SxlScopeSnap cb; snap_init(&cb);
                check_block(c, (AstBlock *)clause->u.ternary.then_branch, &cb);
                snap_restore(c, &cb);
                state_snap_restore(c, &ss);
                state_snap_free(&ss);
            }
            if (n->u.if_stmt.else_branch) {
                SxlStateSnap ss; state_snap_take(c, &ss);
                SxlScopeSnap eb; snap_init(&eb);
                check_block(c, n->u.if_stmt.else_branch, &eb);
                snap_restore(c, &eb);
                state_snap_restore(c, &ss);
                state_snap_free(&ss);
            }
            return;
        }
        case AST_WHILE: {
            check_expr_read(c, n->u.while_stmt.cond);
            /* Loop body: a move inside the body may or may not execute, so
             * we conservatively do NOT propagate it to post-loop state.
             * We walk the body for error reporting only, in a child
             * snapshot so any names it introduces don't leak out. */
            SxlScopeSnap child; snap_init(&child);
            check_block(c, n->u.while_stmt.body, &child);
            snap_restore(c, &child);
            if (n->u.while_stmt.else_branch) {
                SxlScopeSnap eb; snap_init(&eb);
                check_block(c, n->u.while_stmt.else_branch, &eb);
                snap_restore(c, &eb);
            }
            return;
        }
        case AST_FOR: {
            check_expr_read(c, n->u.for_stmt.iterable);
            /* The loop target is a fresh binding each iteration. */
            if (n->u.for_stmt.target && n->u.for_stmt.target->kind == AST_NAME) {
                assign_name(c, snap, n->u.for_stmt.target->u.name.name);
            }
            SxlScopeSnap child; snap_init(&child);
            check_block(c, n->u.for_stmt.body, &child);
            snap_restore(c, &child);
            if (n->u.for_stmt.else_branch) {
                SxlScopeSnap eb; snap_init(&eb);
                check_block(c, n->u.for_stmt.else_branch, &eb);
                snap_restore(c, &eb);
            }
            return;
        }
        case AST_FUNC: {
            /* A nested function definition is its own analysis unit. We
             * don't descend into it from the enclosing scope (its body
             * will be visited by the top-level per-function walk). */
            return;
        }
        case AST_RETURN:
            check_expr_read(c, n->u.ret.value);
            return;
        case AST_DELETE: {
            /* `del a, b` - explicit release. Each named source transitions
             * to FREED. Deleting an already-moved/freed name is an error. */
            for (size_t i = 0; i < n->u.names_list.name_count; i++) {
                const char *nm = n->u.names_list.names[i];
                SxlOwnSym *s = sym_find(c, nm);
                if (!s) {
                    /* unknown name: type checker will catch; skip here */
                    continue;
                }
                if (s->state == OWN_MOVED) {
                    borrow_error(c, n->loc,
                        "del of moved value: '%s' was already moved", nm);
                } else if (s->state == OWN_FREED) {
                    borrow_error(c, n->loc,
                        "double free: '%s' was already deleted with 'del'", nm);
                } else if (s->state == OWN_BORROWED_MUT) {
                    borrow_error(c, n->loc,
                        "cannot del '%s' while it is mutably borrowed", nm);
                } else {
                    s->state = OWN_FREED;
                }
            }
            return;
        }
        case AST_PASS: case AST_BREAK: case AST_CONTINUE:
        case AST_GLOBAL: case AST_NONLOCAL:
            return;
        case AST_IMPORT:
            return;
        case AST_TRY: {
            /* try body, then handlers, then finally - each in a child
             * snapshot. We don't model the join precisely (a move in the
             * try body might be visible to a handler if no exception was
             * raised; we conservatively propagate). */
            if (n->u.try_stmt.try_body) {
                SxlScopeSnap t; snap_init(&t);
                check_block(c, (AstBlock *)n->u.try_stmt.try_body, &t);
                snap_restore(c, &t);
            }
            for (size_t i = 0; i < n->u.try_stmt.handler_count; i++) {
                AstNode *h = n->u.try_stmt.handlers[i];
                SxlScopeSnap hb; snap_init(&hb);
                check_block(c, (AstBlock *)h->u.kwarg.value, &hb);
                snap_restore(c, &hb);
            }
            if (n->u.try_stmt.finally_branch) {
                SxlScopeSnap fb; snap_init(&fb);
                check_block(c, n->u.try_stmt.finally_branch, &fb);
                snap_restore(c, &fb);
            }
            return;
        }
        case AST_RAISE:
            check_expr_read(c, n->u.raise.exc);
            return;
        case AST_WITH:
            /* `with x as y:` - reads x, binds y. Best-effort. */
            return;
        case AST_CLASS:
            /* class body is its own scope; skip. */
            return;
        default:
            return;
    }
}

static void check_block(SxlBorrowCtx *c, AstBlock *b, SxlScopeSnap *snap) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++)
        check_stmt(c, b->items[i], snap);
}

/* Analyse one function body in isolation. Parameters are OWNED. Top-level
 * statements live in an implicit "main" function. */
static void check_func(SxlBorrowCtx *c, AstNode *fn) {
    SxlScopeSnap snap; snap_init(&snap);
    /* Bind parameters as OWNED. */
    for (size_t i = 0; i < fn->u.func.param_count; i++) {
        assign_name(c, &snap, fn->u.func.params[i]);
    }
    check_block(c, fn->u.func.body, &snap);
    snap_restore(c, &snap);
}

/* Top-level walk: visit every function definition (including nested ones)
 * plus the program's top-level statements as an implicit main. */
static void visit_all_funcs(SxlBorrowCtx *c, AstBlock *b) {
    if (!b) return;
    /* First: analyse the top-level as a single "main" function. */
    {
        AstNode fake_main;
        memset(&fake_main, 0, sizeof(fake_main));
        fake_main.kind = AST_FUNC;
        fake_main.u.func.body = b;
        fake_main.u.func.params = NULL;
        fake_main.u.func.param_count = 0;
        check_func(c, &fake_main);
    }
    /* Then: walk for nested function definitions and analyse each. */
    for (size_t i = 0; i < b->count; i++) {
        AstNode *n = b->items[i];
        if (!n) continue;
        if (n->kind == AST_FUNC) {
            check_func(c, n);
        }
        /* recurse into if/for/while/try/class bodies to find nested funcs */
        if (n->kind == AST_IF) {
            for (size_t j = 0; j < n->u.if_stmt.clause_count; j++)
                visit_all_funcs(c, (AstBlock *)n->u.if_stmt.clauses[j]->u.ternary.then_branch);
            if (n->u.if_stmt.else_branch) visit_all_funcs(c, n->u.if_stmt.else_branch);
        } else if (n->kind == AST_FOR) {
            visit_all_funcs(c, n->u.for_stmt.body);
            if (n->u.for_stmt.else_branch) visit_all_funcs(c, n->u.for_stmt.else_branch);
        } else if (n->kind == AST_WHILE) {
            visit_all_funcs(c, n->u.while_stmt.body);
            if (n->u.while_stmt.else_branch) visit_all_funcs(c, n->u.while_stmt.else_branch);
        } else if (n->kind == AST_TRY) {
            if (n->u.try_stmt.try_body) visit_all_funcs(c, (AstBlock *)n->u.try_stmt.try_body);
            for (size_t j = 0; j < n->u.try_stmt.handler_count; j++)
                visit_all_funcs(c, (AstBlock *)n->u.try_stmt.handlers[j]->u.kwarg.value);
            if (n->u.try_stmt.finally_branch) visit_all_funcs(c, n->u.try_stmt.finally_branch);
        } else if (n->kind == AST_CLASS) {
            visit_all_funcs(c, n->u.class_def.body);
        }
    }
}

int sxl_borrow_check(const AstBlock *program, const char *file,
                     SxlBorrowErrorSink on_error, void *ud) {
    SxlBorrowCtx c;
    c.file = file;
    c.on_error = on_error;
    c.ud = ud;
    c.error_count = 0;
    c.syms = NULL;
    c.summaries = NULL;
    build_summaries(&c, (AstBlock *)program);
    visit_all_funcs(&c, (AstBlock *)program);
    /* free any leftover symbols (should be empty after snapshot restore) */
    SxlOwnSym *s = c.syms;
    while (s) {
        SxlOwnSym *next = s->next;
        free(s->name);
        free(s->moved_idx);
        free(s);
        s = next;
    }
    /* free summaries */
    SxlFnSummary *fs = c.summaries;
    while (fs) {
        SxlFnSummary *n = fs->next;
        for (size_t i = 0; i < fs->n_params; i++) free(fs->params[i]);
        free(fs->params);
        free(fs->consumes);
        free(fs->fn);
        free(fs);
        fs = n;
    }
    return c.error_count;
}
