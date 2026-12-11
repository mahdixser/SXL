/*
 * SXL - Static type checker: public API.
 *
 * See typecheck.c for the full design. The checker is opt-in: the runtime
 * evaluator never calls it unless `sxl run --strict-types` (or `sxl check
 * --strict-types`) is set, so existing dynamically-typed programs keep their
 * behaviour unchanged.
 *
 * The error sink receives one call per diagnostic; the checker keeps going
 * after the first error so the user sees as many problems as possible in a
 * single pass.
 */
#ifndef SXL_TYPECHECK_H
#define SXL_TYPECHECK_H

#include "ast.h"

/* Diagnostic sink. `line` is 1-based, 0 if unknown. `ud` is opaque. */
typedef void (*SxlTypeErrorSink)(const char *file, int line,
                                 const char *message, void *ud);

/* Walk `program` and report type mismatches via the sink.
 * Returns the number of errors found (0 = ok). */
int sxl_typecheck_program(const AstBlock *program, const char *file,
                          SxlTypeErrorSink on_error, void *ud);

#endif /* SXL_TYPECHECK_H */
