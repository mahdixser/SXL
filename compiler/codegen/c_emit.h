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
 *   - if / elif / else, while, for-in over an integer range `range(a, b)`,
 *     an annotated list (`for x in xs`) or a dict (`for k in d`)
 *   - function definitions with typed params and return annotation
 *   - function calls (recursion supported)
 *   - return / break / continue / pass
 *   - print() for scalars (bool, integers, floats, strings) and
 *     list/dict elements
 *   - membership tests: `x in xs`, `k in d`, and `not in` variants
 *
 * Compound types (Phase 2 of the roadmap): List[T] and Dict[K, V] over
 * lowered key/value types are lowered to C structs:
 *   - List[T]: growable array with bounds-checked access; bindings from
 *     literals (`xs: List[i64] = [1, 2, 3]`), aliases (`ys = xs`,
 *     Python-style shared reference), or factory calls; element read/write
 *     with Python-style negative indexing; append/push, len(), for-in,
 *     compound assignment on elements (`xs[i] += v`). An out-of-range
 *     index aborts with a clear message instead of corrupting memory -
 *     native SXL is memory-safe where the equivalent C is not.
 *   - Dict[K, V]: insertion-ordered hash table (CPython-style compact
 *     layout - entries array + power-of-two index table), so `for k in d`
 *     iterates exactly like Python. get() aborts on a missing key (the
 *     native KeyError). d[k] = v inserts or updates; `d[k] += v` lowers
 *     to get + op + put and requires the key to exist, like Python.
 *
 * Out of scope for this cut (falls back to a clear compile error, not silent
 * miscompilation): classes/instances, Tuple/Set/Array values, string
 * operations beyond printing, len() and list membership, comprehensions,
 * try/except, imports, async. These run on the existing dynamic evaluator;
 * native mode is for the performance-critical numeric/control-flow kernel.
 *
 * The emitted C is standalone and portable: it depends only on <stdio.h>,
 * <stdint.h>, <stdlib.h>, <string.h> and <math.h>, all available everywhere.
 * It compiles cleanly with -Wall -Wextra -O2.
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
