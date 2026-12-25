/*
 * SXL - Lexer
 *
 * Turns SX Lang source text into a stream of tokens. The lexer is deliberately
 * hand-written (no regex, no flex) so it stays a single self-contained C file
 * with no build dependencies. It supports:
 *
 *   - Indentation-significant blocks (Python-style). The lexer emits INDENT
 *     and DEDENT tokens by tracking a stack of indentation levels, so the
 *     parser never has to look at whitespace again.
 *   - All numeric literal forms: decimal, hex (0x), binary (0b), octal (0o),
 *     floats with exponents, and a trailing underscore separator (1_000_000).
 *   - String literals with double or single quotes and the common escape
 *     sequences (\n, \t, \", \\, \0, \xNN, \uNNNN).
 *   - Line and column tracking for every token, used by error messages.
 *   - Single-line (#) comments.
 *
 * The design is a single forward scan with one character of lookahead, plus a
 * small indent stack. It is O(n) in the source length and allocates tokens in
 * a growable array owned by the caller.
 */
#ifndef SXL_LEXER_H
#define SXL_LEXER_H

#include "common.h"

/* Token kinds. Ordering is grouped: literals, operators, keywords, structural. */
typedef enum {
    T_EOF,          /* end of file                                  */
    T_NEWLINE,      /* logical end of a non-blank, non-comment line */
    T_INDENT,       /* one or more levels deeper than previous line */
    T_DEDENT,       /* one or more levels shallower                 */
    T_INT,          /* integer literal                              */
    T_FLOAT,        /* floating point literal                       */
    T_STRING,       /* string literal                               */
    T_FSTRING,      /* f-string literal (raw template text)         */
    T_TRUE,         /* keyword True                                 */
    T_FALSE,        /* keyword False                                */
    T_NONE,         /* keyword None                                 */
    T_AND,          /* keyword and                                  */
    T_OR,           /* keyword or                                   */
    T_NOT,          /* keyword not                                  */
    T_IF,           /* keyword if                                   */
    T_ELIF,         /* keyword elif                                 */
    T_ELSE,         /* keyword else                                 */
    T_FOR,          /* keyword for                                  */
    T_WHILE,        /* keyword while                                */
    T_IN,           /* keyword in                                   */
    T_DEF,          /* keyword def                                  */
    T_RETURN,       /* keyword return                               */
    T_CLASS,        /* keyword class                                */
    T_IMPORT,       /* keyword import                               */
    T_FROM,         /* keyword from                                 */
    T_AS,           /* keyword as                                   */
    T_PASS,         /* keyword pass                                 */
    T_BREAK,        /* keyword break                                */
    T_CONTINUE,     /* keyword continue                             */
    T_YIELD,        /* keyword yield (generator suspension)         */
    T_ASYNC,        /* keyword async                                */
    T_AWAIT,        /* keyword await                                */
    T_TRY,          /* keyword try                                  */
    T_EXCEPT,       /* keyword except                               */
    T_FINALLY,      /* keyword finally                              */
    T_RAISE,        /* keyword raise                                */
    T_WITH,         /* keyword with                                 */
    T_IS,           /* keyword is                                   */
    T_GLOBAL,       /* keyword global                               */
    T_NONLOCAL,     /* keyword nonlocal                             */
    T_DEL,          /* keyword del (ownership/move)                 */
    T_MOVE,         /* keyword move (explicit move expr)            */
    T_NAME,         /* identifier                                   */
    T_LPAREN,       /* (                                            */
    T_RPAREN,       /* )                                            */
    T_LBRACKET,     /* [                                            */
    T_RBRACKET,     /* ]                                            */
    T_LBRACE,       /* {                                            */
    T_RBRACE,       /* }                                            */
    T_COMMA,        /* ,                                            */
    T_COLON,        /* :                                            */
    T_DOT,          /* .                                            */
    T_SEMI,         /* ; (accepted but semantically ignored)        */
    T_ASSIGN,       /* =                                            */
    T_PLUS,         /* +                                            */
    T_MINUS,        /* -                                            */
    T_STAR,         /* *                                            */
    T_SLASH,        /* /                                            */
    T_PERCENT,      /* %                                            */
    T_DSTAR,        /* **                                           */
    T_DSLASH,       /* //                                           */
    T_EQ,           /* ==                                           */
    T_NE,           /* !=                                           */
    T_LT,           /* <                                            */
    T_GT,           /* >                                            */
    T_LE,           /* <=                                           */
    T_GE,           /* >=                                           */
    T_PLUSEQ,       /* +=                                           */
    T_MINUSEQ,      /* -=                                           */
    T_STAREQ,       /* *=                                           */
    T_SLASHEQ,      /* /=                                           */
    T_DSLASHEQ,     /* //=                                          */
    T_PERCENTEQ,    /* %=                                           */
    T_DSTAREQ,      /* **=                                          */
    T_ARROW,        /* ->                                           */
    T_AMP,          /* &                                            */
    T_PIPE,         /* |                                            */
    T_CARET,        /* ^                                            */
    T_TILDE,        /* ~                                            */
    T_DLT,          /* <<                                           */
    T_DGT,          /* >>                                           */
    T_AT,           /* @                                            */
    T_BANG,         /* !                                            */
    T_QUESTION,     /* ?                                            */
    T_DCOLON,       /* ::                                           */
} SxlTokKind;

typedef struct {
    SxlTokKind kind;
    SxlLoc     loc;
    /* Literal payload. For T_INT we store the value in ival (and is_float=0),
     * for T_FLOAT in fval, for T_STRING in str (owned by the token array),
     * for T_NAME/keywords in name (not owned - points into the source). */
    sxl_i64 ival;
    sxl_f64 fval;
    char   *str;
    bool    is_big;   /* v1.37.0-wip: T_INT whose value overflows i64 -
                           str holds the decimal digit text (owned) */
    size_t  len;       /* string length, not counting NUL */
    const char *name;  /* identifier text, NUL-terminated in source */
    size_t name_len;
} SxlToken;

typedef struct {
    SxlToken *items;
    size_t    count;
    size_t    capacity;
} SxlTokenArray;

/* Result of lexing. On success tokens holds the stream and error is NULL.
 * On failure error is a heap string the caller must free. */
typedef struct {
    SxlTokenArray tokens;
    char *error;     /* NULL on success */
    SxlLoc error_loc;
} SxlLexResult;

/* Lex a source buffer. file_name is copied by reference into token locations
 * and must outlive the tokens. The caller owns the result and must call
 * sxl_lex_free on it. */
SxlLexResult sxl_lex(const char *source, const char *file_name);

/* Release all memory owned by a lex result. */
void sxl_lex_free(SxlLexResult *r);

/* Human-readable name for a token kind, used in error messages. */
const char *sxl_tok_kind_name(SxlTokKind k);

#endif /* SXL_LEXER_H */
