#ifndef SXL_BORROW_H
#define SXL_BORROW_H

#include "ast.h"

typedef void (*SxlBorrowErrorSink)(const char *file, int line,
                                   const char *message, void *ud);

int sxl_borrow_check(const AstBlock *program, const char *file,
                     SxlBorrowErrorSink on_error, void *ud);

#endif
