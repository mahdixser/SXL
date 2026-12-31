#ifndef SXL_PARSER_H
#define SXL_PARSER_H

#include "common.h"
#include "lexer.h"
#include "ast.h"

typedef struct {
    char    *message;
    SxlLoc   loc;
} SxlParseError;

typedef struct {
    AstArena    arena;
    AstBlock   *program;
    SxlParseError error;
} SxlParseResult;

SxlParseResult sxl_parse(const SxlToken *tokens, size_t count, const char *file);

void sxl_parse_free(SxlParseResult *r);

#endif
