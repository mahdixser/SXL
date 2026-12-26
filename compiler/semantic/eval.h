/*
 * SXL - Evaluator (tree-walking interpreter).
 *
 * The evaluator walks the AST and executes it directly. SX Lang is designed
 * for native execution via JIT in the long run; this evaluator is the
 * production interpreter for v1.0.0 that ships the language end-to-end on
 * Windows and Linux today, and is also the reference semantics for the
 * future code generator.
 *
 * Value model: every runtime value is an SxlValue tagged with its kind.
 * Strings, lists and dicts are reference-counted so we can pass them around
 * without copying. Integers are 64-bit, floats are 64-bit IEEE-754.
 *
 * Scoping: each function call pushes a new scope frame chained to its
 * enclosing lexical scope. Closures capture the defining environment.
 * Module-level names live in the global scope.
 *
 * Control flow: break / continue / return are implemented with a status code
 * returned from eval_block. This avoids setjmp/longjmp and keeps the code
 * auditable.
 */
#ifndef SXL_EVAL_H
#define SXL_EVAL_H

#include "common.h"
#include "ast.h"

/* Kinds of runtime values. */
typedef enum {
    VAL_NONE,
    VAL_BOOL,
    VAL_INT,
    VAL_FLOAT,
    VAL_STRING,
    VAL_LIST,
    VAL_TUPLE,
    VAL_DICT,
    VAL_SET,        /* unordered collection of unique elements */
    VAL_FUNC,       /* user-defined function (closure) */
    VAL_BUILTIN,    /* C-implemented builtin function */
    VAL_BOUND,      /* method bound to an instance */
    VAL_CLASS,      /* class object */
    VAL_INSTANCE,   /* instance of a class */
    VAL_RANGE,      /* lazy range iterable */
    VAL_BIG,        /* v1.37.0-wip: arbitrary-precision integer (decimal string) */
    VAL_MODULE,     /* imported module namespace */
    VAL_ITER,       /* generic iterator wrapper */
    /* v1.28.0 concurrency */
    VAL_THREAD,     /* OS-thread handle (threading.spawn) */
    VAL_LOCK,       /* mutual-exclusion lock (threading.Lock) */
    VAL_CORO,       /* coroutine / awaitable (async def call, asyncio natives) */
} ValKind;

typedef struct SxlObject SxlObject;
/* v1.38.0: immortal objects (the 1-char string cache) never die: retain
 * and release are no-ops and the JIT's inline refcount arithmetic can
 * never reach a free (dec from a negative refcount stays negative). */
#define SXL_REF_IMMORTAL ((int)-1)
typedef struct SxlScope SxlScope;
typedef struct SxlEnv SxlEnv;

/* A runtime value is a small tagged union. Strings, lists, dicts and the
 * other heap-allocated kinds store a pointer to a refcounted SxlObject; the
 * scalar kinds (bool/int/float/none) store the payload inline. */
struct SxlValue {
    ValKind kind;
    union {
        bool       b;
        sxl_i64    i;
        sxl_f64    f;
        SxlObject *obj;   /* points to a refcounted heap object */
    } u;
};
typedef struct SxlValue SxlValue;

/* A reference-counted heap object. Strings/lists/dicts/funcs/classes/
 * instances/modules all live behind one of these. */
struct SxlObject {
    int refcount;
    /* IR fast path (Phase 1): when this function's body lowered to typed
     * register IR, calls come through the VM instead of the tree-walker. */
    void *ir_func;
    /* v1.11.0 dict hash index: chains over the insertion-ordered keys
     * array so lookups are O(1) instead of a linear memcmp scan, while
     * iteration order stays exactly insertion order. dbuckets is a
     * pow2-sized table of chain heads (uint32 slot index or EMPTY_SLOT),
     * dnext[i] is the next slot in bucket of key i. NULL when absent -
     * rebuilt lazily on the next lookup, maintained incrementally on
     * insert, dropped on growth/removal. */
    uint32_t *dbuckets;
    int32_t  *dnext;
    uint32_t  dmask;
    /* v1.11.0 small-string optimisation: strings of up to 23 bytes live
     * inline in the object (str points at in_str) instead of a separate
     * heap block - short strings dominate dynamic workloads (string
     * chars, small keys, tokens). */
    char  in_str[24];
    /* Phase 4 (v1.10.0) arena routing: when backing_arena is set, the
     * list/dict/set backing arrays live in the active scratch arena and
     * this object is linked into that scope's registry (intrusive doubly-
     * linked list). At scope leave still-alive objects are evacuated to
     * the heap; on object death the arrays are reclaimed with the scope
     * and the link is dropped. */
    int   backing_arena;
    struct SxlObject *arena_prev, *arena_next;
    /* Only one of these is active depending on what the object holds. */
    char  *str; size_t str_len;
    /* v1.38.0: memoized character facts. VAL_STRING payloads are immutable
     * after creation, so these are computed once (at make_string or lazily
     * on first use) and then every len()/index/slice on the string is O(1)
     * instead of rescanning all bytes per call - the audit's httpparse
     * timeout was exactly this O(n^2). */
    /* v1.39.0 states: 0=unknown (lazy), 1=pure ASCII (nchars==str_len),
     * 2=valid UTF-8 with multi-byte characters (nchars = code points),
     * 3=INVALID UTF-8, i.e. binary data (nchars = str_len, indexing and
     * slicing are byte-wise O(1)). State 3 keeps gzip/deflate payloads,
     * chr(128..255) and file bytes honest: len(chr(139)) is 1, not 0. */
    unsigned char str_ascii;
    size_t str_nchars;         /* code point count, valid when str_ascii */
    /* v1.38.0: memoized FNV-1a hash for dict keys - hot dict workloads
     * (counters, maps) re-hash the same key strings on every lookup */
    uint32_t str_hash_;
    unsigned char str_hash_ok;
    SxlValue *list; size_t list_count, list_cap;
    /* v1.19.0-wip Phase D: flat i64 mirror of an int-only list - non-NULL
     * iff every element of list[0..list_count) is VAL_INT/VAL_BOOL and
     * flat[i] mirrors list[i]'s payload. append/set maintain it, insert/
     * remove/reverse/sort and any non-int append kill it. The boxed array
     * stays the source of truth; GET_LIST_I (vm + JIT) takes a null-check
     * plus a direct load on the fast path. */
    sxl_i64 *flat; size_t flat_cap;
    SxlValue *keys; size_t key_count, key_cap;
    SxlValue *vals; size_t val_count, val_cap;
    /* function */
    AstNode *func_node;
    SxlEnv  *closure;
    /* class */
    AstNode *class_node;
    SxlEnv  *class_env;
    /* instance: pointer to its class value, plus its own env of attributes */
    SxlValue *cls;
    SxlEnv   *attrs;
    /* module */
    SxlEnv *module_env;
    /* builtin */
    SxlValue (*builtin)(SxlEnv *env, SxlValue *args, int n_args, SxlValue *kwargs, int n_kwargs, bool *ok);
    const char *builtin_name;
    /* range */
    sxl_i64 range_start, range_stop, range_step;
    /* bound method */
    SxlValue receiver;
    SxlValue method;
    /* v1.28.0 concurrency payload: VAL_THREAD / VAL_LOCK / VAL_CORO keep
     * their runtime record here. NULL for every other kind. Freed through
     * sxl_conc_release_object when the object's refcount hits zero. */
    void *conc;
    int   conc_kind;   /* SXL_CONC_THREAD / SXL_CONC_LOCK / SXL_CONC_CORO */
};

/* A scope is a name->value binding. Scopes are chained to form environments.
 * Scopes are reference-counted because closures share their defining scope
 * chain: when the defining call frame goes away, the closure keeps the scope
 * alive until it too is released. */
struct SxlScope {
    char      **names;
    SxlValue  *vals;
    size_t     count;
    size_t     capacity;
    SxlScope  *parent;
    int        ref;       /* number of owners of this scope */
};

/* An environment is a chain of scopes plus a reference to the global scope.
 * gdecl/ndecl record names declared with `global` / `nonlocal` in the
 * current function so assignments are routed to the right scope. */
struct SxlEnv {
    SxlScope *locals;
    SxlScope *globals;
    char    **gdecl; size_t gdecl_count, gdecl_cap;   /* global x, y */
    char    **ndecl; size_t ndecl_count, ndecl_cap;   /* nonlocal x, y */
};

/* Phase 4 (v1.10.0): per-call scratch-arena scopes. Pushed around every
 * user-function body (VM call and evaluator paths) when --arena is on;
 * list/dict/set backing arrays created inside route through the arena and
 * are reclaimed (or evacuated) at leave. */
void sxl_rt_arena_enter(void);
void sxl_rt_arena_leave(void);

/* Result of evaluating a program: an error string (NULL on success) plus
 * the source location of the error. */
typedef struct {
    char  *message;
    SxlLoc loc;
    bool   ok;
} SxlEvalResult;

/* Run a parsed program. Returns the exit code to propagate to the shell. */
int sxl_eval_program(AstBlock *program, const char *file, SxlEvalResult *err);


int sxl_eval_source_only(const char *source, const char *file);   /* v1.39.0 boot re-run */

/* v1.40.0: exact (bigint-promoting) arithmetic for the VM/JIT in-place
 * promotion; opkind is a BinOpKind. */
SxlValue sxl_rt_arith_exact(int opkind, SxlValue a, SxlValue b, SxlLoc loc, bool *ok);
double sxl_big_to_f64(SxlValue v);

/* Pretty-print a value to a growable buffer, used by print and str(). */
void sxl_value_str(SxlValue v, char **out, size_t *out_len, size_t *out_cap, bool repr);

/* ---- v1.28.0 concurrency ---- */

/* Tags for SxlObject.conc payloads (defined in eval.c). */
#define SXL_CONC_THREAD 1
#define SXL_CONC_LOCK   2
#define SXL_CONC_CORO   3
#define SXL_CONC_GEN    4   /* v1.37.0-wip: generator (fiber-driven) */

/* Free the concurrency record behind an object being destroyed. Defined
 * in eval.c; called from obj_free_contents when refcount reaches zero. */
void sxl_conc_release_object(void *conc, int kind);

#endif /* SXL_EVAL_H */

/* v1.37.0-wip: arbitrary-precision integers (VAL_BIG) - decimal
 * sign-magnitude. Produced by integer ** on i64 overflow; supports
 * + - * // % ** equality ordering and printing. */
SxlValue sxl_big_arith(BinOpKind op, SxlValue a, SxlValue b, SxlLoc loc, bool *ok);
SxlValue sxl_big_pow_i64(sxl_i64 base, sxl_i64 ey);
int sxl_big_cmp(SxlValue a, SxlValue b);   /* -1/0/1, mixes BIG and INT/BOOL */
