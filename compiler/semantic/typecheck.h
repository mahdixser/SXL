#ifndef SXL_TYPECHECK_H
#define SXL_TYPECHECK_H

#include "ast.h"

typedef void (*SxlTypeErrorSink)(const char *file, int line,
                                 const char *message, void *ud);

int sxl_typecheck_program(const AstBlock *program, const char *file,
                          SxlTypeErrorSink on_error, void *ud);

#endif
