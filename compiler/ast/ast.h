#ifndef SXL_AST_H
#define SXL_AST_H

#include "common.h"
#include "lexer.h"

typedef enum {
    AST_INT, AST_FLOAT, AST_STRING, AST_BOOL, AST_NONE,
    AST_NAME, AST_LIST, AST_TUPLE, AST_DICT, AST_SET,
    AST_BINOP, AST_UNARY, AST_LOGICAL, AST_COMPARE, AST_CALL,
    AST_INDEX, AST_ATTR, AST_SLICE, AST_ASSIGN, AST_AUGASSIGN,
    AST_TERNARY, AST_LAMBDA, AST_FSTRING,
    AST_AWAIT,
    AST_MATCH,
    AST_ENUM,
    AST_TRAIT,
    AST_LISTCOMP,
    AST_SETCOMP,
    AST_EXPR_STMT, AST_BLOCK, AST_IF, AST_FOR, AST_WHILE,
    AST_FUNC, AST_RETURN, AST_CLASS, AST_IMPORT, AST_PASS,
    AST_BREAK, AST_CONTINUE, AST_GLOBAL, AST_NONLOCAL,
    AST_TRY, AST_RAISE, AST_WITH, AST_DELETE, AST_YIELD,
    AST_MOVE,
    AST_ANNOTATED_NAME, AST_KWARG,
} AstKind;

typedef struct AstNode AstNode;
typedef struct AstBlock AstBlock;

struct AstBlock {
    AstNode **items;
    size_t    count;
    size_t    capacity;
};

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
            bool    is_big;
            char   *digits;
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
            AstNode **kwargs; size_t kw_count, kw_cap;
        } call;

        struct {
            AstNode *obj;
            AstNode *index;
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
            AstNode *target;
            AstNode *value;
            AstNode *annotation;
        } assign;

        struct {
            BinOpKind op;
            AstNode *target;
            AstNode *value;
        } augassign;

        struct {
            AstNode *cond, *then_branch, *else_branch;
        } ternary;

        struct {
            char **params; size_t param_count, param_cap;
            int vararg_index;
            char *kwargs_name;
            AstNode **defaults;
            AstBlock *body;
            char *name; size_t name_len;
            bool is_async;
            AstNode **param_types;
            AstNode  *return_type;
            char **type_params; size_t type_param_count, type_param_cap;
        } func;

        struct {
            AstNode *value;
        } ret;

        struct {
            char *name; size_t name_len;
            AstNode **bases; size_t base_count, base_cap;
            AstBlock *body;
        } class_def;

        struct {
            char **names; size_t name_count, name_cap;
            char *module; size_t module_len;
            char *alias; size_t alias_len;
        } import;

        struct {
            AstBlock *body;
        } block;

        struct {
            AstNode **clauses;
            size_t clause_count, clause_cap;
            AstBlock *else_branch;
        } if_stmt;

        struct {
            AstNode *target;
            AstNode *iterable;
            AstBlock *body;
            AstBlock *else_branch;
        } for_stmt;

        struct {
            AstNode *cond;
            AstBlock *body;
            AstBlock *else_branch;
        } while_stmt;

        struct {
            char **names; size_t name_count, name_cap;
            bool is_nonlocal;
        } names_list;

        struct {
            AstNode *try_body;
            AstNode **handlers; size_t handler_count, handler_cap;
            AstBlock *else_branch;
            AstBlock *finally_branch;
        } try_stmt;

        struct {
            char *exc_name; size_t exc_name_len;
            AstBlock *body;
        } except_handler;

        struct {
            AstNode *exc;
        } raise;

        struct {
            char *key; size_t key_len;
            AstNode *value;
            char *as_name; size_t as_len;
        } kwarg;

        struct {
            AstNode *expr;
        } move_expr;

        struct {
            char *name; size_t name_len;
            AstNode *annotation;
        } annotated_name;

        struct {
            char **params; size_t param_count, param_cap;
            AstNode **defaults;
            AstNode *body;
        } lambda;

        struct {
            AstNode *expr;
        } await_expr;

        struct {
            AstNode *subject;
            AstNode ***alts;
            size_t *alt_counts;
            AstNode **guards;
            AstBlock **bodies;
            size_t case_count, case_cap;
        } match_stmt;

        struct {
            char *name; size_t name_len;
            struct {
                char *tag; size_t tag_len;
                char **fields; size_t field_count, field_cap;
            } *ctors;
            size_t ctor_count, ctor_cap;
        } enum_def;

        struct {
            char *name; size_t name_len;
            AstBlock *body;
        } trait_def;

        struct {
            AstNode *expr;
            AstNode *target;
            AstNode *iter;
            AstNode *cond;
            AstNode *next;
        } listcomp;
    } u;
};

typedef struct {
    char  *buf;
    size_t used;
    size_t cap;
} AstArena;

void        ast_arena_init(AstArena *a);
void        ast_arena_free(AstArena *a);
AstNode    *ast_alloc(AstArena *a, AstKind kind, SxlLoc loc);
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

AstNode *ast_int(AstArena *a, sxl_i64 v, SxlLoc loc);
AstNode *ast_bigint(AstArena *a, const char *digits, SxlLoc loc);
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

#endif
