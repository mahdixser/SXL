/*
 * SXL - SX Lang
 * Common types and utilities shared across the compiler.
 *
 * This header defines the foundational type aliases and helper macros that
 * the rest of the compiler relies on. Keeping them in one place lets every
 * module (lexer, parser, AST, evaluator) speak the same vocabulary and makes
 * porting the codebase to different platforms a matter of changing this file.
 */
#ifndef SXL_COMMON_H
#define SXL_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* Fixed-width integer aliases used throughout the codebase. The SXL type
 * system exposes i8..i128 and u8..u128 to the user; internally we use the
 * standard fixed-width types from stdint.h. */
typedef int8_t   sxl_i8;
typedef int16_t  sxl_i16;
typedef int32_t  sxl_i32;
typedef int64_t  sxl_i64;
typedef uint8_t  sxl_u8;
typedef uint16_t sxl_u16;
typedef uint32_t sxl_u32;
typedef uint64_t sxl_u64;
typedef float    sxl_f32;
typedef double   sxl_f64;

/* The semantic version of the SXL toolchain. Bumped following the rule:
 *   MAJOR.MINOR.PATCH
 *   - MAJOR for very large changes
 *   - MINOR for medium changes
 *   - PATCH for small changes
 * The string form is used by --version and embedded into releases. */
#define SXL_VERSION_MAJOR 1
#define SXL_VERSION_MINOR 32
#define SXL_VERSION_PATCH 0
#define SXL_VERSION_STRING "1.40.0"

/* Exit codes returned by the SXL CLI. Keeping them stable lets scripts and CI
 * pipelines branch on the result of a run. */
#define SXL_EXIT_OK        0
#define SXL_EXIT_USAGE     1
#define SXL_EXIT_COMPILE   2
#define SXL_EXIT_RUNTIME   3
#define SXL_EXIT_INTERNAL  4
#define SXL_EXIT_NOTFOUND  5
#define SXL_EXIT_IO        6

/* A simple dynamic-array helper. Many parts of the compiler (token lists,
 * AST node lists, scope frames) need growable arrays; rather than pulling in
 * a dependency we hand-roll a small reusable macro. */
#define SXL_DA_INIT_CAP 8

#define sxl_da_push(da, item) do {                                  \
    if ((da)->count >= (da)->capacity) {                            \
        (da)->capacity = (da)->capacity ? (da)->capacity * 2        \
                                        : SXL_DA_INIT_CAP;         \
        (da)->items = realloc((da)->items,                          \
            (da)->capacity * sizeof(*(da)->items));                 \
    }                                                              \
    (da)->items[(da)->count++] = (item);                           \
} while (0)

#define sxl_da_free(da) do {           \
    free((da)->items);                 \
    (da)->items = NULL;                \
    (da)->count = 0;                   \
    (da)->capacity = 0;                \
} while (0)

/* Source location tracking. Every token and AST node carries one of these so
 * error messages can point at the exact file, line and column. */
typedef struct {
    const char *file;
    int line;
    int col;
} SxlLoc;

#define SXL_LOC_HERE(f, l, c) ((SxlLoc){(f), (l), (c)})

#endif /* SXL_COMMON_H */
