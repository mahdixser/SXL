#ifndef SXL_TYPE_H
#define SXL_TYPE_H

#include "common.h"

typedef struct AstNode AstNode;

typedef enum {
    SXLT_I8, SXLT_I16, SXLT_I32, SXLT_I64,
    SXLT_U8, SXLT_U16, SXLT_U32, SXLT_U64,
    SXLT_F32, SXLT_F64,
    SXLT_BOOL,
    SXLT_NONE,
    SXLT_STRING,

    SXLT_ANY,
    SXLT_UNKNOWN,

    SXLT_LIST,
    SXLT_ARRAY,
    SXLT_DICT,
    SXLT_TUPLE,
    SXLT_FUNC,
    SXLT_PTR,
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


SxlType *sxl_type_new_scalar (SxlTypeArena *a, SxlTypeKind kind);
SxlType *sxl_type_new_list   (SxlTypeArena *a, SxlType *elem);
SxlType *sxl_type_new_array  (SxlTypeArena *a, SxlType *elem, sxl_u64 n);
SxlType *sxl_type_new_dict   (SxlTypeArena *a, SxlType *key, SxlType *val);
SxlType *sxl_type_new_tuple  (SxlTypeArena *a, SxlType **items, sxl_u64 n);
SxlType *sxl_type_new_func   (SxlTypeArena *a, SxlType **params, sxl_u64 n, SxlType *ret);
SxlType *sxl_type_new_ptr    (SxlTypeArena *a, SxlType *to);

SxlType *sxl_type_any     (SxlTypeArena *a);
SxlType *sxl_type_unknown (SxlTypeArena *a);


bool sxl_type_eq(const SxlType *a, const SxlType *b);

bool sxl_type_assignable(const SxlType *target, const SxlType *child);

SxlType *sxl_type_from_ast(SxlTypeArena *a, const AstNode *ann,
                           bool *ok, char **err);

char *sxl_type_describe(const SxlType *t);

sxl_u64 sxl_type_sizeof(const SxlType *t);

#endif
