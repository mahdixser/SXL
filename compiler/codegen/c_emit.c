#include "c_emit.h"
#include "type.h"
#include "ast.h"
#include "lexer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

typedef struct {
    FILE *out;
    const char *src_file;
    void (*on_error)(const char *file, int line, const char *msg, void *ud);
    void *ud;
    int error_count;
    int indent;
    SxlTypeArena arena;
    bool in_function;

    struct { const char *name; size_t name_len; const SxlType *type; } *syms;
    size_t sym_count, sym_cap;

    struct { const char *name; size_t name_len; const SxlType *ret; } *funcs;
    size_t func_count, func_cap;

    bool list_used[32];

    struct { SxlTypeKind k, v; } *dict_pairs;
    size_t dict_count, dict_cap;

    int uniq;
} Emitter;

static void sym_bind(Emitter *e, const char *name, size_t name_len, const SxlType *t) {
    for (size_t i = 0; i < e->sym_count; i++) {
        if (e->syms[i].name_len == name_len &&
            memcmp(e->syms[i].name, name, name_len) == 0) {
            e->syms[i].type = t;
            return;
        }
    }
    if (e->sym_count >= e->sym_cap) {
        e->sym_cap = e->sym_cap ? e->sym_cap * 2 : 16;
        e->syms = realloc(e->syms, e->sym_cap * sizeof(*e->syms));
    }
    e->syms[e->sym_count].name = name;
    e->syms[e->sym_count].name_len = name_len;
    e->syms[e->sym_count].type = t;
    e->sym_count++;
}

static const SxlType *sym_lookup(Emitter *e, const char *name, size_t name_len) {
    for (size_t i = 0; i < e->sym_count; i++) {
        if (e->syms[i].name_len == name_len &&
            memcmp(e->syms[i].name, name, name_len) == 0)
            return e->syms[i].type;
    }
    return NULL;
}

static void func_bind_ret(Emitter *e, const char *name, size_t name_len,
                          const SxlType *ret) {
    if (e->func_count >= e->func_cap) {
        e->func_cap = e->func_cap ? e->func_cap * 2 : 16;
        e->funcs = realloc(e->funcs, e->func_cap * sizeof(*e->funcs));
    }
    e->funcs[e->func_count].name = name;
    e->funcs[e->func_count].name_len = name_len;
    e->funcs[e->func_count].ret = ret;
    e->func_count++;
}

static const SxlType *func_ret_lookup(Emitter *e, const char *name, size_t name_len) {
    for (size_t i = 0; i < e->func_count; i++) {
        if (e->funcs[i].name_len == name_len &&
            memcmp(e->funcs[i].name, name, name_len) == 0)
            return e->funcs[i].ret;
    }
    return NULL;
}

static void emit_error(Emitter *e, SxlLoc loc, const char *msg) {
    e->error_count++;
    if (e->on_error) e->on_error(e->src_file, loc.line, msg, e->ud);
}

static void emit_errorf(Emitter *e, SxlLoc loc, const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    emit_error(e, loc, buf);
}


static void indent(Emitter *e) { e->indent++; }
static void dedent(Emitter *e) { e->indent--; }
static void nl(Emitter *e) { fputc('\n', e->out); }
static void putind(Emitter *e) { for (int i = 0; i < e->indent; i++) fputs("    ", e->out); }


static const char *c_type_of(const SxlType *t) {
    if (!t) return "/*?*/void";
    switch (t->kind) {
        case SXLT_I8:   return "sxl_i8";
        case SXLT_I16:  return "sxl_i16";
        case SXLT_I32:  return "sxl_i32";
        case SXLT_I64:  return "sxl_i64";
        case SXLT_U8:   return "sxl_u8";
        case SXLT_U16:  return "sxl_u16";
        case SXLT_U32:  return "sxl_u32";
        case SXLT_U64:  return "sxl_u64";
        case SXLT_F32:  return "sxl_f32";
        case SXLT_F64:  return "sxl_f64";
        case SXLT_BOOL: return "sxl_bool";
        case SXLT_NONE: return "void";
        case SXLT_STRING: return "const char*";
        default: return "/*unsupported*/void";
    }
}

static const char *kind_suffix(SxlTypeKind k) {
    switch (k) {
        case SXLT_I8:   return "i8";
        case SXLT_I16:  return "i16";
        case SXLT_I32:  return "i32";
        case SXLT_I64:  return "i64";
        case SXLT_U8:   return "u8";
        case SXLT_U16:  return "u16";
        case SXLT_U32:  return "u32";
        case SXLT_U64:  return "u64";
        case SXLT_F32:  return "f32";
        case SXLT_F64:  return "f64";
        case SXLT_BOOL: return "bool";
        case SXLT_STRING: return "str";
        default: return NULL;
    }
}

static bool kind_is_scalar(SxlTypeKind k) { return kind_suffix(k) != NULL; }

static const char *c_type_buf(const SxlType *t, char *buf, size_t sz) {
    if (t && t->kind == SXLT_LIST && t->u.list.elem) {
        const char *sfx = kind_suffix(t->u.list.elem->kind);
        if (sfx) {
            snprintf(buf, sz, "sxl_list_%s *", sfx);
            return buf;
        }
    }
    if (t && t->kind == SXLT_DICT && t->u.dict.key && t->u.dict.val) {
        const char *ks = kind_suffix(t->u.dict.key->kind);
        const char *vs = kind_suffix(t->u.dict.val->kind);
        if (ks && vs) {
            snprintf(buf, sz, "sxl_dict_%s_%s *", ks, vs);
            return buf;
        }
    }
    return c_type_of(t);
}

static void dict_mark(Emitter *e, SxlTypeKind k, SxlTypeKind v) {
    for (size_t i = 0; i < e->dict_count; i++)
        if (e->dict_pairs[i].k == k && e->dict_pairs[i].v == v) return;
    if (e->dict_count >= e->dict_cap) {
        e->dict_cap = e->dict_cap ? e->dict_cap * 2 : 8;
        e->dict_pairs = realloc(e->dict_pairs, e->dict_cap * sizeof(*e->dict_pairs));
    }
    e->dict_pairs[e->dict_count].k = k;
    e->dict_pairs[e->dict_count].v = v;
    e->dict_count++;
}

static SxlType *resolve_type(Emitter *e, const AstNode *ann) {
    if (!ann) return NULL;
    bool ok = false; char *err = NULL;
    SxlType *t = sxl_type_from_ast(&e->arena, ann, &ok, &err);
    if (!ok) {
        emit_errorf(e, ann->loc, "invalid type annotation: %s", err ? err : "?");
        free(err);
        return NULL;
    }
    switch (t->kind) {
        case SXLT_I8: case SXLT_I16: case SXLT_I32: case SXLT_I64:
        case SXLT_U8: case SXLT_U16: case SXLT_U32: case SXLT_U64:
        case SXLT_F32: case SXLT_F64: case SXLT_BOOL: case SXLT_NONE:
        case SXLT_STRING:
            return t;
        case SXLT_LIST:
            if (t->u.list.elem && kind_is_scalar(t->u.list.elem->kind)) {
                e->list_used[t->u.list.elem->kind] = true;
                return t;
            }
            emit_errorf(e, ann->loc,
                "native mode: List elements must be a lowered type "
                "(List[List[...]] / List[Dict[...]] not lowered yet)");
            return NULL;
        case SXLT_DICT:
            if (t->u.dict.key && t->u.dict.val &&
                kind_is_scalar(t->u.dict.key->kind) &&
                kind_is_scalar(t->u.dict.val->kind)) {
                dict_mark(e, t->u.dict.key->kind, t->u.dict.val->kind);
                return t;
            }
            emit_errorf(e, ann->loc,
                "native mode: Dict key and value must be lowered types "
                "(Dict[List[...], ...] not lowered yet)");
            return NULL;
        default:
            emit_errorf(e, ann->loc,
                "native mode: this type is not lowered yet "
                "(scalars, List[scalar] and Dict[K, V] are supported)");
            return NULL;
    }
}


static void scan_block(Emitter *e, const AstBlock *b);

static void scan_ann(Emitter *e, const AstNode *ann) {
    if (!ann) return;
    bool ok = false; char *err = NULL;
    SxlType *t = sxl_type_from_ast(&e->arena, ann, &ok, &err);
    free(err);
    if (!ok || !t) return;
    if (t->kind == SXLT_LIST && t->u.list.elem &&
        kind_is_scalar(t->u.list.elem->kind))
        e->list_used[t->u.list.elem->kind] = true;
    if (t->kind == SXLT_DICT && t->u.dict.key && t->u.dict.val &&
        kind_is_scalar(t->u.dict.key->kind) &&
        kind_is_scalar(t->u.dict.val->kind))
        dict_mark(e, t->u.dict.key->kind, t->u.dict.val->kind);
}

static void scan_stmt(Emitter *e, const AstNode *s) {
    if (!s) return;
    switch (s->kind) {
        case AST_ASSIGN:
            scan_ann(e, s->u.assign.annotation);
            return;
        case AST_FUNC:
            if (s->u.func.param_types)
                for (size_t i = 0; i < s->u.func.param_count; i++)
                    scan_ann(e, s->u.func.param_types[i]);
            scan_ann(e, s->u.func.return_type);
            scan_block(e, s->u.func.body);
            return;
        case AST_IF:
            for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
                AstNode *cl = s->u.if_stmt.clauses[c];
                if (cl && cl->u.ternary.then_branch)
                    scan_block(e, (const AstBlock *)cl->u.ternary.then_branch);
            }
            scan_block(e, s->u.if_stmt.else_branch);
            return;
        case AST_WHILE:
            scan_block(e, s->u.while_stmt.body);
            scan_block(e, s->u.while_stmt.else_branch);
            return;
        case AST_FOR:
            scan_block(e, s->u.for_stmt.body);
            scan_block(e, s->u.for_stmt.else_branch);
            return;
        case AST_BLOCK:
            scan_block(e, s->u.block.body);
            return;
        default:
            return;
    }
}

static void scan_block(Emitter *e, const AstBlock *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++)
        scan_stmt(e, b->items[i]);
}


static void emit_list_helpers(Emitter *e, SxlTypeKind k) {
    const char *sfx = kind_suffix(k);
    if (!sfx) return;
    SxlType scal;
    memset(&scal, 0, sizeof(scal));
    scal.kind = k;
    const char *ct = c_type_of(&scal);
    fprintf(e->out,
        "/* ---- List[%s] support ---- */\n"
        "/* Helper functions are marked unused so a program that uses only\n"
        " * some of them still compiles warning-free; the compiler drops the\n"
        " * rest and the linker never sees them. */\n"
        "typedef struct { %s *data; sxl_i64 len; sxl_i64 cap; } sxl_list_%s;\n"
        "\n"
        "static SXL_MAYBE_UNUSED sxl_list_%s *sxl_list_%s_new(void) {\n"
        "    sxl_list_%s *l = (sxl_list_%s *)malloc(sizeof(sxl_list_%s));\n"
        "    if (!l) { fprintf(stderr, \"SXL runtime: out of memory\\n\"); abort(); }\n"
        "    l->data = NULL; l->len = 0; l->cap = 0;\n"
        "    return l;\n"
        "}\n"
        "static SXL_MAYBE_UNUSED void sxl_list_%s_push(sxl_list_%s *l, %s v) {\n"
        "    if (l->len >= l->cap) {\n"
        "        sxl_i64 nc = l->cap ? l->cap * 2 : 8;\n"
        "        %s *nd = (%s *)realloc(l->data, (size_t)nc * sizeof(%s));\n"
        "        if (!nd) { fprintf(stderr, \"SXL runtime: out of memory\\n\"); abort(); }\n"
        "        l->data = nd; l->cap = nc;\n"
        "    }\n"
        "    l->data[l->len++] = v;\n"
        "}\n"
        "static SXL_MAYBE_UNUSED void sxl_list_%s_bounds(const sxl_list_%s *l, sxl_i64 i) {\n"
        "    if (i < 0 || i >= l->len) {\n"
        "        fprintf(stderr, \"SXL runtime: list index %%lld out of bounds (length %%lld)\\n\",\n"
        "                (long long)i, (long long)l->len);\n"
        "        abort();\n"
        "    }\n"
        "}\n"
        "static SXL_MAYBE_UNUSED %s sxl_list_%s_get(const sxl_list_%s *l, sxl_i64 i) {\n"
        "    if (i < 0) i += l->len;  /* Python-style negative index */\n"
        "    sxl_list_%s_bounds(l, i);\n"
        "    return l->data[i];\n"
        "}\n"
        "static SXL_MAYBE_UNUSED void sxl_list_%s_set(sxl_list_%s *l, sxl_i64 i, %s v) {\n"
        "    if (i < 0) i += l->len;\n"
        "    sxl_list_%s_bounds(l, i);\n"
        "    l->data[i] = v;\n"
        "}\n"
        "static SXL_MAYBE_UNUSED sxl_i64 sxl_list_%s_len(const sxl_list_%s *l) { return l->len; }\n"
        "\n",
        sfx, ct, sfx,
        sfx, sfx, sfx, sfx, sfx,
        sfx, sfx, ct,
        ct, ct, ct,
        sfx, sfx,
        ct, sfx, sfx, sfx,
        sfx, sfx, ct, sfx,
        sfx, sfx);
    const char *cmp = (k == SXLT_STRING) ? "strcmp(l->data[i], v) == 0"
                                         : "l->data[i] == v";
    fprintf(e->out,
        "static SXL_MAYBE_UNUSED sxl_bool sxl_list_%s_contains(const sxl_list_%s *l, %s v) {\n"
        "    for (sxl_i64 i = 0; i < l->len; i++)\n"
        "        if (%s) return 1;\n"
        "    return 0;\n"
        "}\n"
        "\n", sfx, sfx, ct, cmp);
}


static void dict_key_hash_body(SxlTypeKind k, FILE *out) {
    switch (k) {
        case SXLT_STRING:
            fputs(
            "    sxl_u64 h = 1469598103934665603ULL;  /* FNV-1a */\n"
            "    for (const char *p = k; *p; p++) {\n"
            "        h ^= (sxl_u64)(sxl_u8)*p;\n"
            "        h *= 1099511628211ULL;\n"
            "    }\n", out);
            return;
        case SXLT_F32: case SXLT_F64:
            fputs(
            "    sxl_f64 b = (sxl_f64)k;\n"
            "    sxl_u64 h; memcpy(&h, &b, sizeof h);\n"
            "    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;\n"
            "    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL; h ^= h >> 33;\n", out);
            return;
        default:
            fputs(
            "    sxl_u64 h = (sxl_u64)(sxl_i64)k;\n"
            "    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;\n"
            "    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL; h ^= h >> 33;\n", out);
            return;
    }
}

static void emit_dict_helpers(Emitter *e, SxlTypeKind kk, SxlTypeKind vk) {
    const char *ks = kind_suffix(kk), *vs = kind_suffix(vk);
    if (!ks || !vs) return;
    SxlType kt; memset(&kt, 0, sizeof(kt)); kt.kind = kk;
    SxlType vt; memset(&vt, 0, sizeof(vt)); vt.kind = vk;
    const char *ktc = c_type_of(&kt), *vtc = c_type_of(&vt);
    char dn[64];
    snprintf(dn, sizeof(dn), "sxl_dict_%s_%s", ks, vs);
    char en[64];
    snprintf(en, sizeof(en), "sxl_dent_%s_%s", ks, vs);
    FILE *o = e->out;

    fprintf(o, "/* ---- Dict[%s, %s] support: insertion-ordered hash table ---- */\n"
               "/* CPython-style compact layout: entries appended in insertion order\n"
               " * (so `for k in d` iterates like Python); a power-of-two index table\n"
               " * maps hash slots to entry indices (0 = empty, else entry index + 1).\n"
               " * get() aborts on a missing key - the native equivalent of KeyError. */\n"
               "typedef struct { %s key; %s val; } %s;\n"
               "typedef struct {\n"
               "    %s *ents;     /* entries in insertion order */\n"
               "    sxl_i64 *idx; /* slot -> entry index + 1; 0 = empty */\n"
               "    sxl_i64 len; sxl_i64 ec; sxl_i64 ic;\n"
               "} %s;\n"
               "\n", ks, vs, ktc, vtc, en, en, dn);
    fprintf(o, "static SXL_MAYBE_UNUSED sxl_u64 %s_hkey(%s k) {\n", dn, ktc);
    dict_key_hash_body(kk, o);
    fputs("    return h;\n}\n", o);
    fprintf(o, "static SXL_MAYBE_UNUSED sxl_bool %s_keq(%s a, %s b) {\n",
            dn, ktc, ktc);
    fputs(kk == SXLT_STRING ? "    return strcmp(a, b) == 0;\n}\n"
                            : "    return a == b;\n}\n", o);
    fprintf(o,
        "static SXL_MAYBE_UNUSED void %s_reindex(%s *d) {\n"
        "    sxl_i64 nic = d->ic ? d->ic * 2 : 16;\n"
        "    while ((d->len + 1) * 10 >= nic * 7) nic *= 2;\n"
        "    free(d->idx);\n"
        "    d->idx = (sxl_i64 *)calloc((size_t)nic, sizeof(sxl_i64));\n"
        "    if (!d->idx) { fprintf(stderr, \"SXL runtime: out of memory\\n\"); abort(); }\n"
        "    d->ic = nic;\n"
        "    for (sxl_i64 i = 0; i < d->len; i++) {\n"
        "        sxl_i64 slot = (sxl_i64)(%s_hkey(d->ents[i].key) & (sxl_u64)(nic - 1));\n"
        "        while (d->idx[slot]) slot = (slot + 1) & (nic - 1);\n"
        "        d->idx[slot] = i + 1;\n"
        "    }\n"
        "}\n", dn, dn, dn);
    fprintf(o,
        "static SXL_MAYBE_UNUSED %s *%s_new(void) {\n"
        "    %s *d = (%s *)malloc(sizeof(%s));\n"
        "    if (!d) { fprintf(stderr, \"SXL runtime: out of memory\\n\"); abort(); }\n"
        "    d->ents = NULL; d->idx = NULL; d->len = 0; d->ec = 0; d->ic = 0;\n"
        "    return d;\n"
        "}\n", dn, dn, dn, dn, dn);
    fprintf(o,
        "static SXL_MAYBE_UNUSED void %s_put(%s *d, %s k, %s v) {\n"
        "    if (d->ic == 0 || (d->len + 1) * 10 >= d->ic * 7)\n"
        "        %s_reindex(d);\n"
        "    sxl_i64 slot = (sxl_i64)(%s_hkey(k) & (sxl_u64)(d->ic - 1));\n"
        "    while (d->idx[slot]) {\n"
        "        sxl_i64 ei = d->idx[slot] - 1;\n"
        "        if (%s_keq(d->ents[ei].key, k)) { d->ents[ei].val = v; return; }\n"
        "        slot = (slot + 1) & (d->ic - 1);\n"
        "    }\n"
        "    if (d->len >= d->ec) {\n"
        "        d->ec = d->ec ? d->ec * 2 : 8;\n"
        "        d->ents = (%s *)realloc(d->ents, (size_t)d->ec * sizeof(%s));\n"
        "        if (!d->ents) { fprintf(stderr, \"SXL runtime: out of memory\\n\"); abort(); }\n"
        "    }\n"
        "    d->ents[d->len].key = k;\n"
        "    d->ents[d->len].val = v;\n"
        "    d->idx[slot] = d->len + 1;\n"
        "    d->len++;\n"
        "}\n", dn, dn, ktc, vtc, dn, dn, dn, en, en);
    fprintf(o,
        "static SXL_MAYBE_UNUSED %s %s_get(const %s *d, %s k) {\n"
        "    if (d->ic) {\n"
        "        sxl_i64 slot = (sxl_i64)(%s_hkey(k) & (sxl_u64)(d->ic - 1));\n"
        "        while (d->idx[slot]) {\n"
        "            sxl_i64 ei = d->idx[slot] - 1;\n"
        "            if (%s_keq(d->ents[ei].key, k)) return d->ents[ei].val;\n"
        "            slot = (slot + 1) & (d->ic - 1);\n"
        "        }\n"
        "    }\n"
        "    fprintf(stderr, \"SXL runtime: dict key not found\\n\");\n"
        "    abort();\n"
        "}\n", vtc, dn, dn, ktc, dn, dn);
    fprintf(o,
        "static SXL_MAYBE_UNUSED sxl_bool %s_contains(const %s *d, %s k) {\n"
        "    if (!d->ic) return 0;\n"
        "    sxl_i64 slot = (sxl_i64)(%s_hkey(k) & (sxl_u64)(d->ic - 1));\n"
        "    while (d->idx[slot]) {\n"
        "        sxl_i64 ei = d->idx[slot] - 1;\n"
        "        if (%s_keq(d->ents[ei].key, k)) return 1;\n"
        "        slot = (slot + 1) & (d->ic - 1);\n"
        "    }\n"
        "    return 0;\n"
        "}\n", dn, dn, ktc, dn, dn);
    fprintf(o, "static SXL_MAYBE_UNUSED sxl_i64 %s_len(const %s *d) { return d->len; }\n\n",
            dn, dn);
}


static void emit_expr(Emitter *e, const AstNode *n);
static void emit_stmt(Emitter *e, const AstNode *s);
static void emit_block(Emitter *e, const AstBlock *b);


static void emit_binop(Emitter *e, const AstNode *n) {
    const char *op = NULL;
    switch (n->u.binop.op) {
        case BIN_ADD: op = "+"; break;
        case BIN_SUB: op = "-"; break;
        case BIN_MUL: op = "*"; break;
        case BIN_DIV: op = "/"; break;
        case BIN_FLOORDIV: op = "/"; break;
        case BIN_MOD: op = "%"; break;
        case BIN_POW: {
            fputs("sxl_pow(", e->out);
            emit_expr(e, n->u.binop.lhs);
            fputs(", ", e->out);
            emit_expr(e, n->u.binop.rhs);
            fputs(")", e->out);
            return;
        }
        case BIN_AND: op = "&"; break;
        case BIN_OR:  op = "|"; break;
        case BIN_XOR: op = "^"; break;
        case BIN_SHL: op = "<<"; break;
        case BIN_SHR: op = ">>"; break;
    }
    fputc('(', e->out);
    emit_expr(e, n->u.binop.lhs);
    fprintf(e->out, " %s ", op);
    emit_expr(e, n->u.binop.rhs);
    fputc(')', e->out);
}

static void emit_compare(Emitter *e, const AstNode *n);

static const SxlType *sym_list_of(Emitter *e, const AstNode *n);
static const SxlType *sym_dict_of(Emitter *e, const AstNode *n);
static const SxlType *container_elem_type(const SxlType *t);

static void emit_compare(Emitter *e, const AstNode *n) {
    const char *op = NULL;
    switch (n->u.compare.op) {
        case CMP_EQ: op = "=="; break;
        case CMP_NE: op = "!="; break;
        case CMP_LT: op = "<"; break;
        case CMP_GT: op = ">"; break;
        case CMP_LE: op = "<="; break;
        case CMP_GE: op = ">="; break;
        case CMP_IN: case CMP_NOTIN: {
            const SxlType *lt = sym_list_of(e, n->u.compare.rhs);
            const SxlType *dt = lt ? NULL : sym_dict_of(e, n->u.compare.rhs);
            if (!lt && !dt) {
                emit_error(e, n->loc,
                    "native mode: 'in' works on annotated lists and dicts");
                fputs("/*in?*/0", e->out);
                return;
            }
            const SxlType *kt = lt ? lt->u.list.elem : dt->u.dict.key;
            if (n->u.compare.op == CMP_NOTIN) fputs("(!", e->out);
            if (lt)
                fprintf(e->out, "sxl_list_%s_contains(",
                        kind_suffix(lt->u.list.elem->kind));
            else
                fprintf(e->out, "sxl_dict_%s_%s_contains(",
                        kind_suffix(dt->u.dict.key->kind),
                        kind_suffix(dt->u.dict.val->kind));
            emit_expr(e, n->u.compare.rhs);
            fputs(", (", e->out);
            fputs(c_type_of(kt), e->out);
            fputs(")(", e->out);
            emit_expr(e, n->u.compare.lhs);
            fputs("))", e->out);
            if (n->u.compare.op == CMP_NOTIN) fputc(')', e->out);
            return;
        }
        case CMP_IS: case CMP_ISNOT:
            emit_error(e, n->loc, "native mode: 'is' not supported yet");
            fputs("/*unsupported*/0", e->out);
            return;
    }
    fputc('(', e->out);
    emit_expr(e, n->u.compare.lhs);
    fprintf(e->out, " %s ", op);
    emit_expr(e, n->u.compare.rhs);
    fputc(')', e->out);
}

static void emit_logical(Emitter *e, const AstNode *n) {
    fputc('(', e->out);
    emit_expr(e, n->u.logical.lhs);
    fputs(n->u.logical.is_or ? " || " : " && ", e->out);
    emit_expr(e, n->u.logical.rhs);
    fputc(')', e->out);
}

static void emit_unary(Emitter *e, const AstNode *n) {
    const char *op = NULL;
    switch (n->u.unary.op) {
        case UN_NEG:    op = "-"; break;
        case UN_POS:    op = "+"; break;
        case UN_NOT:    op = "!"; break;
        case UN_BITNOT: op = "~"; break;
    }
    fputc('(', e->out);
    fputs(op, e->out);
    emit_expr(e, n->u.unary.operand);
    fputc(')', e->out);
}

static const SxlType *sym_list_of(Emitter *e, const AstNode *n);
static const SxlType *sym_dict_of(Emitter *e, const AstNode *n);
static const SxlType *container_elem_type(const SxlType *t);

static bool expr_is_float(const AstNode *n) {
    if (!n) return false;
    switch (n->kind) {
        case AST_FLOAT: return true;
        case AST_NAME: return false;
        case AST_BINOP:
            if (n->u.binop.op == BIN_POW) return true;
            return expr_is_float(n->u.binop.lhs) || expr_is_float(n->u.binop.rhs);
        case AST_UNARY:
            return expr_is_float(n->u.unary.operand);
        case AST_TERNARY:
            return expr_is_float(n->u.ternary.then_branch) ||
                   expr_is_float(n->u.ternary.else_branch);
        default: return false;
    }
}

static bool expr_is_float_typed(Emitter *e, const AstNode *n) {
    if (!n) return false;
    if (n->kind == AST_NAME) {
        const SxlType *t = sym_lookup(e, n->u.name.name, n->u.name.len);
        return t && (t->kind == SXLT_F32 || t->kind == SXLT_F64);
    }
    if (n->kind == AST_CALL && n->u.call.callee && n->u.call.callee->kind == AST_NAME) {
        const SxlType *rt = func_ret_lookup(e,
            n->u.call.callee->u.name.name, n->u.call.callee->u.name.len);
        return rt && (rt->kind == SXLT_F32 || rt->kind == SXLT_F64);
    }
    if (n->kind == AST_INDEX) {
        const SxlType *ct = sym_list_of(e, n->u.index.obj);
        if (!ct) ct = sym_dict_of(e, n->u.index.obj);
        const SxlType *el = ct ? container_elem_type(ct) : NULL;
        return el && (el->kind == SXLT_F32 || el->kind == SXLT_F64);
    }
    if (n->kind == AST_BINOP) {
        if (n->u.binop.op == BIN_POW) return true;
        return expr_is_float_typed(e, n->u.binop.lhs) ||
               expr_is_float_typed(e, n->u.binop.rhs);
    }
    if (n->kind == AST_UNARY)  return expr_is_float_typed(e, n->u.unary.operand);
    if (n->kind == AST_TERNARY)
        return expr_is_float_typed(e, n->u.ternary.then_branch) ||
               expr_is_float_typed(e, n->u.ternary.else_branch);
    return expr_is_float(n);
}

static bool expr_is_bool_typed(Emitter *e, const AstNode *n) {
    if (!n) return false;
    if (n->kind == AST_BOOL) return true;
    if (n->kind == AST_NAME) {
        const SxlType *t = sym_lookup(e, n->u.name.name, n->u.name.len);
        return t && t->kind == SXLT_BOOL;
    }
    if (n->kind == AST_INDEX) {
        const SxlType *ct = sym_list_of(e, n->u.index.obj);
        if (!ct) ct = sym_dict_of(e, n->u.index.obj);
        const SxlType *el = ct ? container_elem_type(ct) : NULL;
        return el && el->kind == SXLT_BOOL;
    }
    if (n->kind == AST_COMPARE || n->kind == AST_LOGICAL) return true;
    if (n->kind == AST_UNARY && n->u.unary.op == UN_NOT) return true;
    return false;
}

static bool expr_is_string_typed(Emitter *e, const AstNode *n) {
    if (!n) return false;
    if (n->kind == AST_STRING) return true;
    if (n->kind == AST_NAME) {
        const SxlType *t = sym_lookup(e, n->u.name.name, n->u.name.len);
        return t && t->kind == SXLT_STRING;
    }
    if (n->kind == AST_INDEX) {
        const SxlType *ct = sym_list_of(e, n->u.index.obj);
        if (!ct) ct = sym_dict_of(e, n->u.index.obj);
        const SxlType *el = ct ? container_elem_type(ct) : NULL;
        return el && el->kind == SXLT_STRING;
    }
    return false;
}

static const SxlType *sym_list_of(Emitter *e, const AstNode *n) {
    if (!n || n->kind != AST_NAME) return NULL;
    const SxlType *t = sym_lookup(e, n->u.name.name, n->u.name.len);
    return (t && t->kind == SXLT_LIST && t->u.list.elem &&
            kind_is_scalar(t->u.list.elem->kind)) ? t : NULL;
}

static const SxlType *sym_dict_of(Emitter *e, const AstNode *n) {
    if (!n || n->kind != AST_NAME) return NULL;
    const SxlType *t = sym_lookup(e, n->u.name.name, n->u.name.len);
    return (t && t->kind == SXLT_DICT && t->u.dict.key && t->u.dict.val &&
            kind_is_scalar(t->u.dict.key->kind) &&
            kind_is_scalar(t->u.dict.val->kind)) ? t : NULL;
}

static const SxlType *container_elem_type(const SxlType *t) {
    if (t->kind == SXLT_LIST) return t->u.list.elem;
    if (t->kind == SXLT_DICT) return t->u.dict.val;
    return NULL;
}

static void emit_call(Emitter *e, const AstNode *n) {
    if (n->u.call.callee && n->u.call.callee->kind == AST_NAME) {
        const char *nm = n->u.call.callee->u.name.name;
        size_t nl = n->u.call.callee->u.name.len;
        if (nl == 3 && memcmp(nm, "len", 3) == 0 && n->u.call.arg_count == 1) {
            const AstNode *a = n->u.call.args[0];
            const SxlType *lt = sym_list_of(e, a);
            if (lt) {
                fprintf(e->out, "sxl_list_%s_len(",
                        kind_suffix(lt->u.list.elem->kind));
                emit_expr(e, a);
                fputs(")", e->out);
                return;
            }
            const SxlType *dt = sym_dict_of(e, a);
            if (dt) {
                fprintf(e->out, "sxl_dict_%s_%s_len(",
                        kind_suffix(dt->u.dict.key->kind),
                        kind_suffix(dt->u.dict.val->kind));
                emit_expr(e, a);
                fputs(")", e->out);
                return;
            }
            if (a && a->kind == AST_NAME) {
                const SxlType *st = sym_lookup(e, a->u.name.name, a->u.name.len);
                if (st && st->kind == SXLT_STRING) {
                    fputs("((sxl_i64)strlen(", e->out);
                    emit_expr(e, a);
                    fputs("))", e->out);
                    return;
                }
            }
            emit_error(e, n->loc,
                "native mode: len() needs an annotated list, dict or string");
            fputs("/*len?*/0", e->out);
            return;
        }
        if (nl == 5 && memcmp(nm, "print", 5) == 0) {
            for (size_t i = 0; i < n->u.call.arg_count; i++) {
                if (sym_list_of(e, n->u.call.args[i])) {
                    emit_error(e, n->loc,
                        "native mode: printing a whole list is not supported yet; "
                        "print elements individually");
                }
                if (sym_dict_of(e, n->u.call.args[i])) {
                    emit_error(e, n->loc,
                        "native mode: printing a whole dict is not supported yet; "
                        "print keys or values individually");
                }
            }
            fputs("(", e->out);
            for (size_t i = 0; i < n->u.call.arg_count; i++) {
                const AstNode *a = n->u.call.args[i];
                if (i) fputs(", fputc(' ', stdout), ", e->out);
                if (expr_is_string_typed(e, a)) {
                    fputs("printf(\"%s\", ", e->out);
                    emit_expr(e, a);
                    fputs(")", e->out);
                } else if (expr_is_bool_typed(e, a)) {
                    fputs("printf(\"%s\", ((", e->out);
                    emit_expr(e, a);
                    fputs(") ? \"True\" : \"False\"))", e->out);
                } else if (expr_is_float_typed(e, a)) {
                    fputs("sxl_print_float((double)(", e->out);
                    emit_expr(e, a);
                    fputs("))", e->out);
                } else {
                    fputs("printf(\"%lld\", (long long)(", e->out);
                    emit_expr(e, a);
                    fputs("))", e->out);
                }
            }
            fputs(", fputc('\\n', stdout))", e->out);
            return;
        }
    }
    if (n->u.call.callee && n->u.call.callee->kind == AST_ATTR) {
        const AstNode *attr = n->u.call.callee;
        bool is_append = attr->u.attr.attr_len == 6 &&
                         memcmp(attr->u.attr.attr, "append", 6) == 0;
        bool is_push = attr->u.attr.attr_len == 4 &&
                       memcmp(attr->u.attr.attr, "push", 4) == 0;
        if ((is_append || is_push) && n->u.call.arg_count == 1) {
            const SxlType *lt = sym_list_of(e, attr->u.attr.obj);
            if (lt) {
                fprintf(e->out, "sxl_list_%s_push(",
                        kind_suffix(lt->u.list.elem->kind));
                emit_expr(e, attr->u.attr.obj);
                fputs(", (", e->out);
                fputs(c_type_of(lt->u.list.elem), e->out);
                fputs(")(", e->out);
                emit_expr(e, n->u.call.args[0]);
                fputs("))", e->out);
                return;
            }
            if (attr->u.attr.obj && attr->u.attr.obj->kind == AST_NAME) {
                emit_errorf(e, n->loc,
                    "native mode: .%s() needs an annotated List[scalar] receiver",
                    is_append ? "append" : "push");
            }
        }
    }
    emit_expr(e, n->u.call.callee);
    fputc('(', e->out);
    for (size_t i = 0; i < n->u.call.arg_count; i++) {
        if (i) fputs(", ", e->out);
        emit_expr(e, n->u.call.args[i]);
    }
    fputc(')', e->out);
}

static void emit_expr(Emitter *e, const AstNode *n) {
    if (!n) { fputs("/*null*/", e->out); return; }
    switch (n->kind) {
        case AST_INT:
            fprintf(e->out, "%lldLL", (long long)n->u.integer.v);
            return;
        case AST_FLOAT:
            fprintf(e->out, "%.17g", n->u.floating.v);
            return;
        case AST_STRING: {
            fputc('"', e->out);
            for (size_t i = 0; i < n->u.string.len; i++) {
                char c = n->u.string.v[i];
                if (c == '"' || c == '\\') { fputc('\\', e->out); fputc(c, e->out); }
                else if (c == '\n') fputs("\\n", e->out);
                else if (c == '\t') fputs("\\t", e->out);
                else if ((unsigned char)c < 32) fprintf(e->out, "\\x%02x", (unsigned char)c);
                else fputc(c, e->out);
            }
            fputc('"', e->out);
            return;
        }
        case AST_BOOL:
            fputs(n->u.boolean.v ? "1" : "0", e->out);
            return;
        case AST_NONE:
            fputs("/*none*/", e->out);
            return;
        case AST_NAME:
            fwrite(n->u.name.name, 1, n->u.name.len, e->out);
            return;
        case AST_BINOP:   emit_binop(e, n); return;
        case AST_COMPARE: emit_compare(e, n); return;
        case AST_LOGICAL: emit_logical(e, n); return;
        case AST_UNARY:   emit_unary(e, n); return;
        case AST_TERNARY:
            fputc('(', e->out);
            emit_expr(e, n->u.ternary.cond);
            fputs(" ? ", e->out);
            emit_expr(e, n->u.ternary.then_branch);
            fputs(" : ", e->out);
            emit_expr(e, n->u.ternary.else_branch);
            fputc(')', e->out);
            return;
        case AST_CALL: emit_call(e, n); return;
        case AST_ASSIGN:
            fputc('(', e->out);
            emit_expr(e, n->u.assign.target);
            fputs(" = ", e->out);
            emit_expr(e, n->u.assign.value);
            fputc(')', e->out);
            return;
        case AST_INDEX: {
            const SxlType *lt = sym_list_of(e, n->u.index.obj);
            if (lt) {
                fprintf(e->out, "sxl_list_%s_get(",
                        kind_suffix(lt->u.list.elem->kind));
                emit_expr(e, n->u.index.obj);
                fputs(", ", e->out);
                emit_expr(e, n->u.index.index);
                fputs(")", e->out);
                return;
            }
            const SxlType *dt = sym_dict_of(e, n->u.index.obj);
            if (dt) {
                fprintf(e->out, "sxl_dict_%s_%s_get(",
                        kind_suffix(dt->u.dict.key->kind),
                        kind_suffix(dt->u.dict.val->kind));
                emit_expr(e, n->u.index.obj);
                fputs(", (", e->out);
                fputs(c_type_of(dt->u.dict.key), e->out);
                fputs(")(", e->out);
                emit_expr(e, n->u.index.index);
                fputs("))", e->out);
                return;
            }
            emit_error(e, n->loc,
                "native mode: indexing needs an annotated List[scalar] or Dict[K, V]");
            fputs("/*index?*/0", e->out);
            return;
        }
        default:
            emit_errorf(e, n->loc,
                "native mode: expression kind %d not supported yet", n->kind);
            fputs("/*unsupported expr*/0", e->out);
            return;
    }
}


static void emit_assign(Emitter *e, const AstNode *s) {
    const AstNode *target = s->u.assign.target;
    const AstNode *value  = s->u.assign.value;
    const AstNode *ann    = s->u.assign.annotation;

    if (ann && target && target->kind == AST_NAME) {
        SxlType *t = resolve_type(e, ann);
        if (!t) return;
        sym_bind(e, target->u.name.name, target->u.name.len, t);
        putind(e);
        if (t->kind == SXLT_LIST) {
            const char *sfx = kind_suffix(t->u.list.elem->kind);
            char tb[64];
            fputs(c_type_buf(t, tb, sizeof tb), e->out);
            fprintf(e->out, " %.*s = ", (int)target->u.name.len, target->u.name.name);
            if (value && value->kind == AST_LIST) {
                fprintf(e->out, "sxl_list_%s_new();", sfx);
                nl(e);
                for (size_t i = 0; i < value->u.list.count; i++) {
                    putind(e);
                    fprintf(e->out, "sxl_list_%s_push(%.*s, (%s)(",
                            sfx, (int)target->u.name.len, target->u.name.name,
                            c_type_of(t->u.list.elem));
                    emit_expr(e, value->u.list.items[i]);
                    fputs("));", e->out);
                    nl(e);
                }
                return;
            }
            if (value && value->kind == AST_NAME) {
                emit_expr(e, value);
                fputs(";", e->out);
                nl(e);
                return;
            }
            if (value && value->kind == AST_CALL &&
                value->u.call.callee && value->u.call.callee->kind == AST_NAME) {
                const SxlType *rt = func_ret_lookup(e,
                    value->u.call.callee->u.name.name,
                    value->u.call.callee->u.name.len);
                if (rt && rt->kind == SXLT_LIST && rt->u.list.elem &&
                    t->u.list.elem &&
                    rt->u.list.elem->kind == t->u.list.elem->kind) {
                    emit_call(e, value);
                    fputs(";", e->out);
                    nl(e);
                    return;
                }
            }
            emit_error(e, s->loc,
                "native mode: a List binding needs a list literal, another "
                "list variable, or a call to a function returning List[T]");
            fputs("/*list?*/", e->out);
            fputs("0;", e->out);
            nl(e);
            return;
        }
        if (t->kind == SXLT_DICT) {
            char tb[64];
            fputs(c_type_buf(t, tb, sizeof tb), e->out);
            fprintf(e->out, " %.*s = ", (int)target->u.name.len, target->u.name.name);
            if (value && value->kind == AST_DICT) {
                fprintf(e->out, "sxl_dict_%s_%s_new();",
                        kind_suffix(t->u.dict.key->kind),
                        kind_suffix(t->u.dict.val->kind));
                nl(e);
                for (size_t i = 0; i < value->u.dict.key_count; i++) {
                    putind(e);
                    fprintf(e->out, "sxl_dict_%s_%s_put(%.*s, (%s)(",
                            kind_suffix(t->u.dict.key->kind),
                            kind_suffix(t->u.dict.val->kind),
                            (int)target->u.name.len, target->u.name.name,
                            c_type_of(t->u.dict.key));
                    emit_expr(e, value->u.dict.keys[i]);
                    fputs("), (", e->out);
                    fputs(c_type_of(t->u.dict.val), e->out);
                    fputs(")(", e->out);
                    emit_expr(e, value->u.dict.vals[i]);
                    fputs("));", e->out);
                    nl(e);
                }
                return;
            }
            if (value && value->kind == AST_NAME) {
                emit_expr(e, value);
                fputs(";", e->out);
                nl(e);
                return;
            }
            if (value && value->kind == AST_CALL &&
                value->u.call.callee && value->u.call.callee->kind == AST_NAME) {
                const SxlType *rt = func_ret_lookup(e,
                    value->u.call.callee->u.name.name,
                    value->u.call.callee->u.name.len);
                if (rt && rt->kind == SXLT_DICT && rt->u.dict.key &&
                    rt->u.dict.val && t->u.dict.key && t->u.dict.val &&
                    rt->u.dict.key->kind == t->u.dict.key->kind &&
                    rt->u.dict.val->kind == t->u.dict.val->kind) {
                    emit_call(e, value);
                    fputs(";", e->out);
                    nl(e);
                    return;
                }
            }
            emit_error(e, s->loc,
                "native mode: a Dict binding needs a dict literal, another "
                "dict variable, or a call to a function returning Dict[K, V]");
            fputs("/*dict?*/", e->out);
            fputs("0;", e->out);
            nl(e);
            return;
        }
        fputs(c_type_of(t), e->out);
        fprintf(e->out, " %.*s = ", (int)target->u.name.len, target->u.name.name);
        emit_expr(e, value);
        fputs(";", e->out);
        nl(e);
        return;
    }

    if (target && target->kind == AST_INDEX) {
        const SxlType *lt = sym_list_of(e, target->u.index.obj);
        if (lt) {
            putind(e);
            fprintf(e->out, "sxl_list_%s_set(", kind_suffix(lt->u.list.elem->kind));
            emit_expr(e, target->u.index.obj);
            fputs(", ", e->out);
            emit_expr(e, target->u.index.index);
            fputs(", (", e->out);
            fputs(c_type_of(lt->u.list.elem), e->out);
            fputs(")(", e->out);
            emit_expr(e, value);
            fputs("));", e->out);
            nl(e);
            return;
        }
        const SxlType *dt = sym_dict_of(e, target->u.index.obj);
        if (dt) {
            putind(e);
            fprintf(e->out, "sxl_dict_%s_%s_put(",
                    kind_suffix(dt->u.dict.key->kind),
                    kind_suffix(dt->u.dict.val->kind));
            emit_expr(e, target->u.index.obj);
            fputs(", (", e->out);
            fputs(c_type_of(dt->u.dict.key), e->out);
            fputs(")(", e->out);
            emit_expr(e, target->u.index.index);
            fputs("), (", e->out);
            fputs(c_type_of(dt->u.dict.val), e->out);
            fputs(")(", e->out);
            emit_expr(e, value);
            fputs("));", e->out);
            nl(e);
            return;
        }
        emit_error(e, s->loc,
            "native mode: indexed assignment needs an annotated List[scalar] "
            "or Dict[K, V]");
        return;
    }

    putind(e);
    emit_expr(e, target);
    fputs(" = ", e->out);
    emit_expr(e, value);
    fputs(";", e->out);
    nl(e);
}

static void emit_augassign(Emitter *e, const AstNode *s) {
    const AstNode *target = s->u.augassign.target;

    if (target && target->kind == AST_INDEX) {
        const SxlType *lt = sym_list_of(e, target->u.index.obj);
        if (lt) {
            const char *binop = NULL;
            switch (s->u.augassign.op) {
                case BIN_ADD: binop = "+"; break;
                case BIN_SUB: binop = "-"; break;
                case BIN_MUL: binop = "*"; break;
                case BIN_DIV: binop = "/"; break;
                case BIN_MOD: binop = "%"; break;
                case BIN_AND: binop = "&"; break;
                case BIN_OR:  binop = "|"; break;
                case BIN_XOR: binop = "^"; break;
                case BIN_SHL: binop = "<<"; break;
                case BIN_SHR: binop = ">>"; break;
                default:
                    emit_error(e, s->loc,
                        "native mode: unsupported compound-assign operator on list element");
                    return;
            }
            putind(e);
            fprintf(e->out, "sxl_list_%s_set(", kind_suffix(lt->u.list.elem->kind));
            emit_expr(e, target->u.index.obj);
            fputs(", ", e->out);
            emit_expr(e, target->u.index.index);
            fputs(", (", e->out);
            fputs(c_type_of(lt->u.list.elem), e->out);
            fputs(")(", e->out);
            fprintf(e->out, "sxl_list_%s_get(", kind_suffix(lt->u.list.elem->kind));
            emit_expr(e, target->u.index.obj);
            fputs(", ", e->out);
            emit_expr(e, target->u.index.index);
            fputs(")", e->out);
            fprintf(e->out, " %s ", binop);
            fputs("(", e->out);
            emit_expr(e, s->u.augassign.value);
            fputs(")", e->out);
            fputs("));", e->out);
            nl(e);
            return;
        }
        const SxlType *dt = sym_dict_of(e, target->u.index.obj);
        if (dt) {
            const char *binop = NULL;
            switch (s->u.augassign.op) {
                case BIN_ADD: binop = "+"; break;
                case BIN_SUB: binop = "-"; break;
                case BIN_MUL: binop = "*"; break;
                case BIN_DIV: binop = "/"; break;
                case BIN_MOD: binop = "%"; break;
                case BIN_AND: binop = "&"; break;
                case BIN_OR:  binop = "|"; break;
                case BIN_XOR: binop = "^"; break;
                case BIN_SHL: binop = "<<"; break;
                case BIN_SHR: binop = ">>"; break;
                default:
                    emit_error(e, s->loc,
                        "native mode: unsupported compound-assign operator on dict value");
                    return;
            }
            putind(e);
            fprintf(e->out, "sxl_dict_%s_%s_put(",
                    kind_suffix(dt->u.dict.key->kind),
                    kind_suffix(dt->u.dict.val->kind));
            emit_expr(e, target->u.index.obj);
            fputs(", (", e->out);
            fputs(c_type_of(dt->u.dict.key), e->out);
            fputs(")(", e->out);
            emit_expr(e, target->u.index.index);
            fputs("), (", e->out);
            fputs(c_type_of(dt->u.dict.val), e->out);
            fputs(")(", e->out);
            fprintf(e->out, "sxl_dict_%s_%s_get(",
                    kind_suffix(dt->u.dict.key->kind),
                    kind_suffix(dt->u.dict.val->kind));
            emit_expr(e, target->u.index.obj);
            fputs(", (", e->out);
            fputs(c_type_of(dt->u.dict.key), e->out);
            fputs(")(", e->out);
            emit_expr(e, target->u.index.index);
            fputs("))", e->out);
            fprintf(e->out, " %s ", binop);
            fputs("(", e->out);
            emit_expr(e, s->u.augassign.value);
            fputs(")", e->out);
            fputs("));", e->out);
            nl(e);
            return;
        }
        emit_error(e, s->loc,
            "native mode: compound assign on an index needs an annotated "
            "List[scalar] or Dict[K, V]");
        return;
    }

    const char *op = NULL;
    switch (s->u.augassign.op) {
        case BIN_ADD: op = "+="; break;
        case BIN_SUB: op = "-="; break;
        case BIN_MUL: op = "*="; break;
        case BIN_DIV: op = "/="; break;
        case BIN_MOD: op = "%="; break;
        case BIN_AND: op = "&="; break;
        case BIN_OR:  op = "|="; break;
        case BIN_XOR: op = "^="; break;
        case BIN_SHL: op = "<<="; break;
        case BIN_SHR: op = ">>="; break;
        default:
            emit_error(e, s->loc, "native mode: unsupported compound-assign operator");
            return;
    }
    putind(e);
    emit_expr(e, s->u.augassign.target);
    fprintf(e->out, " %s ", op);
    emit_expr(e, s->u.augassign.value);
    fputs(";", e->out);
    nl(e);
}

static void emit_if(Emitter *e, const AstNode *s) {
    for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
        AstNode *clause = s->u.if_stmt.clauses[c];
        if (!clause) continue;
        putind(e);
        fputs(c == 0 ? "if (" : "else if (", e->out);
        emit_expr(e, clause->u.ternary.cond);
        fputs(") {", e->out);
        nl(e);
        indent(e);
        if (clause->u.ternary.then_branch)
            emit_block(e, (const AstBlock *)clause->u.ternary.then_branch);
        dedent(e);
        putind(e);
        fputs("}", e->out);
        nl(e);
    }
    if (s->u.if_stmt.else_branch) {
        putind(e);
        fputs("else {", e->out);
        nl(e);
        indent(e);
        emit_block(e, s->u.if_stmt.else_branch);
        dedent(e);
        putind(e);
        fputs("}", e->out);
        nl(e);
    }
}

static void emit_while(Emitter *e, const AstNode *s) {
    putind(e);
    fputs("while (", e->out);
    emit_expr(e, s->u.while_stmt.cond);
    fputs(") {", e->out);
    nl(e);
    indent(e);
    emit_block(e, s->u.while_stmt.body);
    dedent(e);
    putind(e);
    fputs("}", e->out);
    nl(e);
}

static void emit_for(Emitter *e, const AstNode *s) {
    const AstNode *iter = s->u.for_stmt.iterable;
    const AstNode *tgt = s->u.for_stmt.target;
    if (!tgt || tgt->kind != AST_NAME) {
        emit_error(e, s->loc, "native mode: for-loop target must be a plain name");
        return;
    }
    bool is_range = iter && iter->kind == AST_CALL &&
        iter->u.call.callee && iter->u.call.callee->kind == AST_NAME &&
        iter->u.call.callee->u.name.len == 5 &&
        memcmp(iter->u.call.callee->u.name.name, "range", 5) == 0 &&
        iter->u.call.arg_count == 2;

    if (!is_range) {
        const SxlType *dt = sym_dict_of(e, iter);
        if (dt) {
            const char *ktc = c_type_of(dt->u.dict.key);
            char it[32];
            snprintf(it, sizeof(it), "sxl_it_%d", e->uniq++);
            putind(e);
            fprintf(e->out, "for (sxl_i64 %s = 0; %s < (", it, it);
            emit_expr(e, iter);
            fputs(")->len; ", e->out);
            fputs(it, e->out);
            fputs("++) {", e->out);
            nl(e);
            indent(e);
            putind(e);
            fputs(ktc, e->out);
            fputc(' ', e->out);
            fwrite(tgt->u.name.name, 1, tgt->u.name.len, e->out);
            fputs(" = (", e->out);
            fputs(ktc, e->out);
            fputs(")(", e->out);
            emit_expr(e, iter);
            fprintf(e->out, ")->ents[%s].key;", it);
            nl(e);
            emit_block(e, s->u.for_stmt.body);
            dedent(e);
            putind(e);
            fputs("}", e->out);
            nl(e);
            return;
        }
        const SxlType *lt = sym_list_of(e, iter);
        if (!lt) {
            emit_error(e, s->loc,
                "native mode: for-loops must iterate over range(start, stop), "
                "an annotated List[scalar] or a Dict[K, V] in this release");
            return;
        }
        char it[32];
        snprintf(it, sizeof(it), "sxl_it_%d", e->uniq++);
        putind(e);
        fprintf(e->out, "for (sxl_i64 %s = 0; %s < (", it, it);
        emit_expr(e, iter);
        fputs(")->len; ", e->out);
        fputs(it, e->out);
        fputs("++) {", e->out);
        nl(e);
        indent(e);
        putind(e);
        fputs(c_type_of(lt->u.list.elem), e->out);
        fputc(' ', e->out);
        fwrite(tgt->u.name.name, 1, tgt->u.name.len, e->out);
        fputs(" = (", e->out);
        fputs(c_type_of(lt->u.list.elem), e->out);
        fputs(")(", e->out);
        emit_expr(e, iter);
        fprintf(e->out, ")->data[%s];", it);
        nl(e);
        emit_block(e, s->u.for_stmt.body);
        dedent(e);
        putind(e);
        fputs("}", e->out);
        nl(e);
        return;
    }

    putind(e);
    fputs("for (sxl_i64 ", e->out);
    fwrite(tgt->u.name.name, 1, tgt->u.name.len, e->out);
    fputs(" = ", e->out);
    emit_expr(e, iter->u.call.args[0]);
    fputs("; ", e->out);
    fwrite(tgt->u.name.name, 1, tgt->u.name.len, e->out);
    fputs(" < ", e->out);
    emit_expr(e, iter->u.call.args[1]);
    fputs("; ", e->out);
    fwrite(tgt->u.name.name, 1, tgt->u.name.len, e->out);
    fputs("++) {", e->out);
    nl(e);
    indent(e);
    emit_block(e, s->u.for_stmt.body);
    dedent(e);
    putind(e);
    fputs("}", e->out);
    nl(e);
}

static void emit_return(Emitter *e, const AstNode *s) {
    if (!e->in_function) {
        emit_error(e, s->loc, "native mode: 'return' outside a function");
        return;
    }
    putind(e);
    if (s->u.ret.value) {
        fputs("return ", e->out);
        emit_expr(e, s->u.ret.value);
        fputs(";", e->out);
    } else {
        fputs("return;", e->out);
    }
    nl(e);
}

static void emit_stmt(Emitter *e, const AstNode *s) {
    if (!s) return;
    switch (s->kind) {
        case AST_ASSIGN:   emit_assign(e, s); return;
        case AST_AUGASSIGN: emit_augassign(e, s); return;
        case AST_IF:       emit_if(e, s); return;
        case AST_WHILE:    emit_while(e, s); return;
        case AST_FOR:      emit_for(e, s); return;
        case AST_RETURN:   emit_return(e, s); return;
        case AST_BREAK:
            putind(e); fputs("break;", e->out); nl(e); return;
        case AST_CONTINUE:
            putind(e); fputs("continue;", e->out); nl(e); return;
        case AST_PASS:
            putind(e); fputs("/*pass*/;", e->out); nl(e); return;
        case AST_EXPR_STMT: {
            const AstNode *expr = NULL;
            if (s->u.block.body && s->u.block.body->count > 0)
                expr = s->u.block.body->items[0];
            putind(e);
            emit_expr(e, expr);
            fputs(";", e->out);
            nl(e);
            return;
        }
        case AST_BLOCK:
            emit_block(e, s->u.block.body);
            return;
        case AST_FUNC:
            emit_error(e, s->loc, "native mode: nested function definitions not supported yet");
            return;
        default:
            emit_errorf(e, s->loc,
                "native mode: statement kind %d not supported yet", s->kind);
            return;
    }
}

static void emit_block(Emitter *e, const AstBlock *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++)
        emit_stmt(e, b->items[i]);
}


static void emit_func_decl(Emitter *e, const AstNode *fn) {
    SxlType *ret = fn->u.func.return_type ? resolve_type(e, fn->u.func.return_type)
                                          : sxl_type_new_scalar(&e->arena, SXLT_NONE);
    if (!ret) ret = sxl_type_new_scalar(&e->arena, SXLT_NONE);
    char retb[64];
    fputs(c_type_buf(ret, retb, sizeof retb), e->out);
    fputc(' ', e->out);
    fwrite(fn->u.func.name, 1, fn->u.func.name_len, e->out);
    fputc('(', e->out);
    if (fn->u.func.param_count == 0) {
        fputs("void", e->out);
    } else {
        for (size_t i = 0; i < fn->u.func.param_count; i++) {
            if (i) fputs(", ", e->out);
            const AstNode *ann = fn->u.func.param_types ? fn->u.func.param_types[i] : NULL;
            SxlType *pt = ann ? resolve_type(e, ann) : NULL;
            if (!pt) {
                emit_errorf(e, fn->loc,
                    "native mode: parameter '%s' needs a scalar or List[scalar] annotation",
                    fn->u.func.params[i]);
                pt = sxl_type_new_scalar(&e->arena, SXLT_I64);
            }
            char pb[64];
            fputs(c_type_buf(pt, pb, sizeof pb), e->out);
            fputc(' ', e->out);
            fputs(fn->u.func.params[i], e->out);
        }
    }
    fputc(')', e->out);
}

static void emit_func_body(Emitter *e, const AstNode *fn) {
    bool saved = e->in_function;
    e->in_function = true;
    size_t saved_sym_count = e->sym_count;
    for (size_t i = 0; i < fn->u.func.param_count; i++) {
        const AstNode *ann = fn->u.func.param_types ? fn->u.func.param_types[i] : NULL;
        if (ann) {
            bool ok = false; char *err = NULL;
            SxlType *pt = sxl_type_from_ast(&e->arena, ann, &ok, &err);
            if (ok) sym_bind(e, fn->u.func.params[i], strlen(fn->u.func.params[i]), pt);
            free(err);
        }
    }
    emit_func_decl(e, fn);
    fputs(" {", e->out);
    nl(e);
    indent(e);
    emit_block(e, fn->u.func.body);
    dedent(e);
    putind(e);
    fputs("}", e->out);
    nl(e);
    nl(e);
    e->in_function = saved;
    e->sym_count = saved_sym_count;
}


static void emit_preamble(Emitter *e, const char *src_file) {
    fprintf(e->out,
        "/* Generated by SXL %s native compiler (Phase 4 AOT).\n"
        " * Source: %s\n"
        " * This file is standalone C; compile with: cc -O2 -Wall -Wextra file.c -o prog\n"
        " * Do not edit by hand - regenerate with `sxl build`.\n"
        " */\n"
        "#include <stdio.h>\n"
        "#include <stdint.h>\n"
        "#include <stdlib.h>\n"
        "#include <string.h>\n"
        "#include <math.h>\n"
        "\n"
        "/* Fixed-width scalar types, mirroring SXL's sxl_iN / sxl_fN. */\n"
        "typedef int8_t   sxl_i8;\n"
        "typedef int16_t  sxl_i16;\n"
        "typedef int32_t  sxl_i32;\n"
        "typedef int64_t  sxl_i64;\n"
        "typedef uint8_t  sxl_u8;\n"
        "typedef uint16_t sxl_u16;\n"
        "typedef uint32_t sxl_u32;\n"
        "typedef uint64_t sxl_u64;\n"
        "typedef float    sxl_f32;\n"
        "typedef double   sxl_f64;\n"
        "typedef int      sxl_bool;\n"
        "\n"
        "/* Container helpers (lists/dicts) are marked unused so a program that\n"
        " * uses only some of them still compiles warning-free; the compiler\n"
        " * drops the rest and the linker never sees them. */\n"
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "#define SXL_MAYBE_UNUSED __attribute__((unused))\n"
        "#else\n"
        "#define SXL_MAYBE_UNUSED\n"
        "#endif\n"
        "\n"
        "/* Power helper for the ** operator. Works for both integer and float\n"
        " * operands; the result type follows C's usual arithmetic conversion.\n"
        " * Marked unused so the function does not warn when the program never\n"
        " * uses ** (the linker drops it). */\n"
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "__attribute__((unused))\n"
        "#endif\n"
        "static sxl_f64 sxl_pow_d(sxl_f64 b, sxl_f64 e) { return pow(b, e); }\n"
        "#define sxl_pow(b, e) sxl_pow_d((sxl_f64)(b), (sxl_f64)(e))\n"
        "\n"
        "/* Float printing that matches the SXL interpreter's formatting:\n"
        " * integer-valued floats get a trailing .0 (212.0, not 212), and\n"
        " * everything else uses %%g. This is what print() calls for f32/f64\n"
        " * arguments so native output is byte-identical to `sxl run`. */\n"
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "__attribute__((unused))\n"
        "#endif\n"
        "static void sxl_print_float(sxl_f64 f) {\n"
        "    if (f == (sxl_f64)(sxl_i64)f && fabs(f) < 1e16) {\n"
        "        printf(\"%%.1f\", (double)f);\n"
        "    } else {\n"
        "        printf(\"%%g\", (double)f);\n"
        "    }\n"
        "}\n"
        "\n",
        SXL_VERSION_STRING, src_file);
}


int sxl_c_emit_program(const AstBlock *program, const char *file,
                       FILE *out,
                       void (*errors)(const char *file, int line,
                                      const char *msg, void *ud),
                       void *ud) {
    Emitter e;
    e.out = out;
    e.src_file = file ? file : "<unknown>";
    e.on_error = errors;
    e.ud = ud;
    e.error_count = 0;
    e.indent = 0;
    e.in_function = false;
    e.syms = NULL;
    e.sym_count = 0;
    e.sym_cap = 0;
    e.funcs = NULL;
    e.func_count = 0;
    e.func_cap = 0;
    memset(e.list_used, 0, sizeof(e.list_used));
    e.dict_pairs = NULL;
    e.dict_count = 0;
    e.dict_cap = 0;
    e.uniq = 0;
    sxl_type_arena_init(&e.arena);

    emit_preamble(&e, file);

    scan_block(&e, program);
    bool any_lists = false;
    for (int k = 0; k < 32; k++) {
        if (e.list_used[k] && kind_suffix((SxlTypeKind)k)) {
            if (!any_lists) {
                fputs("/* ---- list runtime support (auto-generated per used kind) ---- */\n\n", out);
                any_lists = true;
            }
            emit_list_helpers(&e, (SxlTypeKind)k);
        }
    }
    if (e.dict_count > 0) {
        fputs("/* ---- dict runtime support (auto-generated per used kind pair) ---- */\n\n", out);
        for (size_t i = 0; i < e.dict_count; i++)
            emit_dict_helpers(&e, e.dict_pairs[i].k, e.dict_pairs[i].v);
    }

    fputs("/* ---- forward declarations ---- */\n", out);
    if (program) {
        for (size_t i = 0; i < program->count; i++) {
            AstNode *s = program->items[i];
            if (s && s->kind == AST_FUNC) {
                if (s->u.func.return_type) {
                    bool ok = false; char *err = NULL;
                    SxlType *rt = sxl_type_from_ast(&e.arena, s->u.func.return_type,
                                                    &ok, &err);
                    free(err);
                    if (ok && rt)
                        func_bind_ret(&e, s->u.func.name, s->u.func.name_len, rt);
                }
                emit_func_decl(&e, s);
                fputs(";\n", out);
            }
        }
    }
    fputs("\n", out);

    fputs("/* ---- function definitions ---- */\n", out);
    if (program) {
        for (size_t i = 0; i < program->count; i++) {
            AstNode *s = program->items[i];
            if (s && s->kind == AST_FUNC) {
                if (s->u.func.is_async) {
                    emit_errorf(&e, s->loc,
                        "native mode: async def '%s' not supported yet "
                        "(run with the interpreter instead)", s->u.func.name);
                    continue;
                }
                emit_func_body(&e, s);
            }
        }
    }

    fputs("/* ---- program entry ---- */\n", out);
    fputs("int main(void) {\n", out);
    e.indent = 1;
    if (program) {
        for (size_t i = 0; i < program->count; i++) {
            AstNode *s = program->items[i];
            if (s && s->kind != AST_FUNC)
                emit_stmt(&e, s);
        }
    }
    fputs("    return 0;\n", out);
    fputs("}\n", out);

    sxl_type_arena_free(&e.arena);
    free(e.syms);
    free(e.funcs);
    free(e.dict_pairs);
    return e.error_count;
}
