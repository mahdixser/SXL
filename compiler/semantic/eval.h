#ifndef SXL_EVAL_H
#define SXL_EVAL_H

#include "common.h"
#include "ast.h"

typedef enum {
    VAL_NONE,
    VAL_BOOL,
    VAL_INT,
    VAL_FLOAT,
    VAL_STRING,
    VAL_LIST,
    VAL_TUPLE,
    VAL_DICT,
    VAL_SET,
    VAL_FUNC,
    VAL_BUILTIN,
    VAL_BOUND,
    VAL_CLASS,
    VAL_INSTANCE,
    VAL_RANGE,
    VAL_BIG,
    VAL_MODULE,
    VAL_ITER,
    VAL_THREAD,
    VAL_LOCK,
    VAL_CORO,
} ValKind;

typedef struct SxlObject SxlObject;
#define SXL_REF_IMMORTAL ((int)-1)
typedef struct SxlScope SxlScope;
typedef struct SxlEnv SxlEnv;

struct SxlValue {
    ValKind kind;
    union {
        bool       b;
        sxl_i64    i;
        sxl_f64    f;
        SxlObject *obj;
    } u;
};
typedef struct SxlValue SxlValue;

struct SxlObject {
    int refcount;
    void *ir_func;
    uint32_t *dbuckets;
    int32_t  *dnext;
    uint32_t  dmask;
    char  in_str[24];
    int   backing_arena;
    struct SxlObject *arena_prev, *arena_next;
    char  *str; size_t str_len;
    unsigned char str_ascii;
    size_t str_nchars;
    uint32_t str_hash_;
    unsigned char str_hash_ok;
    SxlValue *list; size_t list_count, list_cap;
    sxl_i64 *flat; size_t flat_cap;
    SxlValue *keys; size_t key_count, key_cap;
    SxlValue *vals; size_t val_count, val_cap;
    AstNode *func_node;
    SxlEnv  *closure;
    AstNode *class_node;
    SxlEnv  *class_env;
    SxlValue *cls;
    SxlEnv   *attrs;
    SxlEnv *module_env;
    SxlValue (*builtin)(SxlEnv *env, SxlValue *args, int n_args, SxlValue *kwargs, int n_kwargs, bool *ok);
    const char *builtin_name;
    sxl_i64 range_start, range_stop, range_step;
    SxlValue receiver;
    SxlValue method;
    void *conc;
    int   conc_kind;
};

struct SxlScope {
    char      **names;
    SxlValue  *vals;
    size_t     count;
    size_t     capacity;
    SxlScope  *parent;
    int        ref;
};

struct SxlEnv {
    SxlScope *locals;
    SxlScope *globals;
    char    **gdecl; size_t gdecl_count, gdecl_cap;
    char    **ndecl; size_t ndecl_count, ndecl_cap;
};

void sxl_rt_arena_enter(void);
void sxl_rt_arena_leave(void);

typedef struct {
    char  *message;
    SxlLoc loc;
    bool   ok;
} SxlEvalResult;

int sxl_eval_program(AstBlock *program, const char *file, SxlEvalResult *err);


int sxl_eval_source_only(const char *source, const char *file);

SxlValue sxl_rt_arith_exact(int opkind, SxlValue a, SxlValue b, SxlLoc loc, bool *ok);
double sxl_big_to_f64(SxlValue v);

void sxl_value_str(SxlValue v, char **out, size_t *out_len, size_t *out_cap, bool repr);


#define SXL_CONC_THREAD 1
#define SXL_CONC_LOCK   2
#define SXL_CONC_CORO   3
#define SXL_CONC_GEN    4

void sxl_conc_release_object(void *conc, int kind);

#endif

SxlValue sxl_big_arith(BinOpKind op, SxlValue a, SxlValue b, SxlLoc loc, bool *ok);
SxlValue sxl_big_pow_i64(sxl_i64 base, sxl_i64 ey);
int sxl_big_cmp(SxlValue a, SxlValue b);
