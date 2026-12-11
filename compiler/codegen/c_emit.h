/*
 * SXL - Ahead-of-time transpiler: typed SXL AST -> C source.
 *
 * This is Phase 4 of the roadmap to a native, CPU-close language. With the
 * Phase 1 static type system in place, we can now lower a *typed* subset of
 * SXL directly to C, hand the C to the system compiler (gcc/clang), and get a
 * real native executable. There is no interpreter in the path: the user's
 * program runs as machine code.
 *
 * Why transpile to C instead of writing a backend from scratch?
 *   - gcc/clang give us, for free: register allocation, instruction
 *     selection, peephole optimization, auto-vectorization (SIMD!), inline
 *     asm passthrough, dead-code elimination, constant folding across whole
 *     translation units, and a mature linker. Reproducing any of that in a
 *     hand-rolled LLVM backend is months of work.
 *   - This is the path Vala, Nim, and (originally) C++ took. It is the
 *     realistic route to 'like Rust' performance in a project this size.
 *
 * Supported subset (this first cut):
 *   - scalar annotations: i8..i64, u8..u64, f32, f64, bool
 *   - integer and float literals
 *   - binary arithmetic / bitwise / shift on numerics
 *   - comparisons (==, !=, <, >, <=, >=)
 *   - logical and / or with short-circuit, unary not / neg / bitnot
 *   - ternary expressions
 *   - variable declarations with annotation (`x: i32 = 100`)
 *   - plain and compound assignment (a += b, a -= b, ...)
 *   - if / elif / else, while, for-in over an integer range `range(a, b)`
 *   - function definitions with typed params and return annotation
 *   - function calls (recursion supported)
 *   - return / break / continue / pass
 *   - print() for scalars (bool, integers, floats, strings)
 *
 * Out of scope for this cut (falls back to a clear compile error, not silent
 * miscompilation): classes/instances, lists/dicts/tuples/sets as values,
 * string operations beyond printing, comprehensions, try/except, imports,
 * async. These run on the existing dynamic evaluator; native mode is for the
 * performance-critical numeric/control-flow kernel.
 *
 * The emitted C is standalone and portable: it depends only on <stdio.h> and
 * the fixed-width typedefs, both available everywhere. It compiles cleanly
 * with -Wall -Wextra -O2.
 */
#ifndef SXL_C_EMIT_H
#define SXL_C_EMIT_H

#include "ast.h"
#include "type.h"
#include <stdio.h>

/* Emit a complete, standalone C source file for `program` into the open FILE*.
 *
 *   program  - the top-level AstBlock (the parser's program)
 *   file     - source path, used only for comments in the emitted C
 *   out      - open, writable FILE* (caller owns it; not closed here)
 *   errors   - optional sink for emission errors (file:line:message); may be NULL
 *
 * Returns 0 on success, non-zero if any node could not be lowered (in which
 * case the emitted C is incomplete and must not be compiled). When errors is
 * non-NULL it receives one call per problem so the user sees every gap.
 */
int sxl_c_emit_program(const AstBlock *program, const char *file,
                       FILE *out,
                       void (*errors)(const char *file, int line,
                                      const char *msg, void *ud),
                       void *ud);

#endif /* SXL_C_EMIT_H */
