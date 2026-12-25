/*
 * SXL - Parser implementation.
 *
 * The parser is a straightforward recursive-descent + Pratt ladder. State is
 * kept in a small Parser struct: the token array, a current index, the arena,
 * and an error slot. Errors are sticky: once set, every parse_* function
 * bails out early, so a single bad token produces one error rather than a
 * cascade.
 *
 * Statement-level parsing lives in parse_statement and its children; the
 * expression ladder lives in parse_expr and its precedence helpers.
 */
#include "parser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const SxlToken *toks;
    size_t          count;
    size_t          pos;
    AstArena       *arena;
    const char     *file;
    SxlParseError   error;
    bool            had_error;
} Parser;

/* ---------- token helpers ---------- */

/* v1.35.0: past the end of the token stream peek() must return EOF, never
 * the last real token. Re-serving the last token made any malformed stream
 * (e.g. the formatter self-checking output of an unterminated string, whose
 * lex error left a token array without the EOF sentinel) loop forever in
 * the unary-prefix branches - advance() stopped at the end and parse_unary
 * re-consumed the same T_MINUS/T_PLUS token until the stack overflowed. */
static const SxlToken sxl_parser_eof_token = { .kind = T_EOF, .len = 0, .str = "", .name = "" };
static const SxlToken *peek(Parser *p) {
    return p->pos < p->count ? &p->toks[p->pos] : &sxl_parser_eof_token;
}
static const SxlToken *peek_at(Parser *p, size_t off) {
    size_t i = p->pos + off;
    return i < p->count ? &p->toks[i] : &p->toks[p->count - 1];
}
static const SxlToken *advance(Parser *p) {
    const SxlToken *t = peek(p);
    if (p->pos < p->count) p->pos++;
    return t;
}
static bool check(Parser *p, SxlTokKind k) { return peek(p)->kind == k; }
static bool match(Parser *p, SxlTokKind k) {
    if (check(p, k)) { advance(p); return true; }
    return false;
}

static void parse_error(Parser *p, SxlLoc loc, const char *msg) {
    if (!p->had_error) {
        p->had_error = true;
        p->error.message = strdup(msg);
        p->error.loc = loc;
    }
}

/* Expect a token of the given kind, or set an error. */
static const SxlToken *expect(Parser *p, SxlTokKind k, const char *what) {
    if (check(p, k)) return advance(p);
    char buf[128];
    snprintf(buf, sizeof(buf), "Expected %s, got '%s'",
             what, sxl_tok_kind_name(peek(p)->kind));
    parse_error(p, peek(p)->loc, buf);
    return peek(p);
}

/* Skip stray newlines, e.g. between top-level definitions. */
static void skip_newlines(Parser *p) {
    while (check(p, T_NEWLINE)) advance(p);
}

/* ---------- forward declarations ---------- */
static AstNode *parse_expr(Parser *p);
static AstNode *parse_statement(Parser *p);
static AstBlock *parse_block(Parser *p);
static AstNode *parse_or(Parser *p);
static AstNode *parse_test(Parser *p);  /* "test" = ternary/lambda level */

/* ---------- compound statements ---------- */

static AstBlock *parse_block(Parser *p) {
    expect(p, T_COLON, "':'");
    /* Allow optional NEWLINE INDENT, or a simple statement on same line. */
    while (check(p, T_NEWLINE)) advance(p);
    AstBlock *b = ast_block_new(p->arena);
    if (match(p, T_INDENT)) {
        while (!check(p, T_DEDENT) && !check(p, T_EOF) && !p->had_error) {
            skip_newlines(p);
            if (check(p, T_DEDENT) || check(p, T_EOF)) break;
            AstNode *s = parse_statement(p);
            if (s) ast_block_push(p->arena, b, s);
            while (match(p, T_NEWLINE) || match(p, T_SEMI)) ;
        }
        expect(p, T_DEDENT, "dedent");
    } else {
        /* single simple statement on same line */
        AstNode *s = parse_statement(p);
        if (s) ast_block_push(p->arena, b, s);
    }
    return b;
}

static AstNode *parse_if(Parser *p) {
    SxlLoc loc = advance(p)->loc;  /* if */
    AstNode *n = ast_if(p->arena, loc);
    AstNode *cond = parse_expr(p);
    AstBlock *body = parse_block(p);
    /* store first clause as a fake if-node in clauses array */
    n->u.if_stmt.clauses = NULL; n->u.if_stmt.clause_count = 0; n->u.if_stmt.clause_cap = 0;
    /* We use AST_IF nodes as clause wrappers: cond + then-branch. */
    AstNode *first = ast_alloc(p->arena, AST_IF, loc);
    first->u.if_stmt.clauses = NULL; first->u.if_stmt.clause_count = 0;
    /* Abuse: store cond in if_stmt.else_branch pointer temporarily? cleaner: */
    /* Use a dedicated representation: clauses is array of AST_IF nodes where
     * the first clause's cond+body are stored in the wrapper's own fields. */
    (void)first;
    /* Simpler representation: keep an array of (cond, body) pairs by storing
     * them as a parallel pair via AST_IF nodes embedded as clauses. We'll
     * store clauses as AST_IF nodes that themselves hold cond in a fake
     * location. To keep this clean, we instead re-purpose the AST_IF node:
     *   clauses[]  -> array of AST_IF nodes; each holds cond in u.if_stmt
     *                  by re-using fields is messy. Use a dedicated struct.
     */
    /* Fall back to a clearer encoding: store clauses as array of AST_FUNC
     * like wrappers? Instead, encode each clause as AST_IF node whose
     * if_stmt.cond = cond, if_stmt.else_branch (renamed) holds body. We'll
     * treat then-branch via the clauses' own body using the same AST_IF.
     */
    /* Final, clean approach: store each clause as an AST_IF node where
     *   u.if_stmt.else_branch = (AstBlock*)cond  (we cast)
     * No - too hacky. Let's add proper fields via a side array.
     *
     * Decision: encode clauses as an array of AST_TERNARY nodes:
     *   u.ternary.cond = cond
     *   u.ternary.then_branch = (AstNode*)body
     * This is typesafe because both are AstNode pointers.
     */
    AstNode *clause = ast_alloc(p->arena, AST_TERNARY, loc);
    clause->u.ternary.cond = cond;
    clause->u.ternary.then_branch = (AstNode *)body;
    /* push to clauses */
    if (n->u.if_stmt.clause_count >= n->u.if_stmt.clause_cap) {
        n->u.if_stmt.clause_cap = n->u.if_stmt.clause_cap ? n->u.if_stmt.clause_cap * 2 : 2;
        n->u.if_stmt.clauses = realloc(n->u.if_stmt.clauses,
            n->u.if_stmt.clause_cap * sizeof(AstNode *));
    }
    n->u.if_stmt.clauses[n->u.if_stmt.clause_count++] = clause;

    while (check(p, T_ELIF)) {
        SxlLoc eloc = advance(p)->loc;
        AstNode *ec = parse_expr(p);
        AstBlock *eb = parse_block(p);
        AstNode *c = ast_alloc(p->arena, AST_TERNARY, eloc);
        c->u.ternary.cond = ec;
        c->u.ternary.then_branch = (AstNode *)eb;
        if (n->u.if_stmt.clause_count >= n->u.if_stmt.clause_cap) {
            n->u.if_stmt.clause_cap *= 2;
            n->u.if_stmt.clauses = realloc(n->u.if_stmt.clauses,
                n->u.if_stmt.clause_cap * sizeof(AstNode *));
        }
        n->u.if_stmt.clauses[n->u.if_stmt.clause_count++] = c;
    }
    if (match(p, T_ELSE)) {
        n->u.if_stmt.else_branch = parse_block(p);
    }
    return n;
}

static AstNode *parse_while(Parser *p) {
    SxlLoc loc = advance(p)->loc;
    AstNode *cond = parse_expr(p);
    AstNode *n = ast_while(p->arena, cond, loc);
    n->u.while_stmt.body = parse_block(p);
    if (match(p, T_ELSE)) n->u.while_stmt.else_branch = parse_block(p);
    return n;
}

static AstNode *parse_for(Parser *p) {
    SxlLoc loc = advance(p)->loc;
    /* target name (we support single-name targets and tuple unpacking) */
    AstNode *target;
    const SxlToken *t = peek(p);
    if (t->kind != T_NAME) {
        parse_error(p, t->loc, "Expected name after 'for'");
        target = ast_name(p->arena, "_", 1, t->loc);
    } else {
        advance(p);
        target = ast_name(p->arena, t->name, t->name_len, t->loc);
        /* support tuple unpacking: for a, b in ... */
        if (check(p, T_COMMA)) {
            AstNode *lst = ast_list(p->arena, t->loc);
            if (lst->u.list.capacity == 0) { lst->u.list.capacity = 4; lst->u.list.items = malloc(4 * sizeof(AstNode *)); }
            lst->u.list.items[lst->u.list.count++] = target;
            while (match(p, T_COMMA)) {
                const SxlToken *nt = expect(p, T_NAME, "name");
                AstNode *name = ast_name(p->arena, nt->name, nt->name_len, nt->loc);
                lst->u.list.items[lst->u.list.count++] = name;
                if (lst->u.list.count >= lst->u.list.capacity) {
                    lst->u.list.capacity *= 2;
                    lst->u.list.items = realloc(lst->u.list.items, lst->u.list.capacity * sizeof(AstNode *));
                }
            }
            target = lst;
        }
    }
    expect(p, T_IN, "'in'");
    AstNode *iter = parse_expr(p);
    AstNode *n = ast_for(p->arena, target, iter, loc);
    n->u.for_stmt.body = parse_block(p);
    if (match(p, T_ELSE)) n->u.for_stmt.else_branch = parse_block(p);
    return n;
}

/* Parse a function parameter list. Supports plain names, annotated names
 * (name: type), and default values (name = expr).
 *
 * Since v1.4.0 the annotation AST is *captured* into fn->u.func.param_types[]
 * (parallel to params[]) and the return annotation into fn->u.func.return_type,
 * so the typechecker can enforce them. The dynamic evaluator still ignores
 * them - annotations are advisory unless --strict-types is set. */
static void parse_params(Parser *p, AstNode *fn) {
    expect(p, T_LPAREN, "'('");
    while (!check(p, T_RPAREN) && !p->had_error) {
        /* v1.37.0-wip: *rest - collects the extra positional arguments as
         * a list. Must be the last parameter; annotations/defaults are not
         * allowed on it (mirrors Python). */
        if (check(p, T_STAR)) {
            advance(p);
            const SxlToken *st = expect(p, T_NAME, "parameter name after '*'");
            char *vname = ast_strdup(p->arena, st->name, st->name_len);
            if (fn->u.func.param_count >= fn->u.func.param_cap) {
                fn->u.func.param_cap = fn->u.func.param_cap ? fn->u.func.param_cap * 2 : 4;
                fn->u.func.params  = realloc(fn->u.func.params,  fn->u.func.param_cap * sizeof(char *));
                fn->u.func.defaults = realloc(fn->u.func.defaults, fn->u.func.param_cap * sizeof(AstNode *));
                fn->u.func.param_types = realloc(fn->u.func.param_types,
                                                 fn->u.func.param_cap * sizeof(AstNode *));
            }
            fn->u.func.vararg_index = (int)fn->u.func.param_count;
            fn->u.func.params[fn->u.func.param_count] = vname;
            fn->u.func.defaults[fn->u.func.param_count] = NULL;
            fn->u.func.param_types[fn->u.func.param_count] = NULL;
            fn->u.func.param_count++;
            if (!match(p, T_COMMA)) break;
            continue;
        }
        /* v1.39.0: **kwargs - collects the extra keyword arguments as a
         * dict. Must be the last parameter (mirrors Python). */
        if (check(p, T_DSTAR)) {
            advance(p);
            const SxlToken *st = expect(p, T_NAME, "parameter name after '**'");
            fn->u.func.kwargs_name = ast_strdup(p->arena, st->name, st->name_len);
            if (!match(p, T_COMMA)) break;
            continue;
        }
        const SxlToken *t = expect(p, T_NAME, "parameter name");
        char *pname = ast_strdup(p->arena, t->name, t->name_len);
        AstNode *def = NULL;
        AstNode *ptype = NULL;
        /* annotation: name: Type */
        if (match(p, T_COLON)) {
            ptype = parse_expr(p);  /* capture the annotation AST */
        }
        if (match(p, T_ASSIGN)) {
            def = parse_expr(p);
        }
        /* store */
        if (fn->u.func.param_count >= fn->u.func.param_cap) {
            fn->u.func.param_cap = fn->u.func.param_cap ? fn->u.func.param_cap * 2 : 4;
            fn->u.func.params  = realloc(fn->u.func.params,  fn->u.func.param_cap * sizeof(char *));
            fn->u.func.defaults = realloc(fn->u.func.defaults, fn->u.func.param_cap * sizeof(AstNode *));
            fn->u.func.param_types = realloc(fn->u.func.param_types,
                                             fn->u.func.param_cap * sizeof(AstNode *));
        }
        fn->u.func.params[fn->u.func.param_count] = pname;
        fn->u.func.defaults[fn->u.func.param_count] = def;
        fn->u.func.param_types[fn->u.func.param_count] = ptype;
        fn->u.func.param_count++;
        if (!match(p, T_COMMA)) break;
    }
    expect(p, T_RPAREN, "')'");
    /* optional return annotation: -> Type */
    if (match(p, T_ARROW)) fn->u.func.return_type = parse_expr(p);
}

static AstNode *parse_func(Parser *p, bool is_async) {
    SxlLoc loc = advance(p)->loc;  /* def / async */
    if (is_async) expect(p, T_DEF, "'def'");
    const SxlToken *t = expect(p, T_NAME, "function name");
    AstNode *n = ast_func(p->arena, t->name, t->name_len, loc);
    n->u.func.is_async = is_async;
    /* v1.31.0: declared type parameters - `def f[T, U](...)` */
    if (match(p, T_LBRACKET)) {
        while (!check(p, T_RBRACKET) && !p->had_error) {
            const SxlToken *tp = expect(p, T_NAME, "type parameter name");
            if (n->u.func.type_param_count >= n->u.func.type_param_cap) {
                n->u.func.type_param_cap = n->u.func.type_param_cap ? n->u.func.type_param_cap * 2 : 4;
                n->u.func.type_params = realloc(n->u.func.type_params,
                    n->u.func.type_param_cap * sizeof(char *));
            }
            n->u.func.type_params[n->u.func.type_param_count++] = ast_strdup(p->arena, tp->name, tp->name_len);
            if (!match(p, T_COMMA)) break;
        }
        expect(p, T_RBRACKET, "']'");
    }
    parse_params(p, n);
    /* v1.29.0: `def name(self)` with no colon/body is an ABSTRACT method -
     * only meaningful inside a trait, where it becomes a requirement */
    if (check(p, T_NEWLINE) || check(p, T_EOF) || check(p, T_SEMI) || check(p, T_DEDENT)) {
        n->u.func.body = ast_block_new(p->arena);
        return n;
    }
    n->u.func.body = parse_block(p);
    return n;
}

static AstNode *parse_class(Parser *p) {
    SxlLoc loc = advance(p)->loc;  /* class */
    const SxlToken *t = expect(p, T_NAME, "class name");
    AstNode *n = ast_class(p->arena, t->name, t->name_len, loc);
    if (match(p, T_LPAREN)) {
        while (!check(p, T_RPAREN) && !p->had_error) {
            AstNode *base = parse_expr(p);
            if (n->u.class_def.base_count >= n->u.class_def.base_cap) {
                n->u.class_def.base_cap = n->u.class_def.base_cap ? n->u.class_def.base_cap * 2 : 2;
                n->u.class_def.bases = realloc(n->u.class_def.bases,
                    n->u.class_def.base_cap * sizeof(AstNode *));
            }
            n->u.class_def.bases[n->u.class_def.base_count++] = base;
            if (!match(p, T_COMMA)) break;
        }
        expect(p, T_RPAREN, "')'");
    }
    n->u.class_def.body = parse_block(p);
    return n;
}

static AstNode *parse_import(Parser *p, bool from_form) {
    SxlLoc loc = advance(p)->loc;  /* import or from */
    AstNode *n = ast_import(p->arena, loc);
    if (from_form) {
        /* from X import a, b, c  /  from X import * */
        const SxlToken *t = expect(p, T_NAME, "module name");
        /* dotted module name */
        char buf[256]; size_t blen = 0;
        memcpy(buf, t->name, t->name_len); blen = t->name_len;
        while (match(p, T_DOT)) {
            const SxlToken *nt = expect(p, T_NAME, "name");
            buf[blen++] = '.';
            memcpy(buf + blen, nt->name, nt->name_len); blen += nt->name_len;
        }
        n->u.import.module = ast_strdup(p->arena, buf, blen);
        n->u.import.module_len = blen;
        expect(p, T_IMPORT, "'import'");
        /* names */
        while (true) {
            const SxlToken *nt = expect(p, T_NAME, "name");
            char *nm = ast_strdup(p->arena, nt->name, nt->name_len);
            if (n->u.import.name_count >= n->u.import.name_cap) {
                n->u.import.name_cap = n->u.import.name_cap ? n->u.import.name_cap * 2 : 4;
                n->u.import.names = realloc(n->u.import.names, n->u.import.name_cap * sizeof(char *));
            }
            n->u.import.names[n->u.import.name_count++] = nm;
            if (!match(p, T_COMMA)) break;
        }
    } else {
        /* import X  /  import X as Y */
        const SxlToken *t = expect(p, T_NAME, "module name");
        char buf[256]; size_t blen = 0;
        memcpy(buf, t->name, t->name_len); blen = t->name_len;
        while (match(p, T_DOT)) {
            const SxlToken *nt = expect(p, T_NAME, "name");
            buf[blen++] = '.';
            memcpy(buf + blen, nt->name, nt->name_len); blen += nt->name_len;
        }
        char *mod = ast_strdup(p->arena, buf, blen);
        if (n->u.import.name_count >= n->u.import.name_cap) {
            n->u.import.name_cap = 4;
            n->u.import.names = realloc(n->u.import.names, n->u.import.name_cap * sizeof(char *));
        }
        n->u.import.names[n->u.import.name_count++] = mod;
        /* For plain `import X`, module stays NULL so the evaluator treats the
         * name as the module to bind (not as a member of a module). */
        if (match(p, T_AS)) {
            const SxlToken *a = expect(p, T_NAME, "alias");
            n->u.import.alias = ast_strdup(p->arena, a->name, a->name_len);
            n->u.import.alias_len = a->name_len;
        }
    }
    return n;
}

/* ---------- statements ---------- */

/* v1.29.0: soft-keyword statement dispatch. `match`/`enum`/`trait` stay
 * plain T_NAMEs in the lexer so existing identifiers keep working
 * (re.match(...), m.match, ...); at STATEMENT START they introduce their
 * new statement forms, except when followed by tokens that only make
 * sense as an identifier use (= (call), . (attr), assignment ops). */
static bool softkw_statement_ahead(Parser *p, const char *kw, size_t klen);
static AstNode *parse_match_stmt(Parser *p);
static AstNode *parse_enum_stmt(Parser *p);
static AstNode *parse_trait_stmt(Parser *p);

/* ---- v1.29.0: patterns, match, enum, trait ---- */

/* A `match`/`enum`/`trait` statement only when the following token makes
 * the statement form unambiguous; otherwise the name stays an identifier
 * (re.match(...), enum = 5, ... all keep working). */
static bool softkw_statement_ahead(Parser *p, const char *kw, size_t klen) {
    const SxlToken *n = peek_at(p, 1);
    if (klen == 5 && memcmp(kw, "match", 5) == 0) {
        switch (n->kind) {
            case T_LPAREN: case T_DOT: case T_ASSIGN: case T_PLUSEQ:
            case T_MINUSEQ: case T_STAREQ: case T_SLASHEQ: case T_DSLASHEQ:
            case T_PERCENTEQ: case T_DSTAREQ:
                return false;   /* identifier use */
            default:
                return true;    /* match <subject>: */
        }
    }
    return n->kind == T_NAME;   /* enum Name: / trait Name: */
}

static AstNode *parse_pattern(Parser *p) {
    const SxlToken *t = peek(p);
    switch (t->kind) {
        case T_INT:    advance(p);
                   if (t->is_big) return ast_bigint(p->arena, t->str, t->loc);
                   return ast_int(p->arena, t->ival, t->loc);
        case T_FLOAT:  advance(p); return ast_float(p->arena, t->fval, t->loc);
        case T_STRING: advance(p); return ast_string(p->arena, t->str, t->len, t->loc);
        case T_TRUE:   advance(p); return ast_bool(p->arena, true, t->loc);
        case T_FALSE:  advance(p); return ast_bool(p->arena, false, t->loc);
        case T_NONE:   advance(p); return ast_none(p->arena, t->loc);
        case T_MINUS: {
            advance(p);
            const SxlToken *nt = peek(p);
            if (nt->kind == T_INT)   { advance(p); return ast_int(p->arena, -nt->ival, t->loc); }
            if (nt->kind == T_FLOAT) { advance(p); return ast_float(p->arena, -nt->fval, t->loc); }
            parse_error(p, t->loc, "expected a number after '-' in pattern");
            return ast_name(p->arena, "_", 1, t->loc);
        }
        case T_LBRACKET: {
            /* sequence pattern [p1, p2, ...] (matches lists and tuples) */
            advance(p);
            AstNode *lst = ast_list(p->arena, t->loc);
            if (lst->u.list.capacity == 0) { lst->u.list.capacity = 4; lst->u.list.items = malloc(4*sizeof(AstNode*)); }
            while (!check(p, T_RBRACKET) && !p->had_error) {
                AstNode *el = parse_pattern(p);
                if (lst->u.list.count >= lst->u.list.capacity) {
                    lst->u.list.capacity *= 2;
                    lst->u.list.items = realloc(lst->u.list.items, lst->u.list.capacity*sizeof(AstNode*));
                }
                lst->u.list.items[lst->u.list.count++] = el;
                if (!match(p, T_COMMA)) break;
            }
            expect(p, T_RBRACKET, "']'");
            return lst;
        }
        case T_LPAREN: {
            /* tuple pattern (p1, p2, ...) - same matching rules as [] */
            advance(p);
            AstNode *lst = ast_list(p->arena, t->loc);
            if (lst->u.list.capacity == 0) { lst->u.list.capacity = 4; lst->u.list.items = malloc(4*sizeof(AstNode*)); }
            while (!check(p, T_RPAREN) && !p->had_error) {
                AstNode *el = parse_pattern(p);
                if (lst->u.list.count >= lst->u.list.capacity) {
                    lst->u.list.capacity *= 2;
                    lst->u.list.items = realloc(lst->u.list.items, lst->u.list.capacity*sizeof(AstNode*));
                }
                lst->u.list.items[lst->u.list.count++] = el;
                if (!match(p, T_COMMA)) break;
            }
            expect(p, T_RPAREN, "')'");
            return lst;
        }
        case T_NAME: {
            advance(p);
            if (check(p, T_LPAREN)) {
                /* constructor pattern: Tag(pat1, pat2, ...) */
                advance(p);
                AstNode *call = ast_call(p->arena, ast_name(p->arena, t->name, t->name_len, t->loc), t->loc);
                if (call->u.call.arg_cap == 0) { call->u.call.arg_cap = 4; call->u.call.args = malloc(4*sizeof(AstNode*)); }
                while (!check(p, T_RPAREN) && !p->had_error) {
                    AstNode *a = parse_pattern(p);
                    if (call->u.call.arg_count >= call->u.call.arg_cap) {
                        call->u.call.arg_cap *= 2;
                        call->u.call.args = realloc(call->u.call.args, call->u.call.arg_cap*sizeof(AstNode*));
                    }
                    call->u.call.args[call->u.call.arg_count++] = a;
                    if (!match(p, T_COMMA)) break;
                }
                expect(p, T_RPAREN, "')'");
                return call;
            }
            /* bare name: '_' = wildcard, an enum tag, or a capture */
            return ast_name(p->arena, t->name, t->name_len, t->loc);
        }
        default: {
            parse_error(p, t->loc, "expected a pattern (literal, name, constructor, sequence or '_')");
            return ast_name(p->arena, "_", 1, t->loc);
        }
    }
}

static AstNode *parse_match_stmt(Parser *p) {
    SxlLoc loc = advance(p)->loc;   /* 'match' */
    AstNode *subject = parse_expr(p);
    AstNode *n = ast_match(p->arena, subject, loc);
    expect(p, T_COLON, "':' after match subject");
    while (check(p, T_NEWLINE)) advance(p);
    if (!match(p, T_INDENT)) return n;   /* `match x:` with no cases */
    while (!check(p, T_DEDENT) && !check(p, T_EOF) && !p->had_error) {
        while (check(p, T_NEWLINE)) advance(p);
        if (check(p, T_DEDENT) || check(p, T_EOF)) break;
        const SxlToken *ct = peek(p);
        if (!(ct->kind == T_NAME && ct->name_len == 4 && memcmp(ct->name, "case", 4) == 0)) {
            parse_error(p, ct->loc, "expected 'case' inside match block");
            break;
        }
        advance(p);
        AstNode **alts = NULL; size_t alt_count = 0, alt_cap = 0;
        for (;;) {
            AstNode *pat = parse_pattern(p);
            if (alt_count >= alt_cap) { alt_cap = alt_cap ? alt_cap * 2 : 4; alts = realloc(alts, alt_cap * sizeof(AstNode *)); }
            alts[alt_count++] = pat;
            if (!match(p, T_PIPE)) break;
        }
        AstNode *guard = NULL;
        if (check(p, T_IF)) { advance(p); guard = parse_expr(p); }
        AstBlock *body = parse_block(p);   /* consumes the ':' */
        ast_match_case_add(p->arena, n, alts, alt_count, guard, body);
    }
    expect(p, T_DEDENT, "dedent to close match block");
    return n;
}

static AstNode *parse_enum_stmt(Parser *p) {
    SxlLoc loc = advance(p)->loc;   /* 'enum' */
    const SxlToken *nt = expect(p, T_NAME, "enum name");
    AstNode *n = ast_enum(p->arena, nt->name, nt->name_len, loc);
    expect(p, T_COLON, "':' after enum name");
    /* constructors on the same line, comma separated */
    while (!check(p, T_NEWLINE) && !check(p, T_EOF) && !check(p, T_SEMI) && !p->had_error) {
        const SxlToken *ct = expect(p, T_NAME, "constructor name");
        size_t idx = n->u.enum_def.ctor_count;
        ast_enum_ctor_add(p->arena, n, ct->name, ct->name_len);
        if (match(p, T_LPAREN)) {
            while (!check(p, T_RPAREN) && !p->had_error) {
                const SxlToken *ft = expect(p, T_NAME, "field name");
                ast_enum_field_add(p->arena, n, idx, ft->name, ft->name_len);
                if (!match(p, T_COMMA)) break;
            }
            expect(p, T_RPAREN, "')'");
        }
        if (!match(p, T_COMMA)) break;
    }
    return n;
}

static AstNode *parse_trait_stmt(Parser *p) {
    SxlLoc loc = advance(p)->loc;   /* 'trait' */
    const SxlToken *nt = expect(p, T_NAME, "trait name");
    AstNode *n = ast_trait(p->arena, nt->name, nt->name_len, loc);
    /* v1.29: no trait inheritance yet - a trait stands alone. Its body is
     * a block of defs; a def with an empty body is abstract. */
    n->u.trait_def.body = parse_block(p);
    return n;
}

static AstNode *parse_statement(Parser *p) {
    skip_newlines(p);
    const SxlToken *t = peek(p);
    if (t->kind == T_NAME) {
        if (t->name_len == 5 && memcmp(t->name, "match", 5) == 0 &&
            softkw_statement_ahead(p, "match", 5))
            return parse_match_stmt(p);
        if (t->name_len == 4 && memcmp(t->name, "enum", 4) == 0 &&
            softkw_statement_ahead(p, "enum", 4))
            return parse_enum_stmt(p);
        if (t->name_len == 5 && memcmp(t->name, "trait", 5) == 0 &&
            softkw_statement_ahead(p, "trait", 5))
            return parse_trait_stmt(p);
    }
    switch (t->kind) {
        case T_IF:       return parse_if(p);
        case T_WHILE:    return parse_while(p);
        case T_FOR:      return parse_for(p);
        case T_DEF:      return parse_func(p, false);
        case T_ASYNC:    return parse_func(p, true);
        case T_CLASS:    return parse_class(p);
        case T_IMPORT:   return parse_import(p, false);
        case T_FROM:     return parse_import(p, true);
        case T_PASS:     advance(p); return ast_pass(p->arena, t->loc);
        case T_BREAK:    advance(p); return ast_break(p->arena, t->loc);
        case T_CONTINUE: advance(p); return ast_continue(p->arena, t->loc);
        case T_RETURN: {
            advance(p);
            AstNode *v = NULL;
            if (!check(p, T_NEWLINE) && !check(p, T_EOF) && !check(p, T_DEDENT)) {
                v = parse_expr(p);
            }
            return ast_return(p->arena, v, t->loc);
        }
        case T_GLOBAL:
        case T_NONLOCAL: {
            SxlLoc loc = advance(p)->loc;
            bool is_nl = (t->kind == T_NONLOCAL);
            AstNode *n = ast_alloc(p->arena, is_nl ? AST_NONLOCAL : AST_GLOBAL, loc);
            while (true) {
                const SxlToken *nt = expect(p, T_NAME, "name");
                char *nm = ast_strdup(p->arena, nt->name, nt->name_len);
                if (n->u.names_list.name_count >= n->u.names_list.name_cap) {
                    n->u.names_list.name_cap = n->u.names_list.name_cap ? n->u.names_list.name_cap * 2 : 4;
                    n->u.names_list.names = realloc(n->u.names_list.names, n->u.names_list.name_cap * sizeof(char *));
                }
                n->u.names_list.names[n->u.names_list.name_count++] = nm;
                if (!match(p, T_COMMA)) break;
            }
            n->u.names_list.is_nonlocal = is_nl;
            return n;
        }
        case T_DEL: {
            /* `del name1, name2, ...` - explicit ownership release / move-out.
             * Reuses the names_list layout from `global`/`nonlocal`. At parse
             * time we accept a comma-separated list of plain names (the only
             * shape the borrow checker reasons about); richer targets such as
             * `del xs[i]` could be added later by extending the grammar. */
            SxlLoc loc = advance(p)->loc;
            AstNode *n = ast_alloc(p->arena, AST_DELETE, loc);
            while (true) {
                const SxlToken *nt = expect(p, T_NAME, "name");
                char *nm = ast_strdup(p->arena, nt->name, nt->name_len);
                if (n->u.names_list.name_count >= n->u.names_list.name_cap) {
                    n->u.names_list.name_cap = n->u.names_list.name_cap ? n->u.names_list.name_cap * 2 : 4;
                    n->u.names_list.names = realloc(n->u.names_list.names, n->u.names_list.name_cap * sizeof(char *));
                }
                n->u.names_list.names[n->u.names_list.name_count++] = nm;
                if (!match(p, T_COMMA)) break;
            }
            return n;
        }
        case T_TRY: {
            SxlLoc loc = advance(p)->loc;
            AstNode *n = ast_alloc(p->arena, AST_TRY, loc);
            n->u.try_stmt.try_body = (AstNode *)parse_block(p);
            while (check(p, T_EXCEPT)) {
                SxlLoc eloc = advance(p)->loc;
                AstNode *h = ast_alloc(p->arena, AST_TRY, eloc); /* reuse, but mark */
                h->kind = AST_TRY; /* we'll treat handler via except_handler */
                char *ename = NULL; size_t elen = 0;
                if (!check(p, T_COLON)) {
                    const SxlToken *nt = expect(p, T_NAME, "exception name");
                    ename = ast_strdup(p->arena, nt->name, nt->name_len);
                    elen = nt->name_len;
                    if (match(p, T_AS)) {
                        const SxlToken *at = expect(p, T_NAME, "name");
                        h->u.kwarg.as_name = ast_strdup(p->arena, at->name, at->name_len);
                        h->u.kwarg.as_len = at->name_len;
                    }
                }
                AstBlock *hb = parse_block(p);
                /* store handler as AST node: reuse kwarg-like field */
                h->u.kwarg.key = ename;
                h->u.kwarg.key_len = elen;
                h->u.kwarg.value = (AstNode *)hb;
                if (n->u.try_stmt.handler_count >= n->u.try_stmt.handler_cap) {
                    n->u.try_stmt.handler_cap = n->u.try_stmt.handler_cap ? n->u.try_stmt.handler_cap * 2 : 2;
                    n->u.try_stmt.handlers = realloc(n->u.try_stmt.handlers,
                        n->u.try_stmt.handler_cap * sizeof(AstNode *));
                }
                n->u.try_stmt.handlers[n->u.try_stmt.handler_count++] = h;
            }
            if (match(p, T_ELSE)) n->u.try_stmt.else_branch = parse_block(p);
            if (match(p, T_FINALLY)) n->u.try_stmt.finally_branch = parse_block(p);
            return n;
        }
        case T_RAISE: {
            SxlLoc loc = advance(p)->loc;
            AstNode *n = ast_alloc(p->arena, AST_RAISE, loc);
            if (!check(p, T_NEWLINE) && !check(p, T_EOF)) {
                n->u.raise.exc = parse_expr(p);
            }
            return n;
        }
        default: {
            /* expression statement or assignment */
            AstNode *e = parse_expr(p);
            /* Multiple assignment / unpacking targets: a, b = 1, 2.
             * If a comma follows and an assignment comes, the collected
             * names become an AST_LIST target handled by assign_target. */
            AstNode *comma_targets = NULL;
            if (check(p, T_COMMA)) {
                AstNode *lst = ast_list(p->arena, e->loc);
                if (lst->u.list.capacity == 0) { lst->u.list.capacity = 4; lst->u.list.items = malloc(4*sizeof(AstNode*)); }
                lst->u.list.items[lst->u.list.count++] = e;
                while (match(p, T_COMMA)) {
                    if (check(p, T_ASSIGN)) break;  /* trailing comma: a, = ... */
                    AstNode *t2 = parse_expr(p);
                    if (lst->u.list.count >= lst->u.list.capacity) {
                        lst->u.list.capacity *= 2;
                        lst->u.list.items = realloc(lst->u.list.items, lst->u.list.capacity*sizeof(AstNode*));
                    }
                    lst->u.list.items[lst->u.list.count++] = t2;
                }
                comma_targets = lst;
            }
            /* Variable type annotation: `name: Type = value` or `name: Type`.
             * Since v1.4.0 we capture the annotation AST into a local and
             * attach it to the resulting AST_ASSIGN node, so the typechecker
             * can enforce `x: i32 = "hi"` -> compile error. The bare form
             * `name: Type` (no assignment) carries no value to check, so we
             * just record nothing - the typechecker treats a declaration
             * without a value as a forward declaration of the binding's type. */
            AstNode *var_annotation = NULL;
            if (e->kind == AST_NAME && check(p, T_COLON)) {
                advance(p);
                var_annotation = parse_expr(p);  /* capture the type expression */
            }
            if (check(p, T_ASSIGN)) {
                advance(p);
                if (comma_targets) e = comma_targets;
                AstNode *v = parse_expr(p);
                /* Bare tuple on the right-hand side: a, b = 1, 2 / a, b = b, a */
                if (check(p, T_COMMA)) {
                    AstNode *tup = ast_list(p->arena, v->loc);
                    tup->kind = AST_TUPLE;
                    if (tup->u.list.capacity == 0) { tup->u.list.capacity = 4; tup->u.list.items = malloc(4*sizeof(AstNode*)); }
                    tup->u.list.items[tup->u.list.count++] = v;
                    while (match(p, T_COMMA)) {
                        if (check(p, T_NEWLINE) || check(p, T_EOF) ||
                            check(p, T_DEDENT) || check(p, T_SEMI)) break;
                        AstNode *v2 = parse_expr(p);
                        if (tup->u.list.count >= tup->u.list.capacity) {
                            tup->u.list.capacity *= 2;
                            tup->u.list.items = realloc(tup->u.list.items, tup->u.list.capacity*sizeof(AstNode*));
                        }
                        tup->u.list.items[tup->u.list.count++] = v2;
                    }
                    v = tup;
                }
                /* chained: a = b = c */
                while (check(p, T_ASSIGN)) {
                    advance(p);
                    AstNode *v2 = parse_expr(p);
                    v = ast_assign(p->arena, v, v2, e->loc);
                }
                AstNode *assign = ast_assign(p->arena, e, v, e->loc);
                assign->u.assign.annotation = var_annotation;
                return assign;
            }
            if (comma_targets) {
                /* Bare comma list without assignment: treat as a tuple expr. */
                comma_targets->kind = AST_TUPLE;
                e = comma_targets;
            }
            if (check(p, T_PLUSEQ) || check(p, T_MINUSEQ) || check(p, T_STAREQ) ||
                check(p, T_SLASHEQ) || check(p, T_PERCENTEQ) || check(p, T_DSLASHEQ) ||
                check(p, T_DSTAREQ)) {
                SxlTokKind k = advance(p)->kind;
                BinOpKind op = BIN_ADD;
                switch (k) {
                    case T_PLUSEQ: op = BIN_ADD; break;
                    case T_MINUSEQ: op = BIN_SUB; break;
                    case T_STAREQ: op = BIN_MUL; break;
                    case T_SLASHEQ: op = BIN_DIV; break;
                    case T_PERCENTEQ: op = BIN_MOD; break;
                    case T_DSLASHEQ: op = BIN_FLOORDIV; break;
                    case T_DSTAREQ: op = BIN_POW; break;
                    default: break;
                }
                AstNode *v = parse_expr(p);
                return ast_augassign(p->arena, op, e, v, e->loc);
            }
            return ast_expr_stmt(p->arena, e);
        }
    }
}

/* ---------- expression ladder ---------- */

/* Decode the escape sequences used in f-string literal parts. Reads at most
 * n bytes from src, appending decoded output to buf; returns bytes consumed. */
static void fstring_append_unescaped(char **buf, size_t *blen, size_t *bcap,
                                     const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\\' && i + 1 < n) {
            char e = s[++i];
            switch (e) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case '0': c = '\0'; break;
                case 'a': c = '\a'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'v': c = '\v'; break;
                /* \\ \' \" and anything else: the escaped char itself */
                default: c = e; break;
            }
        }
        if (*blen + 1 >= *bcap) { *bcap = *bcap ? *bcap * 2 : 16; *buf = realloc(*buf, *bcap); }
        (*buf)[(*blen)++] = c;
    }
}

/* Parse one embedded f-string expression by lexing and recursively parsing
 * the source fragment. The nested parse result's arena is intentionally kept
 * alive (the returned node lives in it); CLI runs are short-lived, so this
 * bounded leak keeps lifetime handling simple. */
static AstNode *parse_fstring_expr(Parser *p, const char *text, size_t n, SxlLoc loc) {
    char *src = malloc(n + 1);
    memcpy(src, text, n);
    src[n] = 0;
    AstNode *out = NULL;
    SxlLexResult lex = sxl_lex(src, "<fstring>");
    if (!lex.error && lex.tokens.count > 0) {
        SxlParseResult pr = sxl_parse(lex.tokens.items, lex.tokens.count, "<fstring>");
        if (!pr.error.message && pr.program && pr.program->count > 0 &&
            pr.program->items[0]->kind == AST_EXPR_STMT) {
            AstNode *stmt = pr.program->items[0];
            if (stmt->u.block.body && stmt->u.block.body->count > 0) {
                out = stmt->u.block.body->items[0];
            }
        }
        /* Note: pr is leaked on purpose - see comment above. */
    } else if (lex.error) {
        free(lex.error);
    }
    sxl_lex_free(&lex);
    free(src);
    if (!out) {
        parse_error(p, loc, "Invalid expression in f-string");
        return ast_none(p->arena, loc);
    }
    return out;
}

/* Build an AST_FSTRING node from a raw f-string template. The node reuses
 * the u.list union member: items are the parts (AST_STRING literal chunks
 * and expression nodes), evaluated and concatenated at runtime. */
static AstNode *parse_fstring(Parser *p, const SxlToken *t) {
    const char *s = t->str;
    size_t n = t->len;
    AstNode *node = ast_alloc(p->arena, AST_FSTRING, t->loc);
    node->u.list.capacity = 4;
    node->u.list.count = 0;
    node->u.list.items = malloc(4 * sizeof(AstNode *));
#define FSTRING_PUSH(nd, part) do { \
        if ((nd)->u.list.count >= (nd)->u.list.capacity) { \
            (nd)->u.list.capacity *= 2; \
            (nd)->u.list.items = realloc((nd)->u.list.items, \
                                         (nd)->u.list.capacity * sizeof(AstNode *)); \
        } \
        (nd)->u.list.items[(nd)->u.list.count++] = (part); \
    } while (0)
    size_t i = 0, lit_start = 0;
    while (i < n) {
        char c = s[i];
        if (c == '{') {
            if (i + 1 < n && s[i+1] == '{') {
                /* literal {{ -> flush pending text, emit one '{' */
                if (i > lit_start) {
                    char *buf = NULL; size_t blen = 0, bcap = 0;
                    fstring_append_unescaped(&buf, &blen, &bcap, s + lit_start, i - lit_start);
                    AstNode *part = ast_string(p->arena, buf, blen, t->loc);
                    free(buf);
                    FSTRING_PUSH(node, part);
                }
                AstNode *brace = ast_string(p->arena, "{", 1, t->loc);
                FSTRING_PUSH(node, brace);
                i += 2;
                lit_start = i;
                continue;
            }
            /* flush literal part */
            if (i > lit_start) {
                char *buf = NULL; size_t blen = 0, bcap = 0;
                fstring_append_unescaped(&buf, &blen, &bcap, s + lit_start, i - lit_start);
                AstNode *part = ast_string(p->arena, buf, blen, t->loc);
                free(buf);
                FSTRING_PUSH(node, part);
            }
            /* find the closing brace of the expression */
            size_t j = i + 1;
            while (j < n && s[j] != '}') j++;
            if (j >= n) {
                parse_error(p, t->loc, "Unterminated '{' in f-string");
                return node;
            }
            size_t elen = j - i - 1;
            /* skip trivial whitespace around the expression */
            const char *etext = s + i + 1;
            while (elen > 0 && (etext[0] == ' ' || etext[0] == '\t')) { etext++; elen--; }
            while (elen > 0 && (etext[elen-1] == ' ' || etext[elen-1] == '\t')) elen--;
            if (elen == 0) {
                parse_error(p, t->loc, "Empty '{}' in f-string");
                return node;
            }
            AstNode *expr = parse_fstring_expr(p, etext, elen, t->loc);
            FSTRING_PUSH(node, expr);
            i = j + 1;
            lit_start = i;
            continue;
        }
        if (c == '}' && i + 1 < n && s[i+1] == '}') {
            /* literal }} -> flush pending text, emit one '}' */
            if (i > lit_start) {
                char *buf = NULL; size_t blen = 0, bcap = 0;
                fstring_append_unescaped(&buf, &blen, &bcap, s + lit_start, i - lit_start);
                AstNode *part = ast_string(p->arena, buf, blen, t->loc);
                free(buf);
                FSTRING_PUSH(node, part);
            }
            AstNode *brace = ast_string(p->arena, "}", 1, t->loc);
            FSTRING_PUSH(node, brace);
            i += 2;
            lit_start = i;
            continue;
        }
        i++;
    }
    if (n > lit_start) {
        char *buf = NULL; size_t blen = 0, bcap = 0;
        fstring_append_unescaped(&buf, &blen, &bcap, s + lit_start, n - lit_start);
        AstNode *part = ast_string(p->arena, buf, blen, t->loc);
        free(buf);
        FSTRING_PUSH(node, part);
    }
    return node;
}

#undef FSTRING_PUSH
static AstNode *parse_postfix(Parser *p);

static AstNode *parse_atom(Parser *p) {
    const SxlToken *t = peek(p);
    switch (t->kind) {
        case T_INT:    advance(p);
                   if (t->is_big) return ast_bigint(p->arena, t->str, t->loc);
                   return ast_int(p->arena, t->ival, t->loc);
        case T_FLOAT:  advance(p); return ast_float(p->arena, t->fval, t->loc);
        case T_STRING: {
            advance(p);
            /* adjacent string literals concatenate */
            AstNode *first = ast_string(p->arena, t->str, t->len, t->loc);
            while (check(p, T_STRING)) {
                const SxlToken *s2 = advance(p);
                /* concatenate */
                size_t newlen = first->u.string.len + s2->len;
                char *buf = malloc(newlen + 1);
                memcpy(buf, first->u.string.v, first->u.string.len);
                memcpy(buf + first->u.string.len, s2->str, s2->len);
                buf[newlen] = 0;
                first->u.string.v = buf;  /* leak old; arena owns it */
                first->u.string.len = newlen;
            }
            return first;
        }
        case T_TRUE:   advance(p); return ast_bool(p->arena, true, t->loc);
        case T_FALSE:  advance(p); return ast_bool(p->arena, false, t->loc);
        case T_NONE:   advance(p); return ast_none(p->arena, t->loc);
        case T_NAME:   advance(p); return ast_name(p->arena, t->name, t->name_len, t->loc);
        case T_MOVE: {
            /* `move <expr>` - explicit ownership transfer expression. The
             * inner expr is parsed at postfix precedence so `move x` and
             * `move xs[i]` both move the postfix expression itself
             * (v1.7.0 parsed only the atom here, so `move xs[i]` was
             * silently `(move xs)[i]` - moving the whole container and
             * then indexing it. Fixed in v1.10.0). Arithmetic still binds
             * looser: `move x + 1` is `(move x) + 1`. */
            SxlLoc loc = advance(p)->loc;
            AstNode *inner = parse_postfix(p);
            return ast_move(p->arena, inner, loc);
        }
        case T_FSTRING: {
            advance(p);
            return parse_fstring(p, t);
        }
        case T_LPAREN: {
            SxlLoc lparen = advance(p)->loc;
            if (match(p, T_RPAREN)) {
                /* empty tuple */
                AstNode *t = ast_list(p->arena, lparen);
                t->kind = AST_TUPLE;
                return t;
            }
            AstNode *e = parse_expr(p);
            if (match(p, T_COMMA)) {
                /* tuple */
                AstNode *lst = ast_list(p->arena, lparen);
                lst->kind = AST_TUPLE;
                if (lst->u.list.capacity == 0) { lst->u.list.capacity = 4; lst->u.list.items = malloc(4*sizeof(AstNode*)); }
                lst->u.list.items[lst->u.list.count++] = e;
                while (!check(p, T_RPAREN) && !p->had_error) {
                    AstNode *item = parse_expr(p);
                    if (lst->u.list.count >= lst->u.list.capacity) {
                        lst->u.list.capacity *= 2;
                        lst->u.list.items = realloc(lst->u.list.items, lst->u.list.capacity*sizeof(AstNode*));
                    }
                    lst->u.list.items[lst->u.list.count++] = item;
                    if (!match(p, T_COMMA)) break;
                }
                expect(p, T_RPAREN, "')'");
                return lst;
            }
            expect(p, T_RPAREN, "')'");
            return e;
        }
        case T_LBRACKET: {
            advance(p);
            AstNode *lst = ast_list(p->arena, t->loc);
            if (lst->u.list.capacity == 0) { lst->u.list.capacity = 8; lst->u.list.items = malloc(8*sizeof(AstNode*)); }
            if (!check(p, T_RBRACKET)) {
                AstNode *e = parse_expr(p);
                /* List comprehension: [expr for target in iter (if cond)*] */
                if (check(p, T_FOR)) {
                    advance(p);  /* consume 'for' */
                    const SxlToken *vt = expect(p, T_NAME, "name");
                    AstNode *target = ast_name(p->arena, vt->name, vt->name_len, vt->loc);
                    /* support tuple unpacking: for a, b in ... */
                    if (check(p, T_COMMA)) {
                        AstNode *tlist = ast_list(p->arena, vt->loc);
                        if (tlist->u.list.capacity == 0) { tlist->u.list.capacity = 4; tlist->u.list.items = malloc(4*sizeof(AstNode*)); }
                        tlist->u.list.items[tlist->u.list.count++] = target;
                        while (match(p, T_COMMA)) {
                            const SxlToken *nt = expect(p, T_NAME, "name");
                            AstNode *name = ast_name(p->arena, nt->name, nt->name_len, nt->loc);
                            if (tlist->u.list.count >= tlist->u.list.capacity) {
                                tlist->u.list.capacity *= 2;
                                tlist->u.list.items = realloc(tlist->u.list.items, tlist->u.list.capacity*sizeof(AstNode*));
                            }
                            tlist->u.list.items[tlist->u.list.count++] = name;
                        }
                        target = tlist;
                    }
                    expect(p, T_IN, "'in'");
                    AstNode *iter = parse_or(p);
                    AstNode *cond = NULL;
                    if (check(p, T_IF)) {
                        advance(p);
                        cond = parse_or(p);
                    }
                    expect(p, T_RBRACKET, "']'");
                    AstNode *lc = ast_alloc(p->arena, AST_LISTCOMP, t->loc);
                    lc->u.listcomp.expr = e;
                    lc->u.listcomp.target = target;
                    lc->u.listcomp.iter = iter;
                    lc->u.listcomp.cond = cond;
                    lc->u.listcomp.next = NULL;
                    return lc;
                }
                if (lst->u.list.count >= lst->u.list.capacity) {
                    lst->u.list.capacity *= 2;
                    lst->u.list.items = realloc(lst->u.list.items, lst->u.list.capacity*sizeof(AstNode*));
                }
                lst->u.list.items[lst->u.list.count++] = e;
                while (!p->had_error) {
                    if (!match(p, T_COMMA)) break;
                    if (check(p, T_RBRACKET)) break;
                    AstNode *e2 = parse_expr(p);
                    if (lst->u.list.count >= lst->u.list.capacity) {
                        lst->u.list.capacity *= 2;
                        lst->u.list.items = realloc(lst->u.list.items, lst->u.list.capacity*sizeof(AstNode*));
                    }
                    lst->u.list.items[lst->u.list.count++] = e2;
                }
            }
            expect(p, T_RBRACKET, "']'");
            return lst;
        }
        case T_LBRACE: {
            advance(p);
            /* {} is an empty dict (Python semantics); sets use set(). */
            if (check(p, T_RBRACE)) {
                advance(p);
                return ast_dict(p->arena, t->loc);
            }
            /* Parse the first expression, then decide the brace kind:
             * `:` -> dict literal, `for` -> set comprehension, else set. */
            AstNode *first = parse_expr(p);
            if (check(p, T_COLON)) {
                AstNode *d = ast_dict(p->arena, t->loc);
                if (d->u.dict.key_cap == 0) {
                    d->u.dict.key_cap = 8; d->u.dict.keys = malloc(8*sizeof(AstNode*));
                    d->u.dict.val_cap = 8; d->u.dict.vals = malloc(8*sizeof(AstNode*));
                }
                advance(p);  /* ':' */
                AstNode *v = parse_expr(p);
                d->u.dict.keys[d->u.dict.key_count] = first;
                d->u.dict.vals[d->u.dict.val_count] = v;
                d->u.dict.key_count++; d->u.dict.val_count++;
                while (!p->had_error) {
                    if (!match(p, T_COMMA)) break;
                    if (check(p, T_RBRACE)) break;
                    AstNode *k = parse_expr(p);
                    expect(p, T_COLON, "':'");
                    AstNode *v2 = parse_expr(p);
                    if (d->u.dict.key_count >= d->u.dict.key_cap) {
                        d->u.dict.key_cap *= 2; d->u.dict.keys = realloc(d->u.dict.keys, d->u.dict.key_cap*sizeof(AstNode*));
                        d->u.dict.val_cap = d->u.dict.key_cap; d->u.dict.vals = realloc(d->u.dict.vals, d->u.dict.val_cap*sizeof(AstNode*));
                    }
                    d->u.dict.keys[d->u.dict.key_count] = k;
                    d->u.dict.vals[d->u.dict.val_count] = v2;
                    d->u.dict.key_count++; d->u.dict.val_count++;
                }
                expect(p, T_RBRACE, "'}'");
                return d;
            }
            if (check(p, T_FOR)) {
                /* Set comprehension: {expr for target in iter (if cond)*}. */
                advance(p);  /* consume 'for' */
                const SxlToken *vt = expect(p, T_NAME, "name");
                AstNode *target = ast_name(p->arena, vt->name, vt->name_len, vt->loc);
                if (check(p, T_COMMA)) {
                    AstNode *tlist = ast_list(p->arena, vt->loc);
                    if (tlist->u.list.capacity == 0) { tlist->u.list.capacity = 4; tlist->u.list.items = malloc(4*sizeof(AstNode*)); }
                    tlist->u.list.items[tlist->u.list.count++] = target;
                    while (match(p, T_COMMA)) {
                        const SxlToken *nt = expect(p, T_NAME, "name");
                        AstNode *name = ast_name(p->arena, nt->name, nt->name_len, nt->loc);
                        if (tlist->u.list.count >= tlist->u.list.capacity) {
                            tlist->u.list.capacity *= 2;
                            tlist->u.list.items = realloc(tlist->u.list.items, tlist->u.list.capacity*sizeof(AstNode*));
                        }
                        tlist->u.list.items[tlist->u.list.count++] = name;
                    }
                    target = tlist;
                }
                expect(p, T_IN, "'in'");
                AstNode *iter = parse_or(p);
                AstNode *cond = NULL;
                if (check(p, T_IF)) {
                    advance(p);
                    cond = parse_or(p);
                }
                expect(p, T_RBRACE, "'}'");
                AstNode *sc = ast_alloc(p->arena, AST_SETCOMP, t->loc);
                sc->u.listcomp.expr = first;
                sc->u.listcomp.target = target;
                sc->u.listcomp.iter = iter;
                sc->u.listcomp.cond = cond;
                sc->u.listcomp.next = NULL;
                return sc;
            }
            /* Set literal: an AST_LIST-shaped node retagged as AST_SET. */
            AstNode *s = ast_list(p->arena, t->loc);
            s->kind = AST_SET;
            if (s->u.list.capacity == 0) { s->u.list.capacity = 8; s->u.list.items = malloc(8*sizeof(AstNode*)); }
            s->u.list.items[s->u.list.count++] = first;
            while (!p->had_error) {
                if (!match(p, T_COMMA)) break;
                if (check(p, T_RBRACE)) break;
                AstNode *e2 = parse_expr(p);
                if (s->u.list.count >= s->u.list.capacity) {
                    s->u.list.capacity *= 2;
                    s->u.list.items = realloc(s->u.list.items, s->u.list.capacity*sizeof(AstNode*));
                }
                s->u.list.items[s->u.list.count++] = e2;
            }
            expect(p, T_RBRACE, "'}'");
            return s;
        }
        case T_MINUS: case T_PLUS: case T_NOT: case T_TILDE: {
            /* handled by unary parser, but allow here as fallback */
            UnaryOpKind op = UN_NEG;
            if (t->kind == T_PLUS) op = UN_POS;
            else if (t->kind == T_NOT) op = UN_NOT;
            else if (t->kind == T_TILDE) op = UN_BITNOT;
            advance(p);
            AstNode *operand = parse_atom(p);
            return ast_unary(p->arena, op, operand, t->loc);
        }
        default: {
            char buf[128];
            snprintf(buf, sizeof(buf), "Unexpected token '%s' in expression",
                     sxl_tok_kind_name(t->kind));
            parse_error(p, t->loc, buf);
            advance(p);
            return ast_none(p->arena, t->loc);
        }
    }
}

/* Postfix: call, index, attribute access. */
static AstNode *parse_postfix(Parser *p) {
    AstNode *e = parse_atom(p);
    while (true) {
        const SxlToken *t = peek(p);
        if (t->kind == T_LPAREN) {
            advance(p);
            AstNode *call = ast_call(p->arena, e, t->loc);
            if (call->u.call.arg_cap == 0) { call->u.call.arg_cap = 4; call->u.call.args = malloc(4*sizeof(AstNode*)); }
            if (call->u.call.kw_cap == 0) { call->u.call.kw_cap = 4; call->u.call.kwargs = malloc(4*sizeof(AstNode*)); }
            while (!check(p, T_RPAREN) && !p->had_error) {
                /* kwarg? name = expr */
                if (peek(p)->kind == T_NAME && peek_at(p, 1)->kind == T_ASSIGN) {
                    const SxlToken *nt = advance(p);
                    advance(p); /* = */
                    AstNode *v = parse_expr(p);
                    AstNode *kw = ast_alloc(p->arena, AST_KWARG, nt->loc);
                    kw->u.kwarg.key = ast_strdup(p->arena, nt->name, nt->name_len);
                    kw->u.kwarg.key_len = nt->name_len;
                    kw->u.kwarg.value = v;
                    if (call->u.call.kw_count >= call->u.call.kw_cap) {
                        call->u.call.kw_cap *= 2;
                        call->u.call.kwargs = realloc(call->u.call.kwargs, call->u.call.kw_cap*sizeof(AstNode*));
                    }
                    call->u.call.kwargs[call->u.call.kw_count++] = kw;
                } else {
                    AstNode *a = parse_expr(p);
                    if (call->u.call.arg_count >= call->u.call.arg_cap) {
                        call->u.call.arg_cap *= 2;
                        call->u.call.args = realloc(call->u.call.args, call->u.call.arg_cap*sizeof(AstNode*));
                    }
                    call->u.call.args[call->u.call.arg_count++] = a;
                }
                if (!match(p, T_COMMA)) break;
            }
            expect(p, T_RPAREN, "')'");
            e = call;
        } else if (t->kind == T_LBRACKET) {
            advance(p);
            AstNode *idx = NULL;
            AstNode *start = NULL, *stop = NULL, *step = NULL;
            bool is_slice = false;
            if (!check(p, T_COLON)) {
                idx = parse_expr(p);
                /* Comma-separated subscripts: generic type parameters like
                 * Dict[K, V] / Array[T, N] (and, later, multi-dim indexing).
                 * Grouped as a tuple node; the type resolver unpacks it for
                 * multi-parameter generics. */
                if (check(p, T_COMMA)) {
                    AstNode *tup = ast_list(p->arena, t->loc);
                    tup->kind = AST_TUPLE;
                    if (tup->u.list.capacity == 0) {
                        tup->u.list.capacity = 4;
                        tup->u.list.items = malloc(4*sizeof(AstNode*));
                    }
                    tup->u.list.items[tup->u.list.count++] = idx;
                    while (match(p, T_COMMA) && !p->had_error) {
                        AstNode *item = parse_expr(p);
                        if (tup->u.list.count >= tup->u.list.capacity) {
                            tup->u.list.capacity *= 2;
                            tup->u.list.items = realloc(tup->u.list.items,
                                tup->u.list.capacity*sizeof(AstNode*));
                        }
                        tup->u.list.items[tup->u.list.count++] = item;
                    }
                    idx = tup;
                }
            }
            if (match(p, T_COLON)) {
                is_slice = true;
                start = idx; idx = NULL;
                if (!check(p, T_COLON) && !check(p, T_RBRACKET)) stop = parse_expr(p);
                if (match(p, T_COLON)) {
                    if (!check(p, T_RBRACKET)) step = parse_expr(p);
                }
            }
            expect(p, T_RBRACKET, "']'");
            AstNode *n = ast_alloc(p->arena, AST_INDEX, t->loc);
            n->u.index.obj = e;
            n->u.index.index = idx;
            n->u.index.slice_start = start;
            n->u.index.slice_stop = stop;
            n->u.index.slice_step = step;
            n->u.index.is_slice = is_slice;
            e = n;
        } else if (t->kind == T_DOT) {
            advance(p);
            const SxlToken *nt = expect(p, T_NAME, "attribute name");
            e = ast_attr(p->arena, e, nt->name, nt->name_len, t->loc);
        } else break;
    }
    return e;
}

static AstNode *parse_unary(Parser *p) {
    const SxlToken *t = peek(p);
    if (t->kind == T_YIELD) {
        /* v1.37.0-wip: `yield <expr>` / bare `yield` - suspends the
         * generator fiber with the value; resumes with None */
        advance(p);
        AstNode *yv = NULL;
        if (!check(p, T_NEWLINE) && !check(p, T_RPAREN) && !check(p, T_RBRACKET) &&
            !check(p, T_COMMA) && !check(p, T_SEMI) && !check(p, T_COLON) && !check(p, T_EOF))
            yv = parse_expr(p);
        AstNode *yn = ast_alloc(p->arena, AST_YIELD, t->loc);
        yn->u.await_expr.expr = yv;   /* single-expression field, like await */
        return yn;
    }
    if (t->kind == T_AWAIT) {
        /* v1.28.0: `await <expr>` - binds like the other unary prefixes */
        advance(p);
        AstNode *operand = parse_unary(p);
        AstNode *n = ast_alloc(p->arena, AST_AWAIT, t->loc);
        n->u.await_expr.expr = operand;
        return n;
    }
    if (t->kind == T_MINUS || t->kind == T_PLUS || t->kind == T_NOT || t->kind == T_TILDE) {
        UnaryOpKind op = UN_NEG;
        if (t->kind == T_PLUS) op = UN_POS;
        else if (t->kind == T_NOT) op = UN_NOT;
        else if (t->kind == T_TILDE) op = UN_BITNOT;
        advance(p);
        AstNode *operand = parse_unary(p);
        return ast_unary(p->arena, op, operand, t->loc);
    }
    return parse_postfix(p);
}

static AstNode *parse_power(Parser *p) {
    AstNode *base = parse_unary(p);
    if (match(p, T_DSTAR)) {
        AstNode *exp = parse_unary(p);
        return ast_binop(p->arena, BIN_POW, base, exp, base->loc);
    }
    return base;
}

static AstNode *parse_mul(Parser *p) {
    AstNode *l = parse_power(p);
    while (true) {
        const SxlToken *t = peek(p);
        BinOpKind op;
        if (t->kind == T_STAR) op = BIN_MUL;
        else if (t->kind == T_SLASH) op = BIN_DIV;
        else if (t->kind == T_PERCENT) op = BIN_MOD;
        else if (t->kind == T_DSLASH) op = BIN_FLOORDIV;
        else break;
        advance(p);
        AstNode *r = parse_power(p);
        l = ast_binop(p->arena, op, l, r, t->loc);
    }
    return l;
}

static AstNode *parse_add(Parser *p) {
    AstNode *l = parse_mul(p);
    while (true) {
        const SxlToken *t = peek(p);
        BinOpKind op;
        if (t->kind == T_PLUS) op = BIN_ADD;
        else if (t->kind == T_MINUS) op = BIN_SUB;
        else break;
        advance(p);
        AstNode *r = parse_mul(p);
        l = ast_binop(p->arena, op, l, r, t->loc);
    }
    return l;
}

static AstNode *parse_shift(Parser *p) {
    AstNode *l = parse_add(p);
    while (true) {
        const SxlToken *t = peek(p);
        BinOpKind op;
        if (t->kind == T_DLT) op = BIN_SHL;
        else if (t->kind == T_DGT) op = BIN_SHR;
        else break;
        advance(p);
        AstNode *r = parse_add(p);
        l = ast_binop(p->arena, op, l, r, t->loc);
    }
    return l;
}

static AstNode *parse_bitand(Parser *p) {
    AstNode *l = parse_shift(p);
    while (check(p, T_AMP)) {
        const SxlToken *t = advance(p);
        AstNode *r = parse_shift(p);
        l = ast_binop(p->arena, BIN_AND, l, r, t->loc);
    }
    return l;
}
static AstNode *parse_bitxor(Parser *p) {
    AstNode *l = parse_bitand(p);
    while (check(p, T_CARET)) {
        const SxlToken *t = advance(p);
        AstNode *r = parse_bitand(p);
        l = ast_binop(p->arena, BIN_XOR, l, r, t->loc);
    }
    return l;
}
static AstNode *parse_bitor(Parser *p) {
    AstNode *l = parse_bitxor(p);
    while (check(p, T_PIPE)) {
        const SxlToken *t = advance(p);
        AstNode *r = parse_bitxor(p);
        l = ast_binop(p->arena, BIN_OR, l, r, t->loc);
    }
    return l;
}

static AstNode *parse_compare(Parser *p) {
    AstNode *l = parse_bitor(p);
    while (true) {
        const SxlToken *t = peek(p);
        CmpOpKind op;
        switch (t->kind) {
            case T_EQ: op = CMP_EQ; break;
            case T_NE: op = CMP_NE; break;
            case T_LT: op = CMP_LT; break;
            case T_GT: op = CMP_GT; break;
            case T_LE: op = CMP_LE; break;
            case T_GE: op = CMP_GE; break;
            case T_IN: op = CMP_IN; break;
            case T_IS: {
                advance(p);
                if (match(p, T_NOT)) op = CMP_ISNOT;
                else op = CMP_IS;
                AstNode *r = parse_bitor(p);
                l = ast_compare(p->arena, op, l, r, t->loc);
                continue;
            }
            case T_NOT: {
                /* "not in" */
                if (peek_at(p, 1)->kind == T_IN) {
                    advance(p); advance(p);
                    op = CMP_NOTIN;
                    AstNode *r = parse_bitor(p);
                    l = ast_compare(p->arena, op, l, r, t->loc);
                    continue;
                }
                return l;
            }
            default: return l;
        }
        advance(p);
        if (t->kind == T_IN && check(p, T_NOT)) { advance(p); op = CMP_NOTIN; }
        AstNode *r = parse_bitor(p);
        l = ast_compare(p->arena, op, l, r, t->loc);
    }
}

static AstNode *parse_not(Parser *p) {
    if (check(p, T_NOT)) {
        const SxlToken *t = advance(p);
        AstNode *operand = parse_not(p);
        return ast_unary(p->arena, UN_NOT, operand, t->loc);
    }
    return parse_compare(p);
}

static AstNode *parse_and(Parser *p) {
    AstNode *l = parse_not(p);
    while (check(p, T_AND)) {
        const SxlToken *t = advance(p);
        AstNode *r = parse_not(p);
        l = ast_logical(p->arena, false, l, r, t->loc);
    }
    return l;
}

static AstNode *parse_or(Parser *p) {
    AstNode *l = parse_and(p);
    while (check(p, T_OR)) {
        const SxlToken *t = advance(p);
        AstNode *r = parse_and(p);
        l = ast_logical(p->arena, true, l, r, t->loc);
    }
    return l;
}

static AstNode *parse_test(Parser *p) {
    /* lambda params: body  (no return keyword) */
    if (check(p, T_NAME) && strncmp(peek(p)->name, "lambda", 6) == 0 && peek(p)->name_len == 6) {
        SxlLoc loc = advance(p)->loc;  /* consume 'lambda' */
        AstNode *n = ast_alloc(p->arena, AST_LAMBDA, loc);
        n->u.lambda.param_cap = 4;
        n->u.lambda.params = malloc(4 * sizeof(char *));
        n->u.lambda.defaults = malloc(4 * sizeof(AstNode *));
        /* parse parameter list (no parens) until ':' */
        if (!check(p, T_COLON)) {
            while (true) {
                const SxlToken *t = expect(p, T_NAME, "parameter name");
                AstNode *def = NULL;
                if (match(p, T_ASSIGN)) def = parse_expr(p);
                if (n->u.lambda.param_count >= n->u.lambda.param_cap) {
                    n->u.lambda.param_cap *= 2;
                    n->u.lambda.params = realloc(n->u.lambda.params, n->u.lambda.param_cap * sizeof(char *));
                    n->u.lambda.defaults = realloc(n->u.lambda.defaults, n->u.lambda.param_cap * sizeof(AstNode *));
                }
                n->u.lambda.params[n->u.lambda.param_count] = ast_strdup(p->arena, t->name, t->name_len);
                n->u.lambda.defaults[n->u.lambda.param_count] = def;
                n->u.lambda.param_count++;
                if (!match(p, T_COMMA)) break;
            }
        }
        expect(p, T_COLON, "':'");
        n->u.lambda.body = parse_test(p);
        return n;
    }
    AstNode *cond = parse_or(p);
    if (match(p, T_IF)) {
        AstNode *test = parse_or(p);
        expect(p, T_ELSE, "'else'");
        AstNode *else_branch = parse_test(p);
        AstNode *n = ast_alloc(p->arena, AST_TERNARY, cond->loc);
        n->u.ternary.cond = test;
        n->u.ternary.then_branch = cond;
        n->u.ternary.else_branch = else_branch;
        return n;
    }
    return cond;
}

static AstNode *parse_expr(Parser *p) {
    return parse_test(p);
}

/* ---------- top-level ---------- */

SxlParseResult sxl_parse(const SxlToken *tokens, size_t count, const char *file) {
    Parser p = {0};
    p.toks = tokens;
    p.count = count;
    p.arena = NULL;  /* will own via result */
    p.file = file;

    SxlParseResult result = {0};
    ast_arena_init(&result.arena);
    p.arena = &result.arena;

    AstBlock *prog = ast_block_new(p.arena);
    result.program = prog;

    while (p.pos < p.count && !p.had_error) {
        skip_newlines(&p);
        if (peek(&p)->kind == T_EOF) break;
        AstNode *s = parse_statement(&p);
        if (s) ast_block_push(p.arena, prog, s);
        /* consume trailing newlines / semicolons */
        while (match(&p, T_NEWLINE) || match(&p, T_SEMI)) ;
    }

    result.error = p.error;
    if (p.had_error && !result.error.message) {
        result.error.message = strdup("Parse error");
    }
    return result;
}

void sxl_parse_free(SxlParseResult *r) {
    if (!r) return;
    /* Free per-node auxiliary mallocs (lists, dicts, params, etc.) that the
     * arena does not own. The arena frees the nodes themselves. */
    /* This is best-effort; for a CLI run we just leak and exit. To avoid
     * spending pages of code on cleanup, we only free the arena and error. */
    free(r->error.message);
    r->error.message = NULL;
    ast_arena_free(&r->arena);
    r->program = NULL;
}
