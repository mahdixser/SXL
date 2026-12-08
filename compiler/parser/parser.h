/*
 * SXL - Parser
 *
 * Recursive-descent parser turning a token stream into an AST. One function
 * per grammar rule, organised top-down: parse_program -> parse_statement ->
 * parse_simple_statement / parse_compound_statement, then expression parsing
 * via a Pratt-style precedence ladder.
 *
 * Precedence (lowest to highest):
 *   lambda
 *   ternary (X if C else Y)
 *   or
 *   and
 *   not
 *   comparisons (== != < > <= >= in is)
 *   bitwise or / xor / and
 *   shifts << >>
 *   + -
 *   * / // %
 *   unary - + not ~
 *   **
 *   call / index / attribute (postfix)
 *   atoms (literals, names, parenthesised)
 *
 * Indentation is already gone by this point: the lexer emitted INDENT/DEDENT
 * tokens, so compound statements just consume an INDENT, a list of statements,
 * and a matching DEDENT.
 */
#ifndef SXL_PARSER_H
#define SXL_PARSER_H

#include "common.h"
#include "lexer.h"
#include "ast.h"

typedef struct {
    char    *message;   /* heap string, NULL on success */
    SxlLoc   loc;
} SxlParseError;

typedef struct {
    AstArena    arena;
    AstBlock   *program;
    SxlParseError error;
} SxlParseResult;

/* Parse a token stream into an AST. The tokens are not freed by the parser;
 * the caller still owns them and must call sxl_lex_free afterwards. */
SxlParseResult sxl_parse(const SxlToken *tokens, size_t count, const char *file);

/* Free heap memory held by a parse result (the arena backing the AST and the
 * error message). The AST nodes themselves become invalid afterwards. */
void sxl_parse_free(SxlParseResult *r);

#endif /* SXL_PARSER_H */
