/*
 * SXL - Static type representation: implementation.
 *
 * See type.h for the design rationale. This file is deliberately small and
 * self-contained: it knows about AST shapes (to resolve annotations) but
 * nothing about the evaluator. The typechecker (typecheck.c) is the only
 * other consumer.
 *
 * Memory: every SxlType is allocated from a dedicated SxlTypeArena, which
 * is a simple chunk-list bump allocator. We never free a type individually;
 * the caller frees the whole arena when the checker is done.
 */
#include "type.h"
#include "ast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- arena ---- */

#define SXL_TYPE_CHUNK_BYTES 4096

void sxl_type_arena_init(SxlTypeArena *a) {
    a->head = NULL;
}

void sxl_type_arena_free(SxlTypeArena *a) {
    SxlTypeChunk *c = a->head;
    while (c) {
        SxlTypeChunk *next = c->next;
        free(c->buf);
        free(c);
        c = next;
    }
    a->head = NULL;
}

static void *type_arena_alloc(SxlTypeArena *a, size_t n) {
    /* Keep allocations aligned to 8 bytes; types and arrays both need it. */
    n = (n + 7u) & ~(size_t)7u;
    SxlTypeChunk *c = a->head;
    if (!c || c->used + n > c->cap) {
        size_t cap = n > SXL_TYPE_CHUNK_BYTES ? n : SXL_TYPE_CHUNK_BYTES;
        SxlTypeChunk *nc = (SxlTypeChunk *)malloc(sizeof(SxlTypeChunk));
        nc->buf = (char *)malloc(cap);
        nc->cap = cap;
        nc->used = 0;
        nc->next = c;
        a->head = nc;
        c = nc;
    }
    void *p = c->buf + c->used;
    c->used += n;
    memset(p, 0, n);
    return p;
}

static SxlType *type_alloc(SxlTypeArena *a) {
    return (SxlType *)type_arena_alloc(a, sizeof(SxlType));
}

/* ---- constructors ---- */

SxlType *sxl_type_new_scalar(SxlTypeArena *a, SxlTypeKind kind) {
    SxlType *t = type_alloc(a);
    t->kind = kind;
    return t;
}

SxlType *sxl_type_new_list(SxlTypeArena *a, SxlType *elem) {
    SxlType *t = type_alloc(a);
    t->kind = SXLT_LIST;
    t->u.list.elem = elem;
    return t;
}

SxlType *sxl_type_new_array(SxlTypeArena *a, SxlType *elem, sxl_u64 n) {
    SxlType *t = type_alloc(a);
    t->kind = SXLT_ARRAY;
    t->u.array.elem = elem;
    t->u.array.n = n;
    return t;
}

SxlType *sxl_type_new_dict(SxlTypeArena *a, SxlType *key, SxlType *val) {
    SxlType *t = type_alloc(a);
    t->kind = SXLT_DICT;
    t->u.dict.key = key;
    t->u.dict.val = val;
    return t;
}

SxlType *sxl_type_new_tuple(SxlTypeArena *a, SxlType **items, sxl_u64 n) {
    SxlType *t = type_alloc(a);
    t->kind = SXLT_TUPLE;
    SxlType **copy = (SxlType **)type_arena_alloc(a, (n ? n : 1) * sizeof(SxlType *));
    if (n) memcpy(copy, items, n * sizeof(SxlType *));
    t->u.tuple.items = copy;
    t->u.tuple.n = n;
    return t;
}

SxlType *sxl_type_new_func(SxlTypeArena *a, SxlType **params, sxl_u64 n, SxlType *ret) {
    SxlType *t = type_alloc(a);
    t->kind = SXLT_FUNC;
    SxlType **copy = (SxlType **)type_arena_alloc(a, (n ? n : 1) * sizeof(SxlType *));
    if (n) memcpy(copy, params, n * sizeof(SxlType *));
    t->u.func.params = copy;
    t->u.func.n = n;
    t->u.func.ret = ret;
    return t;
}

SxlType *sxl_type_new_ptr(SxlTypeArena *a, SxlType *to) {
    SxlType *t = type_alloc(a);
    t->kind = SXLT_PTR;
    t->u.ptr.to = to;
    return t;
}

SxlType *sxl_type_any(SxlTypeArena *a)     { return sxl_type_new_scalar(a, SXLT_ANY); }
SxlType *sxl_type_unknown(SxlTypeArena *a) { return sxl_type_new_scalar(a, SXLT_UNKNOWN); }

/* ---- equality / subtyping ---- */

bool sxl_type_eq(const SxlType *a, const SxlType *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->kind == SXLT_ANY || b->kind == SXLT_ANY) return true;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case SXLT_LIST:  return sxl_type_eq(a->u.list.elem, b->u.list.elem);
        case SXLT_ARRAY: return sxl_type_eq(a->u.array.elem, b->u.array.elem)
                              && a->u.array.n == b->u.array.n;
        case SXLT_DICT:  return sxl_type_eq(a->u.dict.key, b->u.dict.key)
                              && sxl_type_eq(a->u.dict.val, b->u.dict.val);
        case SXLT_TUPLE: {
            if (a->u.tuple.n != b->u.tuple.n) return false;
            for (sxl_u64 i = 0; i < a->u.tuple.n; i++)
                if (!sxl_type_eq(a->u.tuple.items[i], b->u.tuple.items[i])) return false;
            return true;
        }
        case SXLT_FUNC: {
            if (a->u.func.n != b->u.func.n) return false;
            for (sxl_u64 i = 0; i < a->u.func.n; i++)
                if (!sxl_type_eq(a->u.func.params[i], b->u.func.params[i])) return false;
            return sxl_type_eq(a->u.func.ret, b->u.func.ret);
        }
        case SXLT_PTR: return sxl_type_eq(a->u.ptr.to, b->u.ptr.to);
        default: return true; /* scalars: same kind already checked */
    }
}

bool sxl_type_assignable(const SxlType *target, const SxlType *child) {
    if (!target || !child) return false;
    if (target->kind == SXLT_ANY) return true;    /* any accepts everything */
    if (child->kind == SXLT_UNKNOWN) return true; /* inference in progress */
    return sxl_type_eq(target, child);
}

/* ---- describe (for diagnostics) ---- */

static void describe_into(char **buf, size_t *cap, size_t *len, const char *s) {
    size_t sl = strlen(s);
    if (*len + sl + 1 > *cap) {
        *cap = (*len + sl + 1) * 2;
        *buf = (char *)realloc(*buf, *cap);
    }
    memcpy(*buf + *len, s, sl);
    *len += sl;
    (*buf)[*len] = 0;
}

static void describe_rec(const SxlType *t, char **buf, size_t *cap, size_t *len) {
    if (!t) { describe_into(buf, cap, len, "?"); return; }
    switch (t->kind) {
        case SXLT_I8:  describe_into(buf, cap, len, "i8");  break;
        case SXLT_I16: describe_into(buf, cap, len, "i16"); break;
        case SXLT_I32: describe_into(buf, cap, len, "i32"); break;
        case SXLT_I64: describe_into(buf, cap, len, "i64"); break;
        case SXLT_U8:  describe_into(buf, cap, len, "u8");  break;
        case SXLT_U16: describe_into(buf, cap, len, "u16"); break;
        case SXLT_U32: describe_into(buf, cap, len, "u32"); break;
        case SXLT_U64: describe_into(buf, cap, len, "u64"); break;
        case SXLT_F32: describe_into(buf, cap, len, "f32"); break;
        case SXLT_F64: describe_into(buf, cap, len, "f64"); break;
        case SXLT_BOOL:   describe_into(buf, cap, len, "bool");   break;
        case SXLT_NONE:   describe_into(buf, cap, len, "none");   break;
        case SXLT_STRING: describe_into(buf, cap, len, "string"); break;
        case SXLT_ANY:    describe_into(buf, cap, len, "any");    break;
        case SXLT_UNKNOWN:describe_into(buf, cap, len, "_");      break;
        case SXLT_LIST: {
            describe_into(buf, cap, len, "List[");
            describe_rec(t->u.list.elem, buf, cap, len);
            describe_into(buf, cap, len, "]");
            break;
        }
        case SXLT_ARRAY: {
            describe_into(buf, cap, len, "Array[");
            describe_rec(t->u.array.elem, buf, cap, len);
            char nbuf[32];
            snprintf(nbuf, sizeof(nbuf), ", %llu",
                     (unsigned long long)t->u.array.n);
            describe_into(buf, cap, len, nbuf);
            describe_into(buf, cap, len, "]");
            break;
        }
        case SXLT_DICT: {
            describe_into(buf, cap, len, "Dict[");
            describe_rec(t->u.dict.key, buf, cap, len);
            describe_into(buf, cap, len, ", ");
            describe_rec(t->u.dict.val, buf, cap, len);
            describe_into(buf, cap, len, "]");
            break;
        }
        case SXLT_TUPLE: {
            describe_into(buf, cap, len, "Tuple[");
            for (sxl_u64 i = 0; i < t->u.tuple.n; i++) {
                if (i) describe_into(buf, cap, len, ", ");
                describe_rec(t->u.tuple.items[i], buf, cap, len);
            }
            describe_into(buf, cap, len, "]");
            break;
        }
        case SXLT_FUNC: {
            describe_into(buf, cap, len, "fn(");
            for (sxl_u64 i = 0; i < t->u.func.n; i++) {
                if (i) describe_into(buf, cap, len, ", ");
                describe_rec(t->u.func.params[i], buf, cap, len);
            }
            describe_into(buf, cap, len, ") -> ");
            describe_rec(t->u.func.ret, buf, cap, len);
            break;
        }
        case SXLT_PTR: {
            describe_into(buf, cap, len, "Ptr[");
            describe_rec(t->u.ptr.to, buf, cap, len);
            describe_into(buf, cap, len, "]");
            break;
        }
    }
}

char *sxl_type_describe(const SxlType *t) {
    char *buf = NULL; size_t cap = 0, len = 0;
    describe_rec(t, &buf, &cap, &len);
    if (!buf) { buf = strdup("?"); }
    return buf;
}

/* ---- sizeof ---- */

sxl_u64 sxl_type_sizeof(const SxlType *t) {
    if (!t) return 0;
    switch (t->kind) {
        case SXLT_I8: case SXLT_U8: case SXLT_BOOL:        return 1;
        case SXLT_I16: case SXLT_U16:                       return 2;
        case SXLT_I32: case SXLT_U32: case SXLT_F32:        return 4;
        case SXLT_I64: case SXLT_U64: case SXLT_F64:        return 8;
        case SXLT_NONE:                                     return 0;
        /* Reference types: the slot holds a pointer. */
        case SXLT_STRING: case SXLT_LIST: case SXLT_DICT:
        case SXLT_TUPLE: case SXLT_FUNC: case SXLT_PTR:     return sizeof(void*);
        case SXLT_ANY: case SXLT_UNKNOWN:                   return sizeof(void*);
        case SXLT_ARRAY: {
            sxl_u64 es = sxl_type_sizeof(t->u.array.elem);
            return es * t->u.array.n;  /* inline, stack-able, fixed size */
        }
    }
    return 0;
}

/* ---- resolve an annotation AST node into a SxlType ----
 *
 * Expected AST shapes (see ast.h for the field names):
 *   AST_NAME 'i32'              -> primitive
 *   AST_INDEX head[index]       -> List[T], Dict[K,V], Array[T,N], Tuple[...], Ptr[T]
 *
 * The index expression may be a single type, or a tuple/list literal of
 * types (for Dict[K,V], Tuple[T0,T1,...], Array[T,N]). The length N in
 * Array[T,N] must be an AST_INT literal.
 */

static bool match_primitive(const char *name, size_t name_len, SxlTypeKind *out) {
#define IS(s, k) if (name_len == strlen(s) && memcmp(name, s, name_len) == 0) { *out = k; return true; }
    IS("i8", SXLT_I8) IS("i16", SXLT_I16) IS("i32", SXLT_I32) IS("i64", SXLT_I64)
    IS("u8", SXLT_U8) IS("u16", SXLT_U16) IS("u32", SXLT_U32) IS("u64", SXLT_U64)
    IS("f32", SXLT_F32) IS("f64", SXLT_F64)
    IS("bool", SXLT_BOOL) IS("none", SXLT_NONE) IS("string", SXLT_STRING)
    IS("any", SXLT_ANY)
#undef IS
    return false;
}

static SxlType *resolve_rec(SxlTypeArena *a, const AstNode *ann,
                            bool *ok, char **err);

/* Collect the type-arguments from an index expression. `idx` may be a bare
 * type, or an AST_TUPLE/AST_LIST of types (and, for Array, one int literal). */
static void collect_args(SxlTypeArena *a, const AstNode *idx,
                         SxlType **out, sxl_u64 *n_out, sxl_u64 cap,
                         const AstNode **raw_int, bool *ok, char **err) {
    *n_out = 0;
    *raw_int = NULL;
    if (idx->kind == AST_TUPLE || idx->kind == AST_LIST) {
        for (size_t i = 0; i < idx->u.list.count; i++) {
            if (*n_out >= cap) {
                *err = strdup("too many type parameters"); *ok = false; return;
            }
            const AstNode *raw = idx->u.list.items[i];
            if (raw->kind == AST_INT) {
                /* An integer literal in a parameter list is only legal as the
                 * length of Array[T, N]. Stash it for the caller. */
                raw_int[*n_out] = raw;
                out[*n_out] = NULL;
            } else {
                out[*n_out] = resolve_rec(a, raw, ok, err);
                if (!*ok) return;
            }
            (*n_out)++;
        }
    } else if (idx->kind == AST_INT) {
        if (*n_out >= cap) { *err = strdup("too many type parameters"); *ok = false; return; }
        raw_int[*n_out] = idx;
        out[*n_out] = NULL;
        (*n_out)++;
    } else {
        if (*n_out >= cap) { *err = strdup("too many type parameters"); *ok = false; return; }
        out[*n_out] = resolve_rec(a, idx, ok, err);
        if (!*ok) return;
        (*n_out)++;
    }
}

static SxlType *resolve_rec(SxlTypeArena *a, const AstNode *ann,
                            bool *ok, char **err) {
    *ok = true;
    *err = NULL;
    if (!ann) { return sxl_type_unknown(a); }

    if (ann->kind == AST_NAME) {
        SxlTypeKind k;
        if (match_primitive(ann->u.name.name, ann->u.name.len, &k)) {
            return sxl_type_new_scalar(a, k);
        }
        const char *nm = ann->u.name.name;
        size_t nl = ann->u.name.len;
        if ((nl == 4 && memcmp(nm, "List", 4) == 0) ||
            (nl == 4 && memcmp(nm, "Dict", 4) == 0) ||
            (nl == 5 && memcmp(nm, "Array", 5) == 0) ||
            (nl == 5 && memcmp(nm, "Tuple", 5) == 0) ||
            (nl == 3 && memcmp(nm, "Ptr", 3) == 0)) {
            char buf[64];
            snprintf(buf, sizeof(buf), "type '%.*s' needs parameters",
                     (int)nl, nm);
            *err = strdup(buf);
            *ok = false;
            return sxl_type_unknown(a);
        }
        char buf[128];
        snprintf(buf, sizeof(buf), "unknown type '%.*s'", (int)nl, nm);
        *err = strdup(buf);
        *ok = false;
        return sxl_type_unknown(a);
    }

    if (ann->kind == AST_INDEX) {
        const AstNode *head = ann->u.index.obj;
        const AstNode *idx  = ann->u.index.index;
        if (!head || head->kind != AST_NAME) {
            *err = strdup("invalid type expression");
            *ok = false;
            return sxl_type_unknown(a);
        }
        const char *nm = head->u.name.name;
        size_t nl = head->u.name.len;

        SxlType *items[8] = {0};
        sxl_u64 n = 0;
        const AstNode *raw_ints[8] = {0};
        collect_args(a, idx, items, &n, 8, raw_ints, ok, err);
        if (!*ok) return sxl_type_unknown(a);

        if (nl == 4 && memcmp(nm, "List", 4) == 0) {
            if (n != 1) { *err = strdup("List needs exactly 1 type parameter"); *ok = false; return sxl_type_unknown(a); }
            return sxl_type_new_list(a, items[0]);
        }
        if (nl == 3 && memcmp(nm, "Ptr", 3) == 0) {
            if (n != 1) { *err = strdup("Ptr needs exactly 1 type parameter"); *ok = false; return sxl_type_unknown(a); }
            return sxl_type_new_ptr(a, items[0]);
        }
        if (nl == 5 && memcmp(nm, "Array", 5) == 0) {
            if (n != 2 || !items[0] || !raw_ints[1]) {
                *err = strdup("Array[T, N] needs a type and an integer length");
                *ok = false; return sxl_type_unknown(a);
            }
            return sxl_type_new_array(a, items[0], (sxl_u64)raw_ints[1]->u.integer.v);
        }
        if (nl == 4 && memcmp(nm, "Dict", 4) == 0) {
            if (n != 2) { *err = strdup("Dict[K, V] needs 2 type parameters"); *ok = false; return sxl_type_unknown(a); }
            return sxl_type_new_dict(a, items[0], items[1]);
        }
        if (nl == 5 && memcmp(nm, "Tuple", 5) == 0) {
            return sxl_type_new_tuple(a, items, n);
        }
        char buf[128];
        snprintf(buf, sizeof(buf), "unknown type '%.*s'", (int)nl, nm);
        *err = strdup(buf);
        *ok = false;
        return sxl_type_unknown(a);
    }

    *err = strdup("type annotation must be a name or subscript");
    *ok = false;
    return sxl_type_unknown(a);
}

SxlType *sxl_type_from_ast(SxlTypeArena *a, const AstNode *ann,
                           bool *ok, char **err) {
    return resolve_rec(a, ann, ok, err);
}
