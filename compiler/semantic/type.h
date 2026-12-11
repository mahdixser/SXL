/*
 * SXL - Static type representation.
 *
 * The type system is the foundation that every later capability - native
 * code generation, stack allocation, SIMD, FFI - depends on. You cannot emit
 * `add eax, ebx` unless you know both operands are integers; you cannot emit
 * `addsd xmm0, xmm1` unless you know they are floats; you cannot place a
 * value on the stack unless you know its size at compile time.
 *
 * This header defines the compile-time type lattice. Runtime values (the
 * `SxlValue` tagged union in eval.h) are a separate, simpler thing: they are
 * what a *dynamically typed* program produces. A *statically typed* program
 * is checked against the types here, and in a future native backend the
 * types here drive the emitted code.
 *
 * Design notes
 * ------------
 * - Primitives mirror the fixed-width typedefs in common.h (sxl_i8 ... sxl_f64).
 *   These are the only types a native backend ever needs to know the width of.
 * - `ANY` is the top type: an explicit escape hatch (`x: any = ...`) that opts
 *   a binding out of static checking and falls back to the dynamic evaluator.
 *   It exists so a program can be migrated to static types incrementally.
 * - `UNKNOWN` is internal to the checker: it marks a binding whose type is
 *   being inferred and has not been pinned yet. It never appears in a user
 *   annotation.
 * - Compound types are parameterised. `List[i32]` carries its element type;
 *   `Array[f32, 4]` carries element + length (the latter makes it a candidate
 *   for stack allocation, which is the on-ramp to SIMD).
 * - Types are allocated from a dedicated SxlTypeArena (see below), independent
 *   of the AST arena, so the checker can be run and torn down without
 *   disturbing the AST the evaluator still needs.
 */
#ifndef SXL_TYPE_H
#define SXL_TYPE_H

#include "common.h"

/* Forward decl: the checker resolves annotation *AST nodes* (an AST_NAME
 * like `i32`, an AST_INDEX like `List[i32]`) into the SxlType tree below. */
typedef struct AstNode AstNode;

typedef enum {
    /* Signed integers - match sxl_iN */
    SXLT_I8, SXLT_I16, SXLT_I32, SXLT_I64,
    /* Unsigned integers - match sxl_uN */
    SXLT_U8, SXLT_U16, SXLT_U32, SXLT_U64,
    /* Floats - match sxl_fN */
    SXLT_F32, SXLT_F64,
    /* Other primitives */
    SXLT_BOOL,
    SXLT_NONE,
    SXLT_STRING,        /* refcounted, heap - the immutable string kind */

    /* ---- internal / escape-hatch ---- */
    SXLT_ANY,           /* 'any' - opts out of static checking */
    SXLT_UNKNOWN,       /* internal: type being inferred, never in source */

    /* ---- parameterised compound types ---- */
    SXLT_LIST,          /* List[T]            - u.list.elem      */
    SXLT_ARRAY,         /* Array[T, N]        - u.array.{elem,n} - stack-able */
    SXLT_DICT,          /* Dict[K, V]         - u.dict.{key,val} */
    SXLT_TUPLE,         /* Tuple[T0, T1, ...] - u.tuple.{items,n}*/
    SXLT_FUNC,          /* fn(A, B) -> R      - u.func.{params,n,ret} */
    SXLT_PTR,           /* Ptr[T] - raw pointer, unsafe, for FFI / inline asm */
} SxlTypeKind;

typedef struct SxlType SxlType;
struct SxlType {
    SxlTypeKind kind;
    union {
        struct { SxlType *elem; } list;
        struct { SxlType *elem; sxl_u64 n; } array;
        struct { SxlType *key, *val; } dict;
        struct { SxlType **items; sxl_u64 n; } tuple;
        struct { SxlType **params; sxl_u64 n; SxlType *ret; } func;
        struct { SxlType *to; } ptr;
    } u;
};

/* A tiny bump arena for types. The checker is short-lived; on free we walk
 * the chunk list and release everything at once. */
typedef struct SxlTypeChunk SxlTypeChunk;
struct SxlTypeChunk {
    SxlTypeChunk *next;
    size_t used;
    size_t cap;
    char *buf;
};
typedef struct {
    SxlTypeChunk *head;
} SxlTypeArena;

void          sxl_type_arena_init(SxlTypeArena *a);
void          sxl_type_arena_free(SxlTypeArena *a);

/* ---- Construction (arena-allocated; never free individually) ---- */

SxlType *sxl_type_new_scalar (SxlTypeArena *a, SxlTypeKind kind);
SxlType *sxl_type_new_list   (SxlTypeArena *a, SxlType *elem);
SxlType *sxl_type_new_array  (SxlTypeArena *a, SxlType *elem, sxl_u64 n);
SxlType *sxl_type_new_dict   (SxlTypeArena *a, SxlType *key, SxlType *val);
SxlType *sxl_type_new_tuple  (SxlTypeArena *a, SxlType **items, sxl_u64 n);
SxlType *sxl_type_new_func   (SxlTypeArena *a, SxlType **params, sxl_u64 n, SxlType *ret);
SxlType *sxl_type_new_ptr    (SxlTypeArena *a, SxlType *to);

/* The 'any' top type and the internal 'unknown' placeholder. */
SxlType *sxl_type_any     (SxlTypeArena *a);
SxlType *sxl_type_unknown (SxlTypeArena *a);

/* ---- Equality and subtyping ---- */

/* Structural equality. ANY equals everything (it is the top type). UNKNOWN
 * equals nothing except itself (it is a placeholder, not a real type). */
bool sxl_type_eq(const SxlType *a, const SxlType *b);

/* Is `child` assignable to `target`? True when child is a subtype of target.
 * Today the only subtyping is: any value is assignable to `any`, and a value
 * of exact type T is assignable to T. Numeric widening (i32 -> i64) is NOT
 * implicit - the source must use an explicit conversion. This matches the
 * 'no implicit lossy conversion' rule that keeps native codegen sound. */
bool sxl_type_assignable(const SxlType *target, const SxlType *child);

/* ---- Resolution: turn an annotation AST node into a SxlType ----
 *
 * Given an annotation expression (AST_NAME 'i32', AST_INDEX 'List[i32]',
 * AST_INDEX 'Array[f32, 4]', etc.) resolve it to a SxlType. On success
 * returns the type and sets *ok = true; on failure returns SXLT_UNKNOWN
 * and fills *err (caller-freed) with a human-readable message.
 *
 * Recognised primitive names: i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 bool
 * none string any. Compound: List[T], Array[T, N], Dict[K, V], Tuple[...],
 * Ptr[T].
 */
SxlType *sxl_type_from_ast(SxlTypeArena *a, const AstNode *ann,
                           bool *ok, char **err);

/* Human-readable form for diagnostics. Caller must free. */
char *sxl_type_describe(const SxlType *t);

/* The byte size of a value of this type, or 0 if not a fixed-size scalar
 * (strings, lists, dicts are reference types - their *value* is a pointer,
 * so the slot size is sizeof(void*)). This is the hook a future native
 * backend uses to lay out stack frames and structs. */
sxl_u64 sxl_type_sizeof(const SxlType *t);

#endif /* SXL_TYPE_H */
