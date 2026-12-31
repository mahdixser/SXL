#ifndef SXL_COMMON_H
#define SXL_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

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

#define SXL_VERSION_MAJOR 1
#define SXL_VERSION_MINOR 32
#define SXL_VERSION_PATCH 0
#define SXL_VERSION_STRING "1.47.0-beta"

#define SXL_EXIT_OK        0
#define SXL_EXIT_USAGE     1
#define SXL_EXIT_COMPILE   2
#define SXL_EXIT_RUNTIME   3
#define SXL_EXIT_INTERNAL  4
#define SXL_EXIT_NOTFOUND  5
#define SXL_EXIT_IO        6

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

typedef struct {
    const char *file;
    int line;
    int col;
} SxlLoc;

#define SXL_LOC_HERE(f, l, c) ((SxlLoc){(f), (l), (c)})

#endif
