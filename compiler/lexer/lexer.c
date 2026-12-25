/*
 * SXL - Lexer implementation.
 *
 * See lexer.h for the design overview. This file is a single forward scan.
 * The tricky parts are:
 *
 *   - Indentation handling. At the start of each logical line we compute the
 *     current indentation in columns (tabs are not allowed as indentation -
 *     mixing tabs and spaces is a classic source of bugs, so we reject them
 *     with a clear error). We compare against an indent stack and emit zero
 *     or more INDENT/DEDENT tokens.
 *   - Implicit line continuation inside (), [] and {} brackets. While the
 *     bracket depth is > 0, newlines are skipped rather than emitted.
 *   - String escape decoding. We decode the common escapes here so the
 *     parser and evaluator never see a backslash.
 */
#include "lexer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>

typedef struct {
    const char *src;
    size_t      len;
    size_t      pos;
    int         line;
    int         col;
    const char *file;

    int  indent_stack[256];
    int  indent_top;
    int  paren_depth;       /* (), [], {} combined depth */
    bool at_line_start;     /* true if next char begins a logical line */
    bool pending_newline;   /* emit a NEWLINE before next INDENT/DEDENT? */

    SxlTokenArray *out;
    char          *error;
    SxlLoc         error_loc;
} Lexer;

static void lex_error(Lexer *lx, const char *msg) {
    if (!lx->error) {
        lx->error = strdup(msg);
        lx->error_loc = SXL_LOC_HERE(lx->file, lx->line, lx->col);
    }
}

static char peek(Lexer *lx) {
    return lx->pos < lx->len ? lx->src[lx->pos] : '\0';
}
static char peek2(Lexer *lx) {
    return lx->pos + 1 < lx->len ? lx->src[lx->pos + 1] : '\0';
}
static char advance(Lexer *lx) {
    char c = lx->src[lx->pos++];
    if (c == '\n') { lx->line++; lx->col = 1; }
    else { lx->col++; }
    return c;
}

static void push_tok(Lexer *lx, SxlToken t) {
    sxl_da_push(lx->out, t);
}

static bool is_ident_start(char c) {
    return (c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
}
static bool is_ident(char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

/* Map an identifier to a keyword token kind, or T_NAME if it is not a
 * reserved word. */
static SxlTokKind keyword_lookup(const char *s, size_t n) {
    /* A small table-driven lookup keeps this O(n) but with tiny n. */
    static const struct { const char *kw; SxlTokKind k; } table[] = {
        {"True", T_TRUE}, {"False", T_FALSE}, {"None", T_NONE},
        {"and", T_AND}, {"or", T_OR}, {"not", T_NOT},
        {"if", T_IF}, {"elif", T_ELIF}, {"else", T_ELSE},
        {"for", T_FOR}, {"while", T_WHILE}, {"in", T_IN},
        {"def", T_DEF}, {"return", T_RETURN}, {"class", T_CLASS},
        {"import", T_IMPORT}, {"from", T_FROM}, {"as", T_AS},
        {"pass", T_PASS}, {"break", T_BREAK}, {"continue", T_CONTINUE},
        {"async", T_ASYNC}, {"await", T_AWAIT}, {"yield", T_YIELD},
        {"try", T_TRY}, {"except", T_EXCEPT}, {"finally", T_FINALLY},
        {"raise", T_RAISE}, {"with", T_WITH}, {"is", T_IS},
        {"global", T_GLOBAL}, {"nonlocal", T_NONLOCAL},
        {"del", T_DEL}, {"move", T_MOVE},
        {NULL, T_NAME}
    };
    for (size_t i = 0; table[i].kw; i++) {
        size_t kl = strlen(table[i].kw);
        if (kl == n && memcmp(s, table[i].kw, n) == 0) return table[i].k;
    }
    return T_NAME;
}

/* Decode a string literal starting at lx->pos (which points at the opening
 * quote). Writes the decoded bytes into a fresh heap buffer and stores it on
 * the emitted token. Supports both ' and " and triple-quoted forms. */
static void lex_string(Lexer *lx) {
    char quote = advance(lx); /* consume opening quote */
    bool triple = (peek(lx) == quote && peek2(lx) == quote);
    if (triple) { advance(lx); advance(lx); }

    /* We grow a buffer as we decode. */
    size_t cap = 16, len = 0;
    char *buf = malloc(cap);

    while (true) {
        char c = peek(lx);
        if (c == '\r') { advance(lx); continue; } /* normalize CRLF sources */
        if (c == '\0') { lex_error(lx, "Unterminated string literal"); free(buf); return; }
        if (!triple && c == '\n') { lex_error(lx, "Unterminated string literal"); free(buf); return; }
        if (c == quote) {
            if (triple) {
                if (peek2(lx) == quote && lx->pos + 2 < lx->len && lx->src[lx->pos+2] == quote) {
                    advance(lx); advance(lx); advance(lx);
                    break;
                }
            } else {
                advance(lx);
                break;
            }
        }
        if (c == '\\') {
            advance(lx);
            char e = advance(lx);
            char dec = e;
            switch (e) {
                case 'n': dec = '\n'; break;
                case 't': dec = '\t'; break;
                case 'r': dec = '\r'; break;
                case '\\': dec = '\\'; break;
                case '\'': dec = '\''; break;
                case '"': dec = '"'; break;
                case '0': dec = '\0'; break;
                case 'a': dec = '\a'; break;
                case 'b': dec = '\b'; break;
                case 'f': dec = '\f'; break;
                case 'v': dec = '\v'; break;
                case 'x': {
                    char h1 = advance(lx);
                    char h2 = advance(lx);
                    char hex[3] = {h1, h2, 0};
                    dec = (char)strtol(hex, NULL, 16);
                    break;
                }
                case 'u': {
                    /* Decode 4 hex digits into a UTF-8 sequence. */
                    char hex[5];
                    for (int i = 0; i < 4; i++) hex[i] = advance(lx);
                    hex[4] = 0;
                    unsigned cp = (unsigned)strtoul(hex, NULL, 16);
                    if (len + 4 >= cap) { cap = cap*2 + 4; buf = realloc(buf, cap); }
                    if (cp < 0x80) {
                        buf[len++] = (char)cp;
                    } else if (cp < 0x800) {
                        buf[len++] = (char)(0xC0 | (cp >> 6));
                        buf[len++] = (char)(0x80 | (cp & 0x3F));
                    } else {
                        buf[len++] = (char)(0xE0 | (cp >> 12));
                        buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        buf[len++] = (char)(0x80 | (cp & 0x3F));
                    }
                    continue;
                }
                case '\n': continue; /* line continuation */
                case '\r': continue; /* CRLF line continuation */
                default: dec = e; break;
            }
            if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
            buf[len++] = dec;
        } else {
            if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
            buf[len++] = advance(lx);
        }
    }

    buf[len] = '\0';
    SxlToken t = {0};
    t.kind = T_STRING;
    t.loc = SXL_LOC_HERE(lx->file, lx->line, lx->col);
    t.str = buf;
    t.len = len;
    push_tok(lx, t);
}

/* Lex an f-string template. Called with lx positioned on the `f` prefix and
 * the opening quote directly ahead. The template text is stored RAW (escapes
 * and {{ / }} untouched); the parser splits it into literal parts and
 * embedded expressions. */
static void lex_fstring(Lexer *lx) {
    /* NOTE: the `f` prefix has already been consumed by the identifier
     * scanner; lx sits on the opening quote. */
    char quote = advance(lx);  /* consume opening quote */
    size_t cap = 32, len = 0;
    char *buf = malloc(cap);
    while (true) {
        char c = peek(lx);
        if (c == '\r') { advance(lx); continue; } /* normalize CRLF sources */
        if (c == '\0' || c == '\n') {
            lex_error(lx, "Unterminated f-string literal");
            free(buf);
            return;
        }
        if (c == quote) { advance(lx); break; }
        if (c == '\\') {
            /* keep escapes raw for the parser's literal parts */
            if (len + 2 >= cap) { cap *= 2; buf = realloc(buf, cap); }
            buf[len++] = advance(lx);
            if (peek(lx) == '\0') break;
            if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
            buf[len++] = advance(lx);
            continue;
        }
        if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
        buf[len++] = advance(lx);
    }
    buf[len] = '\0';
    SxlToken t = {0};
    t.kind = T_FSTRING;
    t.loc = SXL_LOC_HERE(lx->file, lx->line, lx->col);
    t.str = buf;
    t.len = len;
    push_tok(lx, t);
}

/* Parse a numeric literal. Handles int (dec/hex/bin/oct) and float. */
static void lex_number(Lexer *lx) {
    size_t start = lx->pos;
    bool is_float = false;

    if (peek(lx) == '0' && (peek2(lx) == 'x' || peek2(lx) == 'X')) {
        advance(lx); advance(lx);
        while (isxdigit(peek(lx)) || peek(lx) == '_') advance(lx);
        char *end;
        sxl_i64 v = strtoll(lx->src + start, &end, 16);
        SxlToken t = {0};
        t.kind = T_INT; t.ival = v;
        t.loc = SXL_LOC_HERE(lx->file, lx->line, lx->col);
        lx->pos = (size_t)(end - lx->src);
        push_tok(lx, t);
        return;
    }
    if (peek(lx) == '0' && (peek2(lx) == 'b' || peek2(lx) == 'B')) {
        advance(lx); advance(lx);
        while (peek(lx) == '0' || peek(lx) == '1' || peek(lx) == '_') advance(lx);
        char *end;
        sxl_i64 v = strtoll(lx->src + start + 2, &end, 2);
        SxlToken t = {0};
        t.kind = T_INT; t.ival = v;
        t.loc = SXL_LOC_HERE(lx->file, lx->line, lx->col);
        lx->pos = (size_t)(end - lx->src) + 2;
        push_tok(lx, t);
        return;
    }
    if (peek(lx) == '0' && (peek2(lx) == 'o' || peek2(lx) == 'O')) {
        advance(lx); advance(lx);
        while ((peek(lx) >= '0' && peek(lx) <= '7') || peek(lx) == '_') advance(lx);
        char *end;
        sxl_i64 v = strtoll(lx->src + start + 2, &end, 8);
        SxlToken t = {0};
        t.kind = T_INT; t.ival = v;
        t.loc = SXL_LOC_HERE(lx->file, lx->line, lx->col);
        lx->pos = (size_t)(end - lx->src) + 2;
        push_tok(lx, t);
        return;
    }

    /* Decimal int or float. */
    while (isdigit(peek(lx)) || peek(lx) == '_') advance(lx);
    if (peek(lx) == '.' && !is_ident_start(peek2(lx))) {
        is_float = true;
        advance(lx);
        while (isdigit(peek(lx)) || peek(lx) == '_') advance(lx);
    }
    if (peek(lx) == 'e' || peek(lx) == 'E') {
        is_float = true;
        advance(lx);
        if (peek(lx) == '+' || peek(lx) == '-') advance(lx);
        while (isdigit(peek(lx))) advance(lx);
    }
    /* type suffixes: ignore i32/i64 etc as a hint (parsed by type checker) */
    size_t end = lx->pos;
    char *tmp = malloc(end - start + 1);
    size_t j = 0;
    for (size_t i = start; i < end; i++) {
        if (lx->src[i] != '_') tmp[j++] = lx->src[i];
    }
    tmp[j] = 0;
    SxlToken t = {0};
    t.loc = SXL_LOC_HERE(lx->file, lx->line, lx->col);
    if (is_float) {
        t.kind = T_FLOAT;
        t.fval = strtod(tmp, NULL);
    } else {
        /* v1.37.0-wip: an integer literal that does not fit i64 becomes a
         * big-integer token - the digit text rides in str (like T_STRING,
         * owned by the token array) and the parser stores it verbatim.
         * Python-parity: 1267650600228229401496703205376 is an exact int. */
        errno = 0;
        sxl_i64 v = strtoll(tmp, NULL, 10);
        if (errno == ERANGE) {
            t.kind = T_INT;
            t.is_big = true;
            t.ival = 0;
            t.str = strdup(tmp);
        } else {
            t.kind = T_INT;
            t.ival = v;
        }
    }
    free(tmp);
    push_tok(lx, t);
}

/* Process the whitespace and comments at the start of a logical line, and
 * emit any INDENT/DEDENT tokens needed. Returns false on error. */
static bool handle_line_start(Lexer *lx) {
    /* Count indentation columns. Only spaces are allowed for indentation. */
    int indent = 0;
    while (true) {
        char c = peek(lx);
        if (c == ' ') { indent++; advance(lx); }
        else if (c == '\t') {
            lex_error(lx, "Tabs are not allowed for indentation; use spaces");
            return false;
        } else break;
    }
    /* Blank line or comment-only line: skip without affecting indent state. */
    char c = peek(lx);
    if (c == '\n' || c == '\r' || c == '\0' || c == '#') {
        /* consume rest of line */
        while (peek(lx) && peek(lx) != '\n') advance(lx);
        return true;
    }

    int cur = lx->indent_stack[lx->indent_top];
    if (indent > cur) {
        if (lx->indent_top >= 255) { lex_error(lx, "Indentation too deep"); return false; }
        lx->indent_stack[++lx->indent_top] = indent;
        SxlToken t = {0};
        t.kind = T_INDENT;
        t.loc = SXL_LOC_HERE(lx->file, lx->line, 1);
        push_tok(lx, t);
    } else if (indent < cur) {
        while (lx->indent_top > 0 && lx->indent_stack[lx->indent_top] > indent) {
            lx->indent_top--;
            SxlToken t = {0};
            t.kind = T_DEDENT;
            t.loc = SXL_LOC_HERE(lx->file, lx->line, 1);
            push_tok(lx, t);
        }
        if (lx->indent_stack[lx->indent_top] != indent) {
            lex_error(lx, "Inconsistent indentation");
            return false;
        }
    }
    return true;
}

SxlLexResult sxl_lex(const char *source, const char *file_name) {
    Lexer lx = {0};
    lx.src = source;
    lx.len = strlen(source);
    lx.pos = 0;
    lx.line = 1;
    lx.col = 1;
    lx.file = file_name;
    lx.indent_stack[0] = 0;
    lx.indent_top = 0;
    lx.paren_depth = 0;
    lx.at_line_start = true;

    SxlLexResult result = {0};
    lx.out = &result.tokens;

    while (lx.pos < lx.len && !lx.error) {
        if (lx.at_line_start && lx.paren_depth == 0) {
            if (!handle_line_start(&lx)) break;
            lx.at_line_start = false;
            if (lx.pos >= lx.len) break;
            /* handle_line_start may have consumed a blank/comment line */
            char c = peek(&lx);
            if (c == '\n') { advance(&lx); lx.at_line_start = true; continue; }
            if (c == '\0') break;
            continue;
        }

        char c = peek(&lx);

        /* Skip spaces, tabs and CR between tokens (CR: CRLF sources). */
        if (c == ' ' || c == '\t' || c == '\r') { advance(&lx); continue; }
        if (c == '#') {
            while (peek(&lx) && peek(&lx) != '\n') advance(&lx);
            continue;
        }
        if (c == '\\' && peek2(&lx) == '\n') {
            advance(&lx); advance(&lx);
            continue;
        }
        if (c == '\n') {
            advance(&lx);
            if (lx.paren_depth == 0) {
                /* emit NEWLINE only if last token is not already NEWLINE/INDENT/DEDENT */
                size_t n = lx.out->count;
                if (n > 0) {
                    SxlTokKind k = lx.out->items[n-1].kind;
                    if (k != T_NEWLINE && k != T_INDENT && k != T_DEDENT && k != T_EOF) {
                        SxlToken t = {0};
                        t.kind = T_NEWLINE;
                        t.loc = SXL_LOC_HERE(lx.file, lx.line, 1);
                        push_tok(&lx, t);
                    }
                }
                lx.at_line_start = true;
            }
            continue;
        }

        /* Line continuation: backslash-newline. */
        if (c == '\\') { advance(&lx); continue; }

        SxlLoc loc = SXL_LOC_HERE(lx.file, lx.line, lx.col);

        if (isdigit(c) || (c == '.' && isdigit(peek2(&lx)))) {
            lex_number(&lx);
            continue;
        }
        if (is_ident_start(c)) {
            size_t s = lx.pos;
            while (is_ident(peek(&lx))) advance(&lx);
            size_t n = lx.pos - s;
            /* f-string prefix: f"..." or f'...' */
            if (n == 1 && (peek(&lx) == '"' || peek(&lx) == '\'')) {
                lex_fstring(&lx);
                continue;
            }
            SxlToken t = {0};
            t.kind = keyword_lookup(lx.src + s, n);
            t.loc = loc;
            t.name = lx.src + s;
            t.name_len = n;
            push_tok(&lx, t);
            continue;
        }
        if (c == '"' || c == '\'') {
            lex_string(&lx);
            continue;
        }

        /* Operators and punctuation. */
        char nx = peek2(&lx);
        #define TT(kk) do { SxlToken t = {0}; t.kind = (kk); t.loc = loc; push_tok(&lx, t); } while (0)
        /* TT2 emits a two-character token and continues the main for-loop.
         * We use a plain block (not do-while) so `continue` targets the
         * enclosing for-loop rather than an inner do-while(0). */
        #define TT2(kk) { advance(&lx); advance(&lx); SxlToken t = {0}; t.kind = (kk); t.loc = loc; push_tok(&lx, t); continue; }

        switch (c) {
            case '(': advance(&lx); lx.paren_depth++; TT(T_LPAREN); continue;
            case ')': advance(&lx); if (lx.paren_depth>0) lx.paren_depth--; TT(T_RPAREN); continue;
            case '[': advance(&lx); lx.paren_depth++; TT(T_LBRACKET); continue;
            case ']': advance(&lx); if (lx.paren_depth>0) lx.paren_depth--; TT(T_RBRACKET); continue;
            case '{': advance(&lx); lx.paren_depth++; TT(T_LBRACE); continue;
            case '}': advance(&lx); if (lx.paren_depth>0) lx.paren_depth--; TT(T_RBRACE); continue;
            case ',': advance(&lx); TT(T_COMMA); continue;
            case ':':
                /* `::` used to lex as one token, but that breaks slices like
                 * s[::-1]. Colons are now always single tokens. */
                advance(&lx); TT(T_COLON); continue;
            case '.': advance(&lx); TT(T_DOT); continue;
            case ';': advance(&lx); TT(T_SEMI); continue;
            case '@': advance(&lx); TT(T_AT); continue;
            case '?': advance(&lx); TT(T_QUESTION); continue;
            case '~': advance(&lx); TT(T_TILDE); continue;
            case '!':
                if (nx == '=') TT2(T_NE);
                advance(&lx); TT(T_BANG); continue;
            case '=':
                if (nx == '=') TT2(T_EQ);
                advance(&lx); TT(T_ASSIGN); continue;
            case '<':
                if (nx == '<') TT2(T_DLT);
                if (nx == '=') TT2(T_LE);
                advance(&lx); TT(T_LT); continue;
            case '>':
                if (nx == '>') TT2(T_DGT);
                if (nx == '=') TT2(T_GE);
                advance(&lx); TT(T_GT); continue;
            case '+':
                if (nx == '=') TT2(T_PLUSEQ);
                advance(&lx); TT(T_PLUS); continue;
            case '-':
                if (nx == '=') TT2(T_MINUSEQ);
                if (nx == '>') TT2(T_ARROW);
                advance(&lx); TT(T_MINUS); continue;
            case '*':
                /* peek() is the CURRENT char, peek2() the NEXT one: after
                 * consuming the first '*', the '=' check must use peek2()
                 * (v1.34.0 fix - '**=' never lexed before, the '=' came
                 * out as a separate T_ASSIGN and broke the parser). */
                if (nx == '*') {
                    advance(&lx);
                    if (peek2(&lx) == '=') { advance(&lx); advance(&lx); TT(T_DSTAREQ); }
                    else { advance(&lx); TT(T_DSTAR); }
                    continue;
                }
                if (nx == '=') TT2(T_STAREQ);
                advance(&lx); TT(T_STAR); continue;
            case '/':
                if (nx == '/') {
                    advance(&lx);
                    if (peek2(&lx) == '=') { advance(&lx); advance(&lx); TT(T_DSLASHEQ); }
                    else { advance(&lx); TT(T_DSLASH); }
                    continue;
                }
                if (nx == '=') TT2(T_SLASHEQ);
                advance(&lx); TT(T_SLASH); continue;
            case '%':
                if (nx == '=') TT2(T_PERCENTEQ);
                advance(&lx); TT(T_PERCENT); continue;
            case '&': advance(&lx); TT(T_AMP); continue;
            case '|': advance(&lx); TT(T_PIPE); continue;
            case '^': advance(&lx); TT(T_CARET); continue;
            default:
                lex_error(&lx, "Unexpected character");
                break;
        }
        #undef TT
        #undef TT2
    }

    /* Flush a final NEWLINE if needed, then DEDENT back to level 0. */
    if (!lx.error) {
        size_t n = lx.out->count;
        if (n > 0) {
            SxlTokKind k = lx.out->items[n-1].kind;
            if (k != T_NEWLINE && k != T_EOF) {
                SxlToken t = {0};
                t.kind = T_NEWLINE;
                t.loc = SXL_LOC_HERE(lx.file, lx.line, 1);
                push_tok(&lx, t);
            }
        }
        while (lx.indent_top > 0) {
            lx.indent_top--;
            SxlToken t = {0};
            t.kind = T_DEDENT;
            t.loc = SXL_LOC_HERE(lx.file, lx.line, 1);
            push_tok(&lx, t);
        }
        SxlToken t = {0};
        t.kind = T_EOF;
        t.loc = SXL_LOC_HERE(lx.file, lx.line, 1);
        push_tok(&lx, t);
    }

    result.error = lx.error;
    result.error_loc = lx.error_loc;
    return result;
}

void sxl_lex_free(SxlLexResult *r) {
    if (!r) return;
    for (size_t i = 0; i < r->tokens.count; i++) {
        free(r->tokens.items[i].str);
    }
    sxl_da_free(&r->tokens);
    free(r->error);
    r->error = NULL;
}

const char *sxl_tok_kind_name(SxlTokKind k) {
    switch (k) {
        case T_EOF: return "end of file";
        case T_NEWLINE: return "newline";
        case T_INDENT: return "indent";
        case T_DEDENT: return "dedent";
        case T_INT: return "integer";
        case T_FLOAT: return "float";
        case T_STRING: return "string";
        case T_FSTRING: return "f-string";
        case T_NAME: return "name";
        case T_TRUE: return "True";
        case T_FALSE: return "False";
        case T_NONE: return "None";
        case T_IF: return "if";
        case T_ELIF: return "elif";
        case T_ELSE: return "else";
        case T_FOR: return "for";
        case T_WHILE: return "while";
        case T_IN: return "in";
        case T_DEF: return "def";
        case T_RETURN: return "return";
        case T_CLASS: return "class";
        case T_IMPORT: return "import";
        case T_PASS: return "pass";
        case T_BREAK: return "break";
        case T_CONTINUE: return "continue";
        case T_DEL: return "del";
        case T_MOVE: return "move";
        case T_LPAREN: return "(";
        case T_RPAREN: return ")";
        case T_LBRACKET: return "[";
        case T_RBRACKET: return "]";
        case T_LBRACE: return "{";
        case T_RBRACE: return "}";
        case T_COMMA: return ",";
        case T_COLON: return ":";
        case T_DOT: return ".";
        case T_ASSIGN: return "=";
        case T_PLUS: return "+";
        case T_MINUS: return "-";
        case T_STAR: return "*";
        case T_SLASH: return "/";
        case T_PERCENT: return "%";
        case T_DSTAR: return "**";
        case T_DSLASH: return "//";
        case T_EQ: return "==";
        case T_NE: return "!=";
        case T_LT: return "<";
        case T_GT: return ">";
        case T_LE: return "<=";
        case T_GE: return ">=";
        case T_ARROW: return "->";
        default: return "token";
    }
}
