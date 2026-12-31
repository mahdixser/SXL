#ifndef SXL_LEXER_H
#define SXL_LEXER_H

#include "common.h"

typedef enum {
    T_EOF,
    T_NEWLINE,
    T_INDENT,
    T_DEDENT,
    T_INT,
    T_FLOAT,
    T_STRING,
    T_FSTRING,
    T_TRUE,
    T_FALSE,
    T_NONE,
    T_AND,
    T_OR,
    T_NOT,
    T_IF,
    T_ELIF,
    T_ELSE,
    T_FOR,
    T_WHILE,
    T_IN,
    T_DEF,
    T_RETURN,
    T_CLASS,
    T_IMPORT,
    T_FROM,
    T_AS,
    T_PASS,
    T_BREAK,
    T_CONTINUE,
    T_YIELD,
    T_ASYNC,
    T_AWAIT,
    T_TRY,
    T_EXCEPT,
    T_FINALLY,
    T_RAISE,
    T_WITH,
    T_IS,
    T_GLOBAL,
    T_NONLOCAL,
    T_DEL,
    T_MOVE,
    T_NAME,
    T_LPAREN,
    T_RPAREN,
    T_LBRACKET,
    T_RBRACKET,
    T_LBRACE,
    T_RBRACE,
    T_COMMA,
    T_COLON,
    T_DOT,
    T_SEMI,
    T_ASSIGN,
    T_PLUS,
    T_MINUS,
    T_STAR,
    T_SLASH,
    T_PERCENT,
    T_DSTAR,
    T_DSLASH,
    T_EQ,
    T_NE,
    T_LT,
    T_GT,
    T_LE,
    T_GE,
    T_PLUSEQ,
    T_MINUSEQ,
    T_STAREQ,
    T_SLASHEQ,
    T_DSLASHEQ,
    T_PERCENTEQ,
    T_DSTAREQ,
    T_ARROW,
    T_AMP,
    T_PIPE,
    T_CARET,
    T_TILDE,
    T_DLT,
    T_DGT,
    T_AT,
    T_BANG,
    T_QUESTION,
    T_DCOLON,
} SxlTokKind;

typedef struct {
    SxlTokKind kind;
    SxlLoc     loc;
    sxl_i64 ival;
    sxl_f64 fval;
    char   *str;
    bool    is_big;
    size_t  len;
    const char *name;
    size_t name_len;
} SxlToken;

typedef struct {
    SxlToken *items;
    size_t    count;
    size_t    capacity;
} SxlTokenArray;

typedef struct {
    SxlTokenArray tokens;
    char *error;
    SxlLoc error_loc;
} SxlLexResult;

SxlLexResult sxl_lex(const char *source, const char *file_name);

void sxl_lex_free(SxlLexResult *r);

const char *sxl_tok_kind_name(SxlTokKind k);

#endif
