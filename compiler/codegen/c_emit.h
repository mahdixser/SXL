#ifndef SXL_C_EMIT_H
#define SXL_C_EMIT_H

#include "ast.h"
#include "type.h"
#include <stdio.h>

int sxl_c_emit_program(const AstBlock *program, const char *file,
                       FILE *out,
                       void (*errors)(const char *file, int line,
                                      const char *msg, void *ud),
                       void *ud);

#endif
