/*
 * SXL - Abstract Syntax Tree.
 *
 * Defines every node type the parser can produce. The tree is the IR between
 * the front end (lexer + parser) and the evaluator / future code generator.
 *
 * Memory model: every node is allocated from a single arena owned by the
 * parser. Freeing the arena frees the whole tree at once, which keeps the
 * evaluator simple (it never frees individual nodes) and fast.
 *
 * The node set covers the full Phase 1-2 surface of SX Lang: literals,
 * variables, arithmetic and logical expressions, assignments (including
 * compound assignments), if/elif/else, for-in, while, break/continue, pass,
 * function definitions and calls, return, classes with methods, imports,
 * list/tuple/dict literals, indexing, attribute access, and try/except.
 */
#ifndef SXL_AST_H
#define SXL_AST_H

#include "common.h"
#include "lexer.h"

typedef enum {
    /* Literals & leaves */
    AST_INT, AST_FLOAT, AST_STRING, AST_BOOL, AST_NONE,
    AST_NAME, AST_LIST, AST_TUPLE, AST_DICT, AST_SET,
    /* Expressions */
    AST_BINOP, AST_UNARY, AST_LOGICAL, AST_COMPARE, AST_CALL,
    AST_INDEX, AST_ATTR, AST_SLICE, AST_ASSIGN, AST_AUGASSIGN,
    AST_TERNARY, AST_LAMBDA, AST_FSTRING,
    AST_AWAIT,     /* v1.28.0: await expr (inside async functions) */
    AST_MATCH,     /* v1.29.0: match/case statement */
    AST_ENUM,      /* v1.29.0: user-defined enum (tagged constructors) */
    AST_TRAIT,     /* v1.29.0: trait declaration (required/default methods) */
    AST_LISTCOMP,  /* list comprehension: [expr for target in iter (if cond)*] */
    AST_SETCOMP,   /* set comprehension: {expr for target in iter (if cond)*} */
    /* Statements */
    AST_EXPR_STMT, AST_BLOCK, AST_IF, AST_FOR, AST_WHILE,
    AST_FUNC, AST_RETURN, AST_CLASS, AST_IMPORT, AST_PASS,
    AST_BREAK, AST_CONTINUE, AST_GLOBAL, AST_NONLOCAL,
    AST_TRY, AST_RAISE, AST_WITH, AST_DELETE, AST_YIELD,
    AST_MOVE,  /* `move x` expression - explicit ownership transfer */
    /* Patterns */
    AST_ANNOTATED_NAME, AST_KWARG,
} AstKind;

/* Forward declarations. */
typedef struct AstNode AstNode;
typedef struct AstBlock AstBlock;

struct AstBlock {
    AstNode **items;
    size_t    count;
    size_t    capacity;
};

/* Binary operators that carry meaning beyond the token: e.g. comparison
 * chains and the // and ** arithmetic operators. */
typedef enum {
    BIN_ADD, BIN_SUB, BIN_MUL, BIN_DIV, BIN_FLOORDIV, BIN_MOD, BIN_POW,
    BIN_AND, BIN_OR, BIN_XOR, BIN_SHL, BIN_SHR,
} BinOpKind;

typedef enum {
    CMP_EQ, CMP_NE, CMP_LT, CMP_GT, CMP_LE, CMP_GE, CMP_IN, CMP_NOTIN, CMP_IS, CMP_ISNOT,
} CmpOpKind;

typedef enum {
    UN_NEG, UN_POS, UN_NOT, UN_BITNOT,
} UnaryOpKind;

struct AstNode {
    AstKind kind;
    SxlLoc  loc;

    union {
        struct {
            sxl_i64 v;
            bool    is_big;   /* v1.37.0-wip: exceeds i64 - exact big integer */
            char   *digits;   /* decimal digit text (arena-owned) */
        }              integer;
        struct { sxl_f64 v; }              floating;
        struct { char *v; size_t len; }    string;
        struct { bool v; }                 boolean;
        struct { char *name; size_t len; } name;

        struct { AstNode **items; size_t count; size_t capacity; } list;

        struct {
            AstNode **keys; size_t key_count, key_cap;
            AstNode **vals; size_t val_count, val_cap;
        } dict;

        struct {
            BinOpKind op;
            AstNode *lhs, *rhs;
        } binop;

        struct {
            UnaryOpKind op;
            AstNode *operand;
        } unary;

        struct {
            /* and / or - short circuit */
            bool is_or;
            AstNode *lhs, *rhs;
        } logical;

        struct {
            CmpOpKind op;
            AstNode *lhs, *rhs;
        } compare;

        struct {
            AstNode *callee;
            AstNode **args; size_t arg_count, arg_cap;
            /* Keyword args: array of AstNode with kind AST_KWARG. */
            AstNode **kwargs; size_t kw_count, kw_cap;
        } call;

        struct {
            AstNode *obj;
            AstNode *index;       /* may be NULL when start-only slice */
            AstNode *slice_start;
            AstNode *slice_stop;
            AstNode *slice_step;
            bool is_slice;
        } index;

        struct {
            AstNode *obj;
            char *attr; size_t attr_len;
        } attr;

        struct {
            AstNode *target;    /* AST_NAME, AST_INDEX, AST_ATTR or AST_LIST for unpacking */
            AstNode *value;
            AstNode *annotation; /* type annotation for `name: T = v`; NULL otherwise.
                                  * The typechecker resolves this to a SxlType.
                                  * The evaluator ignores it - dynamic typing is
                                  * preserved when no --strict-types flag is set. */
        } assign;

        struct {
            BinOpKind op;       /* operator this compound-assign folds into */
            AstNode *target;
            AstNode *value;
        } augassign;

        struct {
            AstNode *cond, *then_branch, *else_branch;
        } ternary;

        struct {
            char **params; size_t param_count, param_cap;
            /* v1.37.0-wip: *args - index of the vararg param (the extra
             * positional arguments arrive there as a list); -1 = none */
            int vararg_index;
            /* v1.39.0: **kwargs - name of the parameter that collects the
             * extra keyword arguments as a dict; NULL when absent. The IR
             * does not lower functions with one (they run on the
             * evaluator, like generators). */
            char *kwargs_name;
            AstNode **defaults; /* parallel to params; NULL when no default */
            AstBlock *body;
            char *name; size_t name_len;
            bool is_async;
            /* Static type annotations (v1.4.0+). param_types[i] is the
             * annotation AST for params[i]; NULL when the parameter is
             * unannotated. return_type is the annotation after `-> T`, or
             * NULL. The typechecker resolves these to SxlType; the dynamic
             * evaluator ignores them. */
            AstNode **param_types; /* parallel to params; NULL when unannotated */
            AstNode  *return_type; /* NULL when absent */
            /* v1.31.0: declared type parameters - `def f[T, U](...)`.
             * When present, the evaluator enforces the generic annotations
             * at call boundaries; IR lowering bails so enforcement is
             * consistent on every path. */
            char **type_params; size_t type_param_count, type_param_cap;
        } func;

        struct {
            AstNode *value;  /* may be NULL */
        } ret;

        struct {
            char *name; size_t name_len;
            AstNode **bases; size_t base_count, base_cap;
            AstBlock *body;
        } class_def;

        struct {
            char **names; size_t name_count, name_cap;
            char *module; size_t module_len;  /* for "from X import ..." */
            char *alias; size_t alias_len;    /* for "import X as Y" */
        } import;

        struct {
            AstBlock *body;
        } block;

        struct {
            AstNode **clauses; /* each clause: AST_IF with cond and then-branch */
            size_t clause_count, clause_cap;
            AstBlock *else_branch;
        } if_stmt;

        struct {
            AstNode *target;   /* AST_NAME */
            AstNode *iterable;
            AstBlock *body;
            AstBlock *else_branch; /* optional */
        } for_stmt;

        struct {
            AstNode *cond;
            AstBlock *body;
            AstBlock *else_branch;
        } while_stmt;

        struct {
            char **names; size_t name_count, name_cap;  /* for `global x` etc */
            bool is_nonlocal;  /* true when written as `nonlocal x, y` */
        } names_list;

        struct {
            AstNode *try_body;       /* block */
            AstNode **handlers; size_t handler_count, handler_cap;
            AstBlock *else_branch;
            AstBlock *finally_branch;
        } try_stmt;

        struct {
            char *exc_name; size_t exc_name_len;
            AstBlock *body;
        } except_handler;

        struct {
            AstNode *exc;  /* may be NULL */
        } raise;

        struct {
            char *key; size_t key_len;
            AstNode *value;
            /* try handler reuse: `except <exc> as <name>` binds the error
             * message to <name> for the handler body (v1.35.0) */
            char *as_name; size_t as_len;
        } kwarg;

        /* `move x` expression - marks an explicit ownership transfer.
         * Carries the inner expression; semantics: evaluate it once and
         * invalidate the source binding. Used by the borrow checker and
         * (in future) the native backend to emit a pointer move rather
         * than a copy. */
        struct {
            AstNode *expr;
        } move_expr;

        struct {
            char *name; size_t name_len;
            AstNode *annotation;  /* may be NULL */
        } annotated_name;

        /* Lambda: a nameless function with parameters and a single
         * expression body. Stored using the same layout as a full function
         * (params/defaults/body) so the evaluator can reuse AST_FUNC. */
        struct {
            char **params; size_t param_count, param_cap;
            AstNode **defaults;  /* NULL when no default */
            AstNode *body;       /* single expression (not a block) */
        } lambda;

        /* v1.28.0: await expression - `await <expr>` */
        struct {
            AstNode *expr;
        } await_expr;

        /* v1.29.0: match statement - one case = alternation of patterns,
         * an optional `if` guard, and the body block */
        struct {
            AstNode *subject;
            AstNode ***alts;      /* per case: array of pattern nodes */
            size_t *alt_counts;
            AstNode **guards;     /* NULL when no guard */
            AstBlock **bodies;
            size_t case_count, case_cap;
        } match_stmt;

        /* v1.29.0: enum declaration - `enum Name: Ctor(fields), Bare, ...` */
        struct {
            char *name; size_t name_len;
            struct {
                char *tag; size_t tag_len;
                char **fields; size_t field_count, field_cap;
            } *ctors;
            size_t ctor_count, ctor_cap;
        } enum_def;

        /* v1.29.0: trait declaration - `trait Name: def m(self), def n(self): ...` */
        struct {
            char *name; size_t name_len;
            AstBlock *body;       /* def statements; empty body = abstract */
        } trait_def;

        /* List comprehension: [expr for target in iter (if cond)*]
         * Multiple for-clauses chain via nested comprehension. */
        struct {
            AstNode *expr;       /* output expression */
            AstNode *target;     /* AST_NAME or AST_LIST for unpacking */
            AstNode *iter;       /* iterable for the first for-clause */
            AstNode *cond;       /* optional if-condition, may be NULL */
            AstNode *next;       /* nested comprehension for the next for, NULL if last */
        } listcomp;
    } u;
};

/* Arena used to allocate AST nodes and their owned strings. */
typedef struct {
    char  *buf;
    size_t used;
    size_t cap;
} AstArena;

void        ast_arena_init(AstArena *a);
void        ast_arena_free(AstArena *a);
AstNode    *ast_alloc(AstArena *a, AstKind kind, SxlLoc loc);
/* v1.29.0: match / enum / trait */
AstNode *ast_match(AstArena *a, AstNode *subject, SxlLoc loc);
void ast_match_case_add(AstArena *a, AstNode *m, AstNode **alts, size_t alt_count,
                        AstNode *guard, AstBlock *body);
AstNode *ast_enum(AstArena *a, const char *name, size_t n, SxlLoc loc);
void ast_enum_ctor_add(AstArena *a, AstNode *e, const char *tag, size_t tag_len);
void ast_enum_field_add(AstArena *a, AstNode *e, size_t idx, const char *f, size_t flen);
AstNode *ast_trait(AstArena *a, const char *name, size_t n, SxlLoc loc);
char       *ast_strdup(AstArena *a, const char *s, size_t n);
AstBlock   *ast_block_new(AstArena *a);
void        ast_block_push(AstArena *a, AstBlock *b, AstNode *n);

/* Helper constructors that read like the grammar they implement. */
AstNode *ast_int(AstArena *a, sxl_i64 v, SxlLoc loc);
AstNode *ast_bigint(AstArena *a, const char *digits, SxlLoc loc);   /* v1.37.0-wip */
AstNode *ast_float(AstArena *a, sxl_f64 v, SxlLoc loc);
AstNode *ast_string(AstArena *a, const char *s, size_t n, SxlLoc loc);
AstNode *ast_bool(AstArena *a, bool v, SxlLoc loc);
AstNode *ast_none(AstArena *a, SxlLoc loc);
AstNode *ast_name(AstArena *a, const char *s, size_t n, SxlLoc loc);
AstNode *ast_binop(AstArena *a, BinOpKind op, AstNode *l, AstNode *r, SxlLoc loc);
AstNode *ast_unary(AstArena *a, UnaryOpKind op, AstNode *operand, SxlLoc loc);
AstNode *ast_logical(AstArena *a, bool is_or, AstNode *l, AstNode *r, SxlLoc loc);
AstNode *ast_compare(AstArena *a, CmpOpKind op, AstNode *l, AstNode *r, SxlLoc loc);
AstNode *ast_call(AstArena *a, AstNode *callee, SxlLoc loc);
AstNode *ast_index(AstArena *a, AstNode *obj, AstNode *idx, SxlLoc loc);
AstNode *ast_attr(AstArena *a, AstNode *obj, const char *name, size_t n, SxlLoc loc);
AstNode *ast_assign(AstArena *a, AstNode *target, AstNode *value, SxlLoc loc);
AstNode *ast_augassign(AstArena *a, BinOpKind op, AstNode *target, AstNode *value, SxlLoc loc);
AstNode *ast_expr_stmt(AstArena *a, AstNode *e);
AstNode *ast_if(AstArena *a, SxlLoc loc);
AstNode *ast_for(AstArena *a, AstNode *target, AstNode *iter, SxlLoc loc);
AstNode *ast_while(AstArena *a, AstNode *cond, SxlLoc loc);
AstNode *ast_func(AstArena *a, const char *name, size_t n, SxlLoc loc);
AstNode *ast_class(AstArena *a, const char *name, size_t n, SxlLoc loc);
AstNode *ast_import(AstArena *a, SxlLoc loc);
AstNode *ast_return(AstArena *a, AstNode *v, SxlLoc loc);
AstNode *ast_pass(AstArena *a, SxlLoc loc);
AstNode *ast_break(AstArena *a, SxlLoc loc);
AstNode *ast_continue(AstArena *a, SxlLoc loc);
AstNode *ast_list(AstArena *a, SxlLoc loc);
AstNode *ast_dict(AstArena *a, SxlLoc loc);
AstNode *ast_move(AstArena *a, AstNode *expr, SxlLoc loc);

#endif /* SXL_AST_H */
