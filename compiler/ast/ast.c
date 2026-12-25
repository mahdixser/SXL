/*
 * SXL - AST arena + constructor implementations.
 *
 * The arena is a bump allocator backed by a linked list of fixed-size chunks.
 * We never realloc a chunk: when one fills up we allocate a fresh chunk and
 * link it in. This keeps every previously-returned pointer valid for the
 * life of the arena, which matters because the parser stores AstNode and
 * AstBlock pointers inside other AstNodes while the arena is still growing.
 *
 * The constructors zero-initialize the node and fill only the fields that
 * matter for their kind, so every other field is predictably NULL/0. That
 * makes the evaluator's switch statement simple: it reads exactly the union
 * member for the current kind and ignores the rest.
 */
#include "ast.h"
#include <stdlib.h>
#include <string.h>

#define ARENA_CHUNK_SIZE (1 << 16)

typedef struct AstChunk {
    struct AstChunk *next;
    size_t   used;
    char     buf[ARENA_CHUNK_SIZE];
} AstChunk;

void ast_arena_init(AstArena *a) {
    a->used = 0;
    a->cap = ARENA_CHUNK_SIZE;
    a->buf = NULL;  /* first chunk allocated on first bump */
}

void ast_arena_free(AstArena *a) {
    /* buf points to the first chunk's payload; walk the linked list. */
    char *p = a->buf;
    if (!p) return;
    AstChunk *first = (AstChunk *)(p - offsetof(AstChunk, buf));
    AstChunk *c = first;
    while (c) {
        AstChunk *n = c->next;
        free(c);
        c = n;
    }
    a->buf = NULL;
    a->used = 0;
    a->cap = 0;
}

/* Bump the current chunk by `n` bytes (aligned to 8). If it does not fit,
 * allocate a new chunk and link it in. Never realloc an existing chunk. */
static void *ast_arena_bump(AstArena *a, size_t n) {
    size_t aligned = (n + 7) & ~(size_t)7;
    if (aligned > ARENA_CHUNK_SIZE) aligned = ARENA_CHUNK_SIZE;

    AstChunk *cur = NULL;
    if (a->buf) cur = (AstChunk *)(a->buf - offsetof(AstChunk, buf));
    if (!cur || cur->used + aligned > ARENA_CHUNK_SIZE) {
        AstChunk *nc = malloc(sizeof(AstChunk));
        nc->next = cur;
        nc->used = 0;
        cur = nc;
        a->buf = cur->buf;
        a->used = 0;
        a->cap = ARENA_CHUNK_SIZE;
    }
    void *p = cur->buf + cur->used;
    cur->used += aligned;
    return p;
}

AstNode *ast_alloc(AstArena *a, AstKind kind, SxlLoc loc) {
    AstNode *n = ast_arena_bump(a, sizeof(AstNode));
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    n->loc = loc;
    return n;
}

char *ast_strdup(AstArena *a, const char *s, size_t n) {
    char *p = ast_arena_bump(a, n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

AstBlock *ast_block_new(AstArena *a) {
    AstBlock *b = ast_arena_bump(a, sizeof(AstBlock));
    b->items = NULL; b->count = 0; b->capacity = 0;
    return b;
}

void ast_block_push(AstArena *a, AstBlock *b, AstNode *n) {
    (void)a;
    if (b->count >= b->capacity) {
        b->capacity = b->capacity ? b->capacity * 2 : 8;
        b->items = realloc(b->items, b->capacity * sizeof(AstNode *));
    }
    b->items[b->count++] = n;
}

AstNode *ast_int(AstArena *a, sxl_i64 v, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_INT, loc);
    n->u.integer.v = v;
    return n;
}
AstNode *ast_bigint(AstArena *a, const char *digits, SxlLoc loc) {
    /* v1.37.0-wip: exact big integer literal (lexer overflowed strtoll) */
    AstNode *n = ast_alloc(a, AST_INT, loc);
    n->u.integer.v = 0;
    n->u.integer.is_big = true;
    n->u.integer.digits = ast_strdup(a, digits, strlen(digits));
    return n;
}

AstNode *ast_float(AstArena *a, sxl_f64 v, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_FLOAT, loc);
    n->u.floating.v = v;
    return n;
}
AstNode *ast_string(AstArena *a, const char *s, size_t n, SxlLoc loc) {
    AstNode *node = ast_alloc(a, AST_STRING, loc);
    node->u.string.v = ast_strdup(a, s, n);
    node->u.string.len = n;
    return node;
}
AstNode *ast_bool(AstArena *a, bool v, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_BOOL, loc);
    n->u.boolean.v = v;
    return n;
}
AstNode *ast_none(AstArena *a, SxlLoc loc) {
    return ast_alloc(a, AST_NONE, loc);
}
AstNode *ast_name(AstArena *a, const char *s, size_t n, SxlLoc loc) {
    AstNode *node = ast_alloc(a, AST_NAME, loc);
    node->u.name.name = ast_strdup(a, s, n);
    node->u.name.len = n;
    return node;
}
AstNode *ast_binop(AstArena *a, BinOpKind op, AstNode *l, AstNode *r, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_BINOP, loc);
    n->u.binop.op = op; n->u.binop.lhs = l; n->u.binop.rhs = r;
    return n;
}
AstNode *ast_unary(AstArena *a, UnaryOpKind op, AstNode *operand, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_UNARY, loc);
    n->u.unary.op = op; n->u.unary.operand = operand;
    return n;
}
AstNode *ast_logical(AstArena *a, bool is_or, AstNode *l, AstNode *r, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_LOGICAL, loc);
    n->u.logical.is_or = is_or; n->u.logical.lhs = l; n->u.logical.rhs = r;
    return n;
}
AstNode *ast_compare(AstArena *a, CmpOpKind op, AstNode *l, AstNode *r, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_COMPARE, loc);
    n->u.compare.op = op; n->u.compare.lhs = l; n->u.compare.rhs = r;
    return n;
}
AstNode *ast_call(AstArena *a, AstNode *callee, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_CALL, loc);
    n->u.call.callee = callee;
    return n;
}
AstNode *ast_index(AstArena *a, AstNode *obj, AstNode *idx, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_INDEX, loc);
    n->u.index.obj = obj; n->u.index.index = idx;
    return n;
}
AstNode *ast_attr(AstArena *a, AstNode *obj, const char *name, size_t n, SxlLoc loc) {
    AstNode *node = ast_alloc(a, AST_ATTR, loc);
    node->u.attr.obj = obj;
    node->u.attr.attr = ast_strdup(a, name, n);
    node->u.attr.attr_len = n;
    return node;
}
AstNode *ast_assign(AstArena *a, AstNode *target, AstNode *value, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_ASSIGN, loc);
    n->u.assign.target = target; n->u.assign.value = value;
    return n;
}
AstNode *ast_augassign(AstArena *a, BinOpKind op, AstNode *target, AstNode *value, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_AUGASSIGN, loc);
    n->u.augassign.op = op; n->u.augassign.target = target; n->u.augassign.value = value;
    return n;
}
AstNode *ast_expr_stmt(AstArena *a, AstNode *e) {
    AstNode *n = ast_alloc(a, AST_EXPR_STMT, e->loc);
    n->u.block.body = ast_block_new(a);
    ast_block_push(a, n->u.block.body, e);
    return n;
}
AstNode *ast_if(AstArena *a, SxlLoc loc) {
    return ast_alloc(a, AST_IF, loc);
}
AstNode *ast_for(AstArena *a, AstNode *target, AstNode *iter, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_FOR, loc);
    n->u.for_stmt.target = target; n->u.for_stmt.iterable = iter;
    return n;
}
AstNode *ast_while(AstArena *a, AstNode *cond, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_WHILE, loc);
    n->u.while_stmt.cond = cond;
    return n;
}
AstNode *ast_func(AstArena *a, const char *name, size_t n, SxlLoc loc) {
    AstNode *node = ast_alloc(a, AST_FUNC, loc);
    node->u.func.name = name ? ast_strdup(a, name, n) : NULL;
    node->u.func.name_len = n;
    node->u.func.body = ast_block_new(a);
    node->u.func.vararg_index = -1;
    return node;
}
AstNode *ast_class(AstArena *a, const char *name, size_t n, SxlLoc loc) {
    AstNode *node = ast_alloc(a, AST_CLASS, loc);
    node->u.class_def.name = ast_strdup(a, name, n);
    node->u.class_def.name_len = n;
    node->u.class_def.body = ast_block_new(a);
    return node;
}
AstNode *ast_import(AstArena *a, SxlLoc loc) {
    return ast_alloc(a, AST_IMPORT, loc);
}
AstNode *ast_return(AstArena *a, AstNode *v, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_RETURN, loc);
    n->u.ret.value = v;
    return n;
}
AstNode *ast_pass(AstArena *a, SxlLoc loc)   { return ast_alloc(a, AST_PASS, loc); }
AstNode *ast_break(AstArena *a, SxlLoc loc)  { return ast_alloc(a, AST_BREAK, loc); }
AstNode *ast_continue(AstArena *a, SxlLoc loc) { return ast_alloc(a, AST_CONTINUE, loc); }
AstNode *ast_list(AstArena *a, SxlLoc loc) {
    return ast_alloc(a, AST_LIST, loc);
}
AstNode *ast_dict(AstArena *a, SxlLoc loc) {
    return ast_alloc(a, AST_DICT, loc);
}
AstNode *ast_move(AstArena *a, AstNode *expr, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_MOVE, loc);
    n->u.move_expr.expr = expr;
    return n;
}
AstNode *ast_match(AstArena *a, AstNode *subject, SxlLoc loc) {
    AstNode *n = ast_alloc(a, AST_MATCH, loc);
    n->u.match_stmt.subject = subject;
    n->u.match_stmt.alts = NULL;
    n->u.match_stmt.alt_counts = NULL;
    n->u.match_stmt.guards = NULL;
    n->u.match_stmt.bodies = NULL;
    n->u.match_stmt.case_count = 0;
    n->u.match_stmt.case_cap = 0;
    return n;
}
void ast_match_case_add(AstArena *a, AstNode *m, AstNode **alts, size_t alt_count,
                        AstNode *guard, AstBlock *body) {
    if (m->u.match_stmt.case_count >= m->u.match_stmt.case_cap) {
        m->u.match_stmt.case_cap = m->u.match_stmt.case_cap ? m->u.match_stmt.case_cap * 2 : 4;
        m->u.match_stmt.alts = realloc(m->u.match_stmt.alts,
            m->u.match_stmt.case_cap * sizeof(AstNode **));
        m->u.match_stmt.alt_counts = realloc(m->u.match_stmt.alt_counts,
            m->u.match_stmt.case_cap * sizeof(size_t));
        m->u.match_stmt.guards = realloc(m->u.match_stmt.guards,
            m->u.match_stmt.case_cap * sizeof(AstNode *));
        m->u.match_stmt.bodies = realloc(m->u.match_stmt.bodies,
            m->u.match_stmt.case_cap * sizeof(AstBlock *));
    }
    size_t i = m->u.match_stmt.case_count++;
    m->u.match_stmt.alts[i] = alts;
    m->u.match_stmt.alt_counts[i] = alt_count;
    m->u.match_stmt.guards[i] = guard;
    m->u.match_stmt.bodies[i] = body;
}
AstNode *ast_enum(AstArena *a, const char *name, size_t n, SxlLoc loc) {
    AstNode *node = ast_alloc(a, AST_ENUM, loc);
    node->u.enum_def.name = ast_strdup(a, name, n);
    node->u.enum_def.name_len = n;
    node->u.enum_def.ctors = NULL;
    node->u.enum_def.ctor_count = 0;
    node->u.enum_def.ctor_cap = 0;
    return node;
}
void ast_enum_ctor_add(AstArena *a, AstNode *e, const char *tag, size_t tag_len) {
    if (e->u.enum_def.ctor_count >= e->u.enum_def.ctor_cap) {
        e->u.enum_def.ctor_cap = e->u.enum_def.ctor_cap ? e->u.enum_def.ctor_cap * 2 : 4;
        e->u.enum_def.ctors = realloc(e->u.enum_def.ctors,
            e->u.enum_def.ctor_cap * sizeof(*e->u.enum_def.ctors));
    }
    size_t i = e->u.enum_def.ctor_count++;
    memset(&e->u.enum_def.ctors[i], 0, sizeof(e->u.enum_def.ctors[i]));
    e->u.enum_def.ctors[i].tag = ast_strdup(a, tag, tag_len);
    e->u.enum_def.ctors[i].tag_len = tag_len;
}
void ast_enum_field_add(AstArena *a, AstNode *e, size_t idx, const char *f, size_t flen) {
    size_t *cnt = &e->u.enum_def.ctors[idx].field_count;
    size_t *cap = &e->u.enum_def.ctors[idx].field_cap;
    if (*cnt >= *cap) {
        *cap = *cap ? *cap * 2 : 4;
        e->u.enum_def.ctors[idx].fields = realloc(e->u.enum_def.ctors[idx].fields,
            *cap * sizeof(char *));
    }
    e->u.enum_def.ctors[idx].fields[(*cnt)++] = ast_strdup(a, f, flen);
}
AstNode *ast_trait(AstArena *a, const char *name, size_t n, SxlLoc loc) {
    AstNode *node = ast_alloc(a, AST_TRAIT, loc);
    node->u.trait_def.name = ast_strdup(a, name, n);
    node->u.trait_def.name_len = n;
    node->u.trait_def.body = ast_block_new(a);
    return node;
}
