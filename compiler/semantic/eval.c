/*
 * SXL - Evaluator implementation.
 *
 * This is the runtime heart of SX Lang. It walks the AST produced by the
 * parser and executes it directly, with no intermediate bytecode and no JIT
 * (those are roadmap items for later phases). The design goals are:
 *
 *   1. Correctness first. Native execution is the headline feature, but a
 *      broken interpreter is worse than a slow one. Every operator, scope
 *      rule and builtin below mirrors Python's semantics where SX Lang
 *      intentionally copies them, so existing mental models transfer.
 *   2. Predictable memory. Heap objects are refcounted; values are either
 *      immediate (bool/int/float) or a pointer to a refcounted object.
 *      Cycles are not collected (we don't generate them in v1), which keeps
 *      the allocator simple and the teardown cheap.
 *   3. Good error messages. Every runtime failure carries a source location
 *      and a human-readable message; the CLI formats them like a stack trace.
 *
 * The file is long because it implements the whole language, but it is
 * organised linearly: scope management, value construction, the per-node
 * eval switch, builtins, and the standard library modules.
 */
#include "eval.h"
#include "lexer.h"
#include "rt_bridge.h"

static SxlScope *g_rt_globals = NULL;
#include "../ir/ir.h"
#include "sxl_arena.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "../ir/ir.h"   /* v1.14.0: IrFunc n_caps for closure calls */
#include "sxl_conc_rt.h"   /* v1.28.0: fibers, threads, GIL, monotonic clock */
#include "parser.h"        /* v1.31.0: filesystem module imports */

/* Phase 5c: when set (via --arena), the runtime activates a process-wide
 * scratch arena and reports its statistics alongside the IR stats. The
 * arena is available to builtins and to the IR VM for short-lived bulk
 * allocations; long-lived values still live on the refcounted heap. */
int sxl_arena_enabled = 0;
static SxlArena g_rt_arena;
static bool g_rt_arena_inited = false;
#include <time.h>
#include <errno.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#else
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

/* ---------- forward declarations ---------- */
static SxlValue eval_node(AstNode *n, SxlEnv *env, bool *ok);
static SxlValue eval_call(AstNode *callee, AstNode **args, int n_args,
                          AstNode **kwargs, int n_kwargs,
                          SxlEnv *env, SxlLoc loc, bool *ok);
static SxlValue eval_expr_list_as_tuple(AstNode *list_node, SxlEnv *env, bool *ok);
static SxlObject *obj_new(ValKind kind);
static SxlValue   obj_wrap(SxlObject *o);
static void       obj_retain(SxlObject *o);
static void       obj_release(SxlObject *o);
static SxlValue   value_retain(SxlValue v);
static void       value_release(SxlValue v);
static bool value_equals(SxlValue a, SxlValue b, bool *ok);
struct SxlScope;
/* v1.41.0: dynamic call bridge (defined with the IR fallbacks) - used by
 * the __str__/__eq__ hooks below and by hasattr/getattr */
SxlValue sxl_rt_call_value(SxlScope *globals, SxlValue fn,
                           SxlValue *args, int n_args, SxlLoc loc, bool *ok);
/* recursion guard for dunder hooks (__str__ printing itself, __eq__ chains) */
static int sxl_dunder_depth = 0;


static SxlScope  *scope_new(SxlScope *parent);

static void       scope_set(SxlScope *s, const char *name, SxlValue v);
static bool       scope_get(SxlScope *s, const char *name, SxlValue *out);
static SxlEnv    *env_new(SxlScope *globals);
static void       env_free(SxlEnv *e);
static bool       env_get(SxlEnv *e, const char *name, SxlValue *out);
static void       env_set(SxlEnv *e, const char *name, SxlValue v);
static void       env_set_global(SxlEnv *e, const char *name, SxlValue v);
static bool       env_set_existing(SxlEnv *e, const char *name, SxlValue v);

/* Control-flow signal returned by statement evaluation. */
typedef enum {
    FLOW_NORMAL = 0,
    FLOW_RETURN,
    FLOW_BREAK,
    FLOW_CONTINUE,
} FlowKind;

typedef struct {
    FlowKind  kind;
    SxlValue  value;   /* for FLOW_RETURN */
} Flow;

static Flow eval_block(AstBlock *b, SxlEnv *env, bool *ok);

/* ---------- error handling ---------- */
typedef struct {
    char  *msg;
    char  *etype;   /* v1.37.0: exception type name ("ValueError", ...);
                       NULL means the generic "Exception" */
    SxlLoc loc;
    bool   set;
} EvalError;

static EvalError g_err;

/* ---- v1.28.0 concurrency machinery (implemented at end of file) ---- */
#define SXL_CORO_STACK_BYTES (1024u * 1024u)   /* per-coroutine fiber stack */

/* coroutine statuses */
#define CORO_READY   0   /* created, not scheduled yet */
#define CORO_RUNNING 1   /* on the CPU inside its fiber right now */
#define CORO_SLEEPING 2  /* native sleep, parked until its deadline */
#define CORO_WAITING 3   /* suspended awaiting a child / native awaitable */
#define CORO_DONE    4
#define CORO_FAILED  5

/* native coroutine flavors */
#define CORO_USER   0    /* async def call */
#define CORO_SLEEP  1    /* asyncio.sleep(t) awaitable */
#define CORO_GATHER 2    /* asyncio.gather(...) awaitable */

typedef struct SxlCoro SxlCoro;
typedef struct SxlThreadRec SxlThreadRec;
typedef struct SxlLockRec SxlLockRec;

struct SxlCoro {
    int status;
    int native;                 /* CORO_USER / CORO_SLEEP / CORO_GATHER */
    /* bookkeeping */
    int in_registry;            /* registry holds a retained value for us */
    int queued;                 /* currently in the ready queue */
    int abandoned_warned;
    /* user coro call state (all retained until the coro dies) */
    SxlValue fn;
    SxlValue bound_self;        /* VAL_NONE when not a bound method call */
    SxlValue *args; int n_args;
    char **kwnames; SxlValue *kwvals; int n_kw;
    SxlScope *globals;
    /* results */
    SxlValue result;            /* owned when DONE */
    char *error_msg; SxlLoc error_loc;   /* when FAILED */
    int error_consumed;
    /* fiber */
    sxl_fiber *fiber;           /* allocated on first schedule */
    int fiber_zombie;           /* body finished; fiber may be destroyed */
    /* sleep flavor: wake_at doubles as the requested duration until the
     * await converts it into an absolute deadline */
    double wake_at;
    /* gather flavor: children as retained values so the scheduler can
     * activate (queue) them when the gather is awaited */
    SxlValue *children; int n_children;
    /* the coro this one is suspended on (backlink, not a reference) */
    SxlCoro *await_target;
    /* coros suspended until this one completes */
    SxlCoro **waiters; int n_waiters, waiters_cap;
    /* resume payload for a WAITING coro (set by the notifier) */
    SxlValue resume_val;
    char *resume_err; SxlLoc resume_loc;
};

struct SxlThreadRec {
    sxl_sthread *os;            /* OS thread handle (NULL until started) */
    sxl_smutex *mu;
    sxl_scond  *cv;
    int done;
    int exited;                 /* trampoline published everything and will
                                 * not touch the record again */
    int failed;
    int detached;               /* handle value dropped while running: the
                                 * record is reaped by wait_all at exit */
    int obj_alive;              /* a SxlValue still owns this record */
    SxlValue fn;                /* retained until the body ran */
    SxlValue *args; int n_args;
    SxlScope *globals;
    SxlValue result;            /* owned when done && !failed */
    char *error_msg; SxlLoc error_loc;   /* owned when failed */
};

struct SxlLockRec {
    sxl_smutex *mu;
};

static SxlValue sxl_conc_coro_from_call(SxlValue fn, SxlValue bound_self, bool has_self,
                                        SxlValue *argvals, int n_args,
                                        AstNode **kwargs, int n_kwargs,
                                        SxlEnv *env, SxlScope *globals, SxlLoc loc, bool *ok);
static SxlValue sxl_conc_await_value(SxlValue x, SxlLoc loc, bool *ok);
static SxlValue sxl_conc_asyncio_run(SxlEnv *env, SxlValue *args, int n, SxlLoc loc, bool *ok);
static SxlValue sxl_conc_thread_spawn(SxlEnv *env, SxlValue *args, int n, SxlLoc loc, bool *ok);
static SxlValue sxl_conc_make_lock(SxlLoc loc);
static SxlValue sxl_conc_core_method(SxlValue obj, const char *m, SxlValue *args,
                                     int n_args, SxlLoc loc, bool *ok);
void sxl_conc_threads_wait_all(void);
/* asyncio + threading builtins (defined after builtins.inc include) */
static SxlValue bi_asyncio_run(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok);
static SxlValue bi_asyncio_sleep(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok);
static SxlValue bi_asyncio_gather(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok);
static SxlValue bi_asyncio_spawn(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok);
static int sxl_conc_thread_count(void);
/* v1.31.0: generic annotation enforcement (implemented at end of file) */
static bool sxl_anno_matches(AstNode *anno, SxlValue v, SxlEnv *env,
                             AstNode *fnode, char **tpnames, int ntp,
                             char **tpbound, SxlLoc loc, bool *ok);
static bool sxl_generics_check(AstNode *fnode, SxlValue *argvals, int n_args,
                               SxlEnv *env, SxlLoc loc, bool *ok);
static bool sxl_generics_ret(AstNode *fnode, SxlValue result, SxlEnv *env,
                             SxlLoc loc, bool *ok);
static SxlValue fs_import_module(const char *name, SxlEnv *env, bool *ok);
/* also declared in eval.h: void sxl_conc_release_object(void *conc, int kind); */
static SxlCoro *g_cur_coro;   /* coro currently running (defined below) */

/* v1.37.0-wip: generators - forward declarations (the definitions sit next
 * to the coroutine runtime at the bottom of this file) */
typedef struct SxlGen SxlGen;
static bool gen_resume(SxlGen *g, SxlValue *out, SxlLoc loc, bool *ok);
static bool stmts_have_yield(AstBlock *b);
static bool stmts_have_biglit(AstBlock *b);
static SxlValue make_gen_value(AstNode *fnode, SxlEnv *callenv);
static void gen_entry(void *arg);
struct SxlGen {
    sxl_fiber *fiber;
    AstNode   *fnode;
    SxlEnv    *callenv;      /* owns the bound arguments */
    SxlValue   current;      /* last yielded value */
    SxlValue   send_val;     /* value the next yield expression returns */
    bool       started, done, failed;
    char      *error_msg;
};
static SxlGen *g_cur_gen = NULL;      /* generator fiber currently running */
static sxl_fiber *g_gen_driver = NULL; /* context to switch back to on yield */

#ifdef _WIN32
/* memmem is a glibc extension; provide a portable equivalent. */
static void *sxl_memmem(const void *haystack, size_t haystack_len,
                        const void *needle, size_t needle_len) {
    if (needle_len == 0) return (void *)haystack;
    if (needle_len > haystack_len) return NULL;
    const char *h = haystack;
    const char *n = needle;
    for (size_t i = 0; i + needle_len <= haystack_len; i++) {
        if (h[i] == n[0] && memcmp(h + i, n, needle_len) == 0) {
            return (void *)(h + i);
        }
    }
    return NULL;
}
#define memmem sxl_memmem

/* vasprintf is a glibc extension. llvm-mingw's ucrt headers may already
 * declare it, so we define our own under a distinct name and alias -
 * never redefining whatever the toolchain declares. */
static int sxl_vasprintf(char **strp, const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) { *strp = NULL; return -1; }
    char *buf = malloc((size_t)n + 1);
    if (!buf) { *strp = NULL; return -1; }
    vsnprintf(buf, (size_t)n + 1, fmt, ap);
    *strp = buf;
    return n;
}
#define vasprintf sxl_vasprintf
#endif

static void set_error(SxlLoc loc, const char *fmt, ...) {
    if (g_err.set) return;
    g_err.set = true;
    g_err.loc = loc;
    va_list ap; va_start(ap, fmt);
    vasprintf(&g_err.msg, fmt, ap);
    va_end(ap);
}

/* v1.37.0: typed runtime errors - `except E as e` matches by type name */
static void set_error_t(SxlLoc loc, const char *etype, const char *fmt, ...) {
    if (g_err.set) return;
    g_err.set = true;
    g_err.loc = loc;
    g_err.etype = strdup(etype);
    va_list ap; va_start(ap, fmt);
    vasprintf(&g_err.msg, fmt, ap);
    va_end(ap);
}

static const char *sxl_err_type(void) {
    return g_err.etype ? g_err.etype : "Exception";
}

static void sxl_err_clear(void) {
    free(g_err.msg); g_err.msg = NULL;
    free(g_err.etype); g_err.etype = NULL;
    g_err.set = false;
}

/* ---------- scope & environment ---------- */

static SxlScope *scope_new(SxlScope *parent) {
    SxlScope *s = calloc(1, sizeof(SxlScope));
    s->ref = 1;
    s->parent = parent;
    if (parent) parent->ref++;  /* the child holds a reference to its parent */
    return s;
}

static void scope_retain(SxlScope *s) {
    if (s) s->ref++;
}

/* Release an ownership reference on a scope. When the last reference goes
 * away the scope releases its parent chain and frees its bindings. */
static void scope_release(SxlScope *s) {
    if (!s) return;
    if (--s->ref > 0) return;
    for (size_t i = 0; i < s->count; i++) {
        value_release(s->vals[i]);
    }
    free(s->names);
    free(s->vals);
    SxlScope *parent = s->parent;
    free(s);
    scope_release(parent);
}

static void scope_set(SxlScope *s, const char *name, SxlValue v) {
    for (size_t i = 0; i < s->count; i++) {
        if (strcmp(s->names[i], name) == 0) {
            value_release(s->vals[i]);
            s->vals[i] = value_retain(v);
            return;
        }
    }
    if (s->count >= s->capacity) {
        s->capacity = s->capacity ? s->capacity * 2 : 8;
        s->names = realloc(s->names, s->capacity * sizeof(char *));
        s->vals  = realloc(s->vals,  s->capacity * sizeof(SxlValue));
    }
    s->names[s->count] = strdup(name);
    s->vals[s->count]  = value_retain(v);
    s->count++;
}

static bool scope_get(SxlScope *s, const char *name, SxlValue *out) {
    while (s) {
        for (size_t i = 0; i < s->count; i++) {
            if (strcmp(s->names[i], name) == 0) {
                *out = s->vals[i];
                return true;
            }
        }
        s = s->parent;
    }
    return false;
}

/* Remove `name` from the *nearest* scope that defines it. Mirrors Python:
 * `del x` searches outwards and unbinds the first match it finds. Returns
 * true if a binding was found and dropped. The dropped value is released
 * exactly once (the scope held one retain). */
static bool scope_remove(SxlScope *s, const char *name) {
    while (s) {
        for (size_t i = 0; i < s->count; i++) {
            if (strcmp(s->names[i], name) == 0) {
                value_release(s->vals[i]);
                free(s->names[i]);
                /* compact: shift the tail down, preserving order */
                for (size_t j = i + 1; j < s->count; j++) {
                    s->names[j - 1] = s->names[j];
                    s->vals[j - 1]  = s->vals[j];
                }
                s->count--;
                return true;
            }
        }
        s = s->parent;
    }
    return false;
}

static SxlEnv *env_new(SxlScope *globals) {
    SxlEnv *e = calloc(1, sizeof(SxlEnv));
    e->globals = globals;
    return e;
}

static void env_free(SxlEnv *e) {
    if (!e) return;
    /* globals are owned by the program, not by individual envs */
    scope_release(e->locals);
    for (size_t i = 0; i < e->gdecl_count; i++) free(e->gdecl[i]);
    free(e->gdecl);
    for (size_t i = 0; i < e->ndecl_count; i++) free(e->ndecl[i]);
    free(e->ndecl);
    free(e);
}

static bool env_get(SxlEnv *e, const char *name, SxlValue *out) {
    if (scope_get(e->locals, name, out)) return true;
    if (e->globals != e->locals && scope_get(e->globals, name, out)) return true;
    return false;
}

/* Record a `global` / `nonlocal` declaration made in this environment. */
static void env_declare_global(SxlEnv *e, const char *name) {
    for (size_t i = 0; i < e->gdecl_count; i++)
        if (strcmp(e->gdecl[i], name) == 0) return;
    if (e->gdecl_count >= e->gdecl_cap) {
        e->gdecl_cap = e->gdecl_cap ? e->gdecl_cap * 2 : 4;
        e->gdecl = realloc(e->gdecl, e->gdecl_cap * sizeof(char *));
    }
    e->gdecl[e->gdecl_count++] = strdup(name);
}

static void env_declare_nonlocal(SxlEnv *e, const char *name) {
    for (size_t i = 0; i < e->ndecl_count; i++)
        if (strcmp(e->ndecl[i], name) == 0) return;
    if (e->ndecl_count >= e->ndecl_cap) {
        e->ndecl_cap = e->ndecl_cap ? e->ndecl_cap * 2 : 4;
        e->ndecl = realloc(e->ndecl, e->ndecl_cap * sizeof(char *));
    }
    e->ndecl[e->ndecl_count++] = strdup(name);
}

static bool env_declared_global(SxlEnv *e, const char *name) {
    for (size_t i = 0; i < e->gdecl_count; i++)
        if (strcmp(e->gdecl[i], name) == 0) return true;
    return false;
}

static bool env_declared_nonlocal(SxlEnv *e, const char *name) {
    for (size_t i = 0; i < e->ndecl_count; i++)
        if (strcmp(e->ndecl[i], name) == 0) return true;
    return false;
}

static void env_set(SxlEnv *e, const char *name, SxlValue v) {
    /* `global x` routes every assignment to the globals scope. */
    if (env_declared_global(e, name)) {
        scope_set(e->globals, name, v);
        return;
    }
    /* `nonlocal x` updates the nearest enclosing function scope. */
    if (env_declared_nonlocal(e, name)) {
        for (SxlScope *s = e->locals ? e->locals->parent : NULL; s; s = s->parent) {
            for (size_t i = 0; i < s->count; i++) {
                if (strcmp(s->names[i], name) == 0) {
                    value_release(s->vals[i]);
                    s->vals[i] = value_retain(v);
                    return;
                }
            }
        }
        /* No existing enclosing binding: create one in the parent scope so
         * the write is not silently lost. */
        if (e->locals && e->locals->parent) {
            scope_set(e->locals->parent, name, v);
            return;
        }
        scope_set(e->locals, name, v);
        return;
    }
    /* Plain assignment: update an existing binding in the enclosing local
     * scope chain (never the globals scope - top-level names are only
     * written through `global`), otherwise define it in the current scope. */
    for (SxlScope *s = e->locals; s && s != e->globals; s = s->parent) {
        for (size_t i = 0; i < s->count; i++) {
            if (strcmp(s->names[i], name) == 0) {
                value_release(s->vals[i]);
                s->vals[i] = value_retain(v);
                return;
            }
        }
    }
    scope_set(e->locals, name, v);
}

static bool env_set_existing(SxlEnv *e, const char *name, SxlValue v) {
    SxlScope *s = e->locals;
    while (s) {
        for (size_t i = 0; i < s->count; i++) {
            if (strcmp(s->names[i], name) == 0) {
                value_release(s->vals[i]);
                s->vals[i] = value_retain(v);
                return true;
            }
        }
        s = s->parent;
    }
    if (e->globals != e->locals) {
        s = e->globals;
        for (size_t i = 0; i < s->count; i++) {
            if (strcmp(s->names[i], name) == 0) {
                value_release(s->vals[i]);
                s->vals[i] = value_retain(v);
                return true;
            }
        }
    }
    return false;
}

static void env_set_global(SxlEnv *e, const char *name, SxlValue v) {
    scope_set(e->globals, name, v);
}

/* `del name`: if the env has a `global name` declaration, the binding lives
 * in globals; otherwise it lives in the local chain. We try the locals first
 * (Python semantics: del removes the nearest binding) then fall back to
 * globals only when this scope explicitly declared the name global. Returns
 * true on a successful unbind. */
static bool env_remove(SxlEnv *e, const char *name) {
    if (env_declared_global(e, name)) {
        return scope_remove(e->globals, name);
    }
    if (scope_remove(e->locals, name)) return true;
    if (e->globals != e->locals) return scope_remove(e->globals, name);
    return false;
}

/* ---------- heap objects & refcounting ---------- */

static SxlObject *obj_new(ValKind kind) {
    SxlObject *o = calloc(1, sizeof(SxlObject));
    o->refcount = 1;
    o->str = NULL;
    /* tag the kind via the value that wraps it; we don't store kind on obj */
    (void)kind;
    return o;
}

static SxlValue obj_wrap(SxlObject *o) {
    SxlValue v = {0};
    v.kind = VAL_STRING;  /* placeholder; caller overwrites */
    v.u.obj = o;
    return v;
}

/* ---- Phase 4 (v1.10.0): arena-backed list/dict/set backing arrays ----
 *
 * While a scratch-arena scope is active (one per user-function call, when
 * --arena is on), list/dict/set backing arrays are bump-allocated from the
 * arena instead of malloc/realloc. Each backed object is linked into the
 * scope's registry. On object death the arrays are NOT free()d - they are
 * reclaimed when the scope ends. On scope leave, objects still alive are
 * evacuated to the refcounted heap (arrays copied out, link dropped).
 * Backing arrays larger than ARENA_MAX_BACKING bytes go straight to the
 * heap: arena growth is copy-based, so huge arrays would waste memory. */
#define ARENA_MAX_BACKING (64 * 1024)

static void arena_link(SxlObject *o, SxlArenaScope *scope) {
    if (!scope || o->arena_prev || o->arena_next) return;
    SxlObject *head = (SxlObject *)scope->objs_head;
    o->arena_prev = NULL;
    o->arena_next = head;
    if (head) head->arena_prev = o;
    scope->objs_head = o;
}

static void arena_unlink(SxlObject *o) {
    /* Called only while o->backing_arena is still set (both callers
     * guard on it), so a NULL prev always means "o is the head of its
     * scope's registry" - including the single-object case (next ==
     * NULL), which MUST be unlinked too or the leave-time eviction
     * never terminates. */
    if (o->arena_prev) {
        if (o->arena_next) o->arena_next->arena_prev = o->arena_prev;
        o->arena_prev->arena_next = o->arena_next;
    } else {
        SxlArenaScope *s = sxl_arena_scope_current();
        while (s && (SxlObject *)s->objs_head != o) s = s->parent;
        if (s) s->objs_head = o->arena_next;
        if (o->arena_next) o->arena_next->arena_prev = NULL;
    }
    o->arena_prev = o->arena_next = NULL;
    o->backing_arena = 0;
}

/* Copy every arena-backed array of o to the heap and unlink. Called from
 * the arena eviction callback (scope leave) and before array handoffs. */
static void obj_evacuate(SxlObject *o) {
    if (!o->backing_arena) return;
    if (o->list) {
        size_t cap = o->list_cap ? o->list_cap : o->list_count;
        SxlValue *nu = (SxlValue *)malloc(cap * sizeof(SxlValue));
        if (o->list_count) memcpy(nu, o->list, o->list_count * sizeof(SxlValue));
        o->list = nu;
    }
    if (o->keys) {
        size_t cap = o->key_cap ? o->key_cap : o->key_count;
        SxlValue *nk = (SxlValue *)malloc(cap * sizeof(SxlValue));
        SxlValue *nv = (SxlValue *)malloc(cap * sizeof(SxlValue));
        if (o->key_count) {
            memcpy(nk, o->keys, o->key_count * sizeof(SxlValue));
            memcpy(nv, o->vals, o->key_count * sizeof(SxlValue));
        }
        o->keys = nk; o->vals = nv;
    }
    arena_unlink(o);
}

/* Eviction callback handed to the arena layer: runs for every object
 * still linked into a scope when the scope ends. */
static void rt_arena_evict(void *p) {
    obj_evacuate((SxlObject *)p);
}

static void dict_index_free(SxlObject *o);

/* Grow (or allocate) o->list to new_cap elements. */
static void obj_grow_list(SxlObject *o, size_t new_cap) {
    size_t bytes = new_cap * sizeof(SxlValue);
    if (o->backing_arena) {
        SxlArenaScope *sc = sxl_arena_scope_current();
        if (sc && bytes <= ARENA_MAX_BACKING) {
            SxlValue *nu = (SxlValue *)sxl_arena_alloc(sc->arena, bytes);
            if (o->list && o->list_count)
                memcpy(nu, o->list, o->list_count * sizeof(SxlValue));
            o->list = nu;
            return;
        }
        /* no scope active anymore, or too big: evacuate once */
        obj_evacuate(o);
        o->list = (SxlValue *)realloc(o->list, bytes);
        return;
    }
    o->list = (SxlValue *)realloc(o->list, bytes);
}

/* ---- v1.19.0-wip Phase D: the flat i64 mirror ----
 * Non-NULL flat means every element of list[0..list_count) is VAL_INT or
 * VAL_BOOL and flat[i] mirrors list[i]'s payload. The boxed array stays
 * the source of truth; the mirror is a pure read-side accelerator for
 * GET_LIST_I (vm.c fast path + the JIT's native emit_get_list). Killing
 * it is always safe: reads fall back to the boxed path. */
static void flat_kill(SxlObject *o) {
    if (o->flat) { free(o->flat); o->flat = NULL; o->flat_cap = 0; }
}

static void flat_grow(SxlObject *o, size_t new_cap) {
    if (!o->flat) return;
    sxl_i64 *nu = (sxl_i64 *)realloc(o->flat, new_cap * sizeof(sxl_i64));
    if (!nu) { o->flat = NULL; o->flat_cap = 0; return; }  /* kill on OOM */
    o->flat = nu;
    o->flat_cap = new_cap;
}

static void flat_push(SxlObject *o, SxlValue item) {
    if (item.kind != VAL_INT && item.kind != VAL_BOOL) { flat_kill(o); return; }
    if (!o->flat) {
        /* the mirror only builds from element 0 - a list whose first
         * element was boxed non-int never had a truthful prefix */
        if (o->list_count != 1) return;
        o->flat = (sxl_i64 *)calloc(o->list_cap ? o->list_cap : 8, sizeof(sxl_i64));
        if (!o->flat) return;
        o->flat_cap = o->list_cap ? o->list_cap : 8;
    }
    if (o->flat_cap < o->list_count) { flat_grow(o, o->list_cap); if (!o->flat) return; }
    o->flat[o->list_count - 1] = item.kind == VAL_INT ? item.u.i : (sxl_i64)item.u.b;
}

/* Grow (or allocate) o->keys + o->vals to new_cap elements. */
static void obj_grow_dict(SxlObject *o, size_t new_cap) {
    size_t bytes = new_cap * sizeof(SxlValue);
    if (o->backing_arena) {
        SxlArenaScope *sc = sxl_arena_scope_current();
        if (sc && bytes <= ARENA_MAX_BACKING) {
            SxlValue *nk = (SxlValue *)sxl_arena_alloc(sc->arena, bytes);
            SxlValue *nv = (SxlValue *)sxl_arena_alloc(sc->arena, bytes);
            if (o->keys && o->key_count) {
                memcpy(nk, o->keys, o->key_count * sizeof(SxlValue));
                memcpy(nv, o->vals, o->key_count * sizeof(SxlValue));
            }
            o->keys = nk; o->vals = nv;
            return;
        }
        obj_evacuate(o);
        o->keys = (SxlValue *)realloc(o->keys, bytes);
        o->vals = (SxlValue *)realloc(o->vals, bytes);
        dict_index_free(o);
        return;
    }
    o->keys = (SxlValue *)realloc(o->keys, bytes);
    o->vals = (SxlValue *)realloc(o->vals, bytes);
    dict_index_free(o);
}

/* Mark a fresh list/dict/set object as arena-backed when a scope is
 * active and --arena is on. */
static void obj_maybe_arena(SxlObject *o) {
    if (sxl_arena_enabled && sxl_arena_scope_current()) {
        o->backing_arena = 1;
        arena_link(o, sxl_arena_scope_current());
    }
}

static void obj_retain(SxlObject *o) {
    if (o && o->refcount != SXL_REF_IMMORTAL) o->refcount++;
}

static void obj_free_contents(SxlObject *o) {
    /* free contents. Arena-backed arrays are not free()d: their memory
     * belongs to the scratch arena and is reclaimed when the scope ends.
     * The flag must be captured BEFORE arena_unlink clears it. Inline
     * (small) strings have no separate block to free. */
    if (o->str && o->str != o->in_str) free(o->str);
    dict_index_free(o);
    int was_arena = o->backing_arena;
    if (was_arena) arena_unlink(o);
    if (o->list) {
        for (size_t i = 0; i < o->list_count; i++) value_release(o->list[i]);
        if (!was_arena) free(o->list);
    }
    if (o->flat) { free(o->flat); o->flat = NULL; o->flat_cap = 0; }
    if (o->keys) {
        for (size_t i = 0; i < o->key_count; i++) value_release(o->keys[i]);
        if (!was_arena) free(o->keys);
    }
    if (o->vals) {
        for (size_t i = 0; i < o->val_count; i++) value_release(o->vals[i]);
        if (!was_arena) free(o->vals);
    }
    if (o->closure) env_free(o->closure);
    if (o->class_env) env_free(o->class_env);
    if (o->attrs) env_free(o->attrs);
    if (o->module_env) env_free(o->module_env);
    if (o->cls) { value_release(*o->cls); free(o->cls); }
    if (o->conc) sxl_conc_release_object(o->conc, o->conc_kind);
    free(o);
}

static void obj_release(SxlObject *o) {
    if (!o) return;
    if (o->refcount == SXL_REF_IMMORTAL) return;   /* v1.38.0: char cache */
    o->refcount--;
    if (o->refcount > 0) return;
    obj_free_contents(o);
}

/* v1.11.0 JIT: free an object whose refcount has ALREADY been decremented
 * to zero by inline machine code (the fast path of native GET_LIST_O).
 * Mirrors obj_release minus the decrement. Exported via rt_bridge.h. */
void sxl_rt_release_assume_zero(SxlObject *o) {
    if (o) obj_free_contents(o);
}

static SxlValue value_retain(SxlValue v) {
    if (v.kind == VAL_STRING || v.kind == VAL_LIST || v.kind == VAL_TUPLE ||
        v.kind == VAL_DICT || v.kind == VAL_SET || v.kind == VAL_FUNC ||
        v.kind == VAL_BUILTIN || v.kind == VAL_BOUND || v.kind == VAL_CLASS ||
        v.kind == VAL_INSTANCE || v.kind == VAL_RANGE || v.kind == VAL_MODULE ||
        v.kind == VAL_ITER ||
        v.kind == VAL_THREAD || v.kind == VAL_LOCK || v.kind == VAL_CORO) {
        obj_retain(v.u.obj);
    }
    return v;
}

static void value_release(SxlValue v) {
    if (v.kind == VAL_STRING || v.kind == VAL_LIST || v.kind == VAL_TUPLE ||
        v.kind == VAL_DICT || v.kind == VAL_SET || v.kind == VAL_FUNC ||
        v.kind == VAL_BUILTIN || v.kind == VAL_BOUND || v.kind == VAL_CLASS ||
        v.kind == VAL_INSTANCE || v.kind == VAL_RANGE || v.kind == VAL_MODULE ||
        v.kind == VAL_ITER ||
        v.kind == VAL_THREAD || v.kind == VAL_LOCK || v.kind == VAL_CORO) {
        obj_release(v.u.obj);
    }
}

/* ---------- value constructors ---------- */

static SxlValue make_none(void) {
    SxlValue v = {0}; v.kind = VAL_NONE; return v;
}
static SxlValue make_bool(bool b) {
    SxlValue v = {0}; v.kind = VAL_BOOL; v.u.b = b; return v;
}
static SxlValue make_int(sxl_i64 i) {
    SxlValue v = {0}; v.kind = VAL_INT; v.u.i = i; return v;
}
static SxlValue make_float(sxl_f64 f) {
    SxlValue v = {0}; v.kind = VAL_FLOAT; v.u.f = f; return v;
}
/* strings up to this many bytes are stored inline in the object */
#define SXL_SSO_MAX 23

static void sxl_str_classify(SxlObject *o);   /* v1.39.0 fwd */
static SxlValue sxl_big_shl_i64(sxl_i64 x, sxl_i64 y);   /* v1.39.0 fwd */
static SxlValue make_string(const char *s, size_t n) {
    SxlValue v = {0};
    v.kind = VAL_STRING;
    SxlObject *o = obj_new(VAL_STRING);
    o->str_len = n;
    if (n <= SXL_SSO_MAX) {
        memcpy(o->in_str, s, n);
        o->in_str[n] = 0;
        o->str = o->in_str;
    } else {
        o->str = malloc(n + 1);
        memcpy(o->str, s, n);
        o->str[n] = 0;
    }
    /* v1.38.0/v1.39.0: pay the character scan ONCE at creation so every
     * later len()/index/slice on this string is O(1) (see eval.h) */
    sxl_str_classify(o);
    v.u.obj = o;
    return v;
}

/* v1.39.0: classify a string in ONE pass - pure ASCII, valid UTF-8 with
 * multi-byte characters, or invalid UTF-8 (binary). Binary payloads
 * (gzip magic, chr(128..255), raw file bytes) get byte semantics:
 * len() == byte length and s[i] is the i-th byte. */
static void sxl_str_classify(SxlObject *o) {
    const char *s = o->str;
    size_t n = o->str_len;
    size_t cnt = 0;
    bool ascii = true;
    bool valid = true;
    for (size_t q = 0; q < n; q++) {
        unsigned char b = (unsigned char)s[q];
        if (b < 0x80) { cnt++; continue; }
        ascii = false;
        size_t need;
        if ((b & 0xE0) == 0xC0) need = 1;
        else if ((b & 0xF0) == 0xE0) need = 2;
        else if ((b & 0xF8) == 0xF0) need = 3;
        else { valid = false; break; }
        if (q + need >= n) { valid = false; break; }
        bool cont = true;
        for (size_t k = 1; k <= need; k++)
            if (((unsigned char)s[q + k] & 0xC0) != 0x80) { cont = false; break; }
        if (!cont) { valid = false; break; }
        cnt++;
        q += need;
    }
    if (ascii) o->str_ascii = 1;
    else o->str_ascii = valid ? 2 : 3;
    o->str_nchars = (o->str_ascii == 3) ? n : cnt;
}

/* v1.38.0: lazily memoized code point count for strings built without
 * make_string (flag stays "unknown") */
static size_t sxl_str_nchars(SxlObject *o) {
    if (o->str_ascii != 0) return o->str_nchars;
    sxl_str_classify(o);
    return o->str_nchars;
}

static bool sxl_str_is_ascii(SxlObject *o) {
    if (o->str_ascii == 0) (void)sxl_str_nchars(o);
    return o->str_ascii == 1;
}

/* v1.39.0: byte-indexed strings = pure ASCII or binary (invalid UTF-8) */
static bool sxl_str_is_bytewise(SxlObject *o) {
    if (o->str_ascii == 0) (void)sxl_str_nchars(o);
    return o->str_ascii == 1 || o->str_ascii == 3;
}

/* v1.38.0: immortal 1-char string cache - hot parse loops read millions
 * of single characters; previously every read heap-allocated an object. */
static SxlObject *g_char_cache[128];
static SxlValue sxl_char_cached(unsigned char b) {
    SxlObject *o = g_char_cache[b];
    if (!o) {
        o = obj_new(VAL_STRING);
        o->in_str[0] = (char)b;
        o->in_str[1] = 0;
        o->str = o->in_str;
        o->str_len = 1;
        o->str_ascii = 1;
        o->str_nchars = 1;
        o->refcount = SXL_REF_IMMORTAL;
        g_char_cache[b] = o;
    }
    SxlValue v = {0};
    v.kind = VAL_STRING;
    v.u.obj = o;
    return v;
}
static SxlValue make_string_c(const char *s) { return make_string(s, strlen(s)); }

static SxlValue make_list(void) {
    SxlValue v = {0};
    v.kind = VAL_LIST;
    v.u.obj = obj_new(VAL_LIST);
    obj_maybe_arena(v.u.obj);
    return v;
}
static SxlValue make_dict(void) {
    SxlValue v = {0};
    v.kind = VAL_DICT;
    v.u.obj = obj_new(VAL_DICT);
    obj_maybe_arena(v.u.obj);
    return v;
}
static SxlValue make_set(void) {
    SxlValue v = {0};
    v.kind = VAL_SET;
    v.u.obj = obj_new(VAL_SET);
    obj_maybe_arena(v.u.obj);
    return v;
}
static bool set_contains(SxlValue set, SxlValue item) {
    for (size_t i = 0; i < set.u.obj->list_count; i++) {
        bool eq;
        if (value_equals(set.u.obj->list[i], item, &eq) && eq) return true;
    }
    return false;
}
/* Add an element, keeping the set unique (no-op when already present). */
static void set_add(SxlValue set, SxlValue item) {
    if (set_contains(set, item)) return;
    SxlObject *o = set.u.obj;
    if (o->list_count >= o->list_cap) {
        o->list_cap = o->list_cap ? o->list_cap * 2 : 8;
        obj_grow_list(o, o->list_cap);
    }
    o->list[o->list_count++] = value_retain(item);
}

static SxlValue make_range(sxl_i64 start, sxl_i64 stop, sxl_i64 step) {
    SxlValue v = {0};
    v.kind = VAL_RANGE;
    SxlObject *o = obj_new(VAL_RANGE);
    o->range_start = start; o->range_stop = stop; o->range_step = step;
    v.u.obj = o;
    return v;
}

static void list_push(SxlValue list, SxlValue item) {
    SxlObject *o = list.u.obj;
    if (o->list_count >= o->list_cap) {
        o->list_cap = o->list_cap ? o->list_cap * 2 : 8;
        obj_grow_list(o, o->list_cap);
        flat_grow(o, o->list_cap);
    }
    o->list[o->list_count++] = value_retain(item);
    flat_push(o, item);
}

/* ---- v1.11.0 dict hash index ---- */
#define DICT_EMPTY_SLOT 0xFFFFFFFFu

static uint32_t dict_hash(const char *s, size_t n) {
    uint32_t h = 2166136261u;                 /* FNV-1a */
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h ? h : 1;
}

/* v1.38.0: memoized per-object hash - strings are immutable, the hash is
 * computed once and dict lookups stop re-hashing hot keys */
static uint32_t sxl_str_hash_memo(SxlObject *o) {
    if (!o->str_hash_ok) {
        o->str_hash_ = dict_hash(o->str, o->str_len);
        o->str_hash_ok = 1;
    }
    return o->str_hash_;
}

/* dict_find variant that takes a pre-computed full hash */
static void dict_index_build(SxlObject *o);
static ptrdiff_t dict_find_h(SxlObject *o, const char *kstr, size_t kstrlen, uint32_t hv) {
    if (o->key_count == 0) return -1;
    if (!o->dbuckets) dict_index_build(o);
    uint32_t h = hv & o->dmask;
    for (uint32_t s = o->dbuckets[h]; s != DICT_EMPTY_SLOT; s = (uint32_t)o->dnext[s]) {
        SxlValue k = o->keys[s];
        if (k.kind == VAL_STRING &&
            k.u.obj->str_len == kstrlen &&
            memcmp(k.u.obj->str, kstr, kstrlen) == 0)
            return (ptrdiff_t)s;
    }
    return -1;
}

static void dict_index_free(SxlObject *o) {
    free(o->dbuckets); free(o->dnext);
    o->dbuckets = NULL; o->dnext = NULL; o->dmask = 0;
}

/* (Re)build the index over the current keys array. */
static void dict_index_build(SxlObject *o) {
    if (o->key_count == 0) { dict_index_free(o); return; }
    uint32_t want = 16;
    while (want < (uint32_t)o->key_count * 2) want <<= 1;
    if (o->dbuckets && o->dmask + 1 == want) {
        /* right size already: refill in place */
        memset(o->dbuckets, 0xFF, (size_t)want * sizeof(uint32_t));
    } else {
        free(o->dbuckets);
        o->dbuckets = (uint32_t *)malloc((size_t)want * sizeof(uint32_t));
        o->dmask = want - 1;
        if (o->dnext) free(o->dnext);
        o->dnext = (int32_t *)malloc((size_t)(o->key_cap ? o->key_cap : o->key_count) * sizeof(int32_t));
    }
    memset(o->dbuckets, 0xFF, (size_t)want * sizeof(uint32_t));
    for (size_t i = 0; i < o->key_count; i++) {
        SxlValue k = o->keys[i];
        uint32_t h = sxl_str_hash_memo(k.u.obj) & o->dmask;   /* v1.38.0 */
        o->dnext[i] = (int32_t)o->dbuckets[h];
        o->dbuckets[h] = (uint32_t)i;
    }
}

/* Find the slot of key (kstr, klen). Returns -1 when absent. Builds the
 * index lazily; the linear-scan fallback is kept for the (rare) case
 * where the index cannot be built. */
static ptrdiff_t dict_find(SxlObject *o, const char *kstr, size_t kstrlen) {
    if (o->key_count == 0) return -1;
    if (!o->dbuckets) dict_index_build(o);
    uint32_t h = dict_hash(kstr, kstrlen) & o->dmask;
    for (uint32_t s = o->dbuckets[h]; s != DICT_EMPTY_SLOT; s = (uint32_t)o->dnext[s]) {
        SxlValue k = o->keys[s];
        if (k.kind == VAL_STRING &&
            k.u.obj->str_len == kstrlen &&
            memcmp(k.u.obj->str, kstr, kstrlen) == 0)
            return (ptrdiff_t)s;
    }
    return -1;
}

/* Append a freshly-pushed key (at slot key_count-1) to the index. */
static void dict_index_add_last(SxlObject *o) {
    if (!o->dbuckets) return;                  /* lazy build later */
    size_t i = o->key_count - 1;
    SxlValue k = o->keys[i];
    uint32_t h = sxl_str_hash_memo(k.u.obj) & o->dmask;   /* v1.38.0 */
    o->dnext[i] = (int32_t)o->dbuckets[h];
    o->dbuckets[h] = (uint32_t)i;
}

static bool dict_set(SxlValue dict, SxlValue key, SxlValue val) {
    /* Match by stringified key for non-string keys. */
    char *kbuf = NULL; size_t klen = 0;
    char tmp[32];
    const char *kstr; size_t kstrlen;
    if (key.kind == VAL_STRING) {
        kstr = key.u.obj->str; kstrlen = key.u.obj->str_len;
    } else if (key.kind == VAL_INT) {
        snprintf(tmp, sizeof(tmp), "%lld", (long long)key.u.i);
        kstr = tmp; kstrlen = strlen(tmp);
    } else if (key.kind == VAL_BOOL) {
        kstr = key.u.b ? "true" : "false"; kstrlen = strlen(kstr);
    } else {
        /* fall back to stringified form */
        char *out = NULL; size_t out_len = 0, out_cap = 0;
        sxl_value_str(key, &out, &out_len, &out_cap, false);
        kbuf = malloc(out_len + 1); memcpy(kbuf, out, out_len); kbuf[out_len] = 0;
        kstr = kbuf; kstrlen = out_len;
        free(out);
    }
    SxlObject *o = dict.u.obj;
    ptrdiff_t slot = (key.kind == VAL_STRING)
        ? dict_find_h(o, kstr, kstrlen, sxl_str_hash_memo(key.u.obj))   /* v1.38.0 */
        : dict_find(o, kstr, kstrlen);
    if (slot >= 0) {
        value_release(o->vals[slot]);
        o->vals[slot] = value_retain(val);
        free(kbuf);
        return true;
    }
    if (o->key_count >= o->key_cap) {
        o->key_cap = o->key_cap ? o->key_cap * 2 : 8;
        obj_grow_dict(o, o->key_cap);
        dict_index_free(o);                    /* rebuilt lazily / below   */
    }
    SxlValue k = (key.kind == VAL_STRING) ? value_retain(key) : make_string(kstr, kstrlen);
    o->keys[o->key_count] = k;
    o->vals[o->key_count] = value_retain(val);
    o->key_count++;
    /* v1.14.0 fix: val_count was never incremented, so dict.values() (and
     * everything reading val_count) returned an empty list since dicts
     * were introduced. keys[] and vals[] grow together under key_cap. */
    o->val_count++;
    dict_index_add_last(o);
    free(kbuf);
    return true;
}

static bool dict_get(SxlValue dict, SxlValue key, SxlValue *out) {
    char tmp[32];
    const char *kstr; size_t kstrlen;
    if (key.kind == VAL_STRING) {
        kstr = key.u.obj->str; kstrlen = key.u.obj->str_len;
    } else if (key.kind == VAL_INT) {
        snprintf(tmp, sizeof(tmp), "%lld", (long long)key.u.i);
        kstr = tmp; kstrlen = strlen(tmp);
    } else if (key.kind == VAL_BOOL) {
        kstr = key.u.b ? "true" : "false"; kstrlen = strlen(kstr);
    } else {
        return false;
    }
    SxlObject *o = dict.u.obj;
    ptrdiff_t slot = (key.kind == VAL_STRING)
        ? dict_find_h(o, kstr, kstrlen, sxl_str_hash_memo(key.u.obj))   /* v1.38.0 */
        : dict_find(o, kstr, kstrlen);
    if (slot >= 0) {
        *out = o->vals[slot];
        return true;
    }
    return false;
}

/* ---------- value stringification ---------- */

static void str_append(char **out, size_t *len, size_t *cap, const char *s, size_t n) {
    if (*len + n + 1 > *cap) {
        while (*len + n + 1 > *cap) *cap = *cap ? *cap * 2 : 32;
        *out = realloc(*out, *cap);
    }
    memcpy(*out + *len, s, n);
    *len += n;
    (*out)[*len] = 0;
}
static void str_append_c(char **out, size_t *len, size_t *cap, const char *s) {
    str_append(out, len, cap, s, strlen(s));
}
static void str_append_int(char **out, size_t *len, size_t *cap, sxl_i64 i) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)i);
    str_append(out, len, cap, buf, (size_t)n);
}
static void str_append_float(char **out, size_t *len, size_t *cap, sxl_f64 f) {
    /* Print floats like Python: integers-as-floats get a trailing .0 */
    char buf[64];
    if (f == (sxl_f64)(sxl_i64)f && fabs(f) < 1e16) {
        int n = snprintf(buf, sizeof(buf), "%.1f", f);
        str_append(out, len, cap, buf, (size_t)n);
    } else {
        int n = snprintf(buf, sizeof(buf), "%g", f);
        str_append(out, len, cap, buf, (size_t)n);
    }
}

/* v1.35.0: depth guard - a self-referential list (x.append(x)) recursed
 * unbounded in the display string builder and segfaulted. At depth >= 24
 * containers render as [...] / {...} like Python's cycle elision; no
 * segfault, honest output. _Thread_local: the concurrent runtime prints
 * from worker threads too. */
static _Thread_local int sxl_str_depth = 0;
static void sxl_value_str_inner(SxlValue v, char **out, size_t *out_len, size_t *out_cap, bool repr);

void sxl_value_str(SxlValue v, char **out, size_t *out_len, size_t *out_cap, bool repr) {
    if (sxl_str_depth >= 24) {
        switch (v.kind) {
            case VAL_LIST: case VAL_TUPLE: str_append_c(out, out_len, out_cap, "[...]"); return;
            case VAL_DICT: case VAL_SET:   str_append_c(out, out_len, out_cap, "{...}"); return;
            default: break;
        }
    }
    sxl_str_depth++;
    sxl_value_str_inner(v, out, out_len, out_cap, repr);
    sxl_str_depth--;
}

static void sxl_value_str_inner(SxlValue v, char **out, size_t *out_len, size_t *out_cap, bool repr) {
    switch (v.kind) {
        case VAL_NONE:    str_append_c(out, out_len, out_cap, "None"); return;
        case VAL_BIG: {
            /* sign marker '+' is internal - only a real minus prints */
            const char *s = v.u.obj->str;
            size_t st = s[0] == '-' ? 0 : 1;
            str_append(out, out_len, out_cap, s + st, v.u.obj->str_len - st);
            return;
        }
        case VAL_BOOL:    str_append_c(out, out_len, out_cap, v.u.b ? "True" : "False"); return;
        case VAL_INT:     str_append_int(out, out_len, out_cap, v.u.i); return;
        case VAL_FLOAT:   str_append_float(out, out_len, out_cap, v.u.f); return;
        case VAL_STRING:
            if (repr) {
                str_append_c(out, out_len, out_cap, "'");
                for (size_t i = 0; i < v.u.obj->str_len; i++) {
                    char c = v.u.obj->str[i];
                    if (c == '\'') str_append_c(out, out_len, out_cap, "\\'");
                    else if (c == '\\') str_append_c(out, out_len, out_cap, "\\\\");
                    else if (c == '\n') str_append_c(out, out_len, out_cap, "\\n");
                    else if (c == '\t') str_append_c(out, out_len, out_cap, "\\t");
                    else if (c == '\r') str_append_c(out, out_len, out_cap, "\\r");
                    else str_append(out, out_len, out_cap, &c, 1);
                }
                str_append_c(out, out_len, out_cap, "'");
            } else {
                str_append(out, out_len, out_cap, v.u.obj->str, v.u.obj->str_len);
            }
            return;
        case VAL_LIST: case VAL_TUPLE: {
            char open = v.kind == VAL_LIST ? '[' : '(';
            char close = v.kind == VAL_LIST ? ']' : ')';
            str_append(out, out_len, out_cap, &open, 1);
            for (size_t i = 0; i < v.u.obj->list_count; i++) {
                if (i) str_append_c(out, out_len, out_cap, ", ");
                sxl_value_str(v.u.obj->list[i], out, out_len, out_cap, true);
            }
            str_append(out, out_len, out_cap, &close, 1);
            return;
        }
        case VAL_DICT: {
            str_append_c(out, out_len, out_cap, "{");
            for (size_t i = 0; i < v.u.obj->key_count; i++) {
                if (i) str_append_c(out, out_len, out_cap, ", ");
                sxl_value_str(v.u.obj->keys[i], out, out_len, out_cap, true);
                str_append_c(out, out_len, out_cap, ": ");
                sxl_value_str(v.u.obj->vals[i], out, out_len, out_cap, true);
            }
            str_append_c(out, out_len, out_cap, "}");
            return;
        }
        case VAL_SET: {
            str_append_c(out, out_len, out_cap, "{");
            for (size_t i = 0; i < v.u.obj->list_count; i++) {
                if (i) str_append_c(out, out_len, out_cap, ", ");
                sxl_value_str(v.u.obj->list[i], out, out_len, out_cap, true);
            }
            str_append_c(out, out_len, out_cap, "}");
            return;
        }
        case VAL_FUNC: {
            const char *name = v.u.obj->func_node && v.u.obj->func_node->u.func.name
                ? v.u.obj->func_node->u.func.name : "<lambda>";
            char buf[128];
            int n = snprintf(buf, sizeof(buf), "<function %s>", name);
            str_append(out, out_len, out_cap, buf, (size_t)n);
            return;
        }
        case VAL_BUILTIN: {
            char buf[128];
            int n = snprintf(buf, sizeof(buf), "<builtin %s>", v.u.obj->builtin_name);
            str_append(out, out_len, out_cap, buf, (size_t)n);
            return;
        }
        case VAL_BOUND: {
            str_append_c(out, out_len, out_cap, "<bound method>");
            return;
        }
        case VAL_CLASS: {
            /* v1.29.0: a bare enum constructor prints as its tag */
            SxlValue tag;
            if (scope_get(v.u.obj->class_env->locals, "__enum_tag__", &tag)) {
                str_append(out, out_len, out_cap, tag.u.obj->str, tag.u.obj->str_len);
                return;
            }
            const char *name = v.u.obj->class_node && v.u.obj->class_node->u.class_def.name
                ? v.u.obj->class_node->u.class_def.name : "<class>";
            char buf[128];
            int n = snprintf(buf, sizeof(buf), "<class %s>", name);
            str_append(out, out_len, out_cap, buf, (size_t)n);
            return;
        }
        case VAL_INSTANCE: {
            /* v1.29.0: enum values print as Tag(field, ...) */
            SxlValue tag;
            if (v.u.obj->cls &&
                scope_get(v.u.obj->cls->u.obj->class_env->locals, "__enum_tag__", &tag)) {
                str_append(out, out_len, out_cap, tag.u.obj->str, tag.u.obj->str_len);
                SxlValue fv;
                scope_get(v.u.obj->cls->u.obj->class_env->locals, "__enum_fields__", &fv);
                str_append_c(out, out_len, out_cap, "(");
                for (size_t i = 0; i < fv.u.obj->list_count; i++) {
                    if (i) str_append_c(out, out_len, out_cap, ", ");
                    SxlValue av;
                    if (scope_get(v.u.obj->attrs->locals, fv.u.obj->list[i].u.obj->str, &av))
                        sxl_value_str(av, out, out_len, out_cap, repr);
                }
                str_append_c(out, out_len, out_cap, ")");
                return;
            }
            /* v1.41.0: __str__ renders the instance for print/str/concat
             * (repr keeps the structural form so debugging stays honest).
             * Called through the runtime bridge with the class's globals,
             * so no live environment is needed. */
            if (!repr && v.u.obj->cls && sxl_dunder_depth < 8) {
                SxlValue m;
                if (scope_get(v.u.obj->cls->u.obj->class_env->locals, "__str__", &m) &&
                    m.kind == VAL_FUNC) {
                    SxlObject *b = obj_new(VAL_BOUND);
                    b->receiver = value_retain(v);
                    b->method = value_retain(m);
                    SxlValue bv = {0};
                    bv.kind = VAL_BOUND;
                    bv.u.obj = b;
                    bool sok = true;
                    SxlValue r = sxl_rt_call_value(
                        v.u.obj->cls->u.obj->class_env->globals,
                        bv, NULL, 0, SXL_LOC_HERE(NULL, 0, 0), &sok);
                    value_release(bv);
                    if (sok) {
                        if (r.kind == VAL_STRING) {
                            str_append(out, out_len, out_cap, r.u.obj->str, r.u.obj->str_len);
                            value_release(r);
                            return;
                        }
                        value_release(r);
                    }
                    /* a failing or non-string __str__ falls through to
                     * the structural form - never aborts a print */
                }
            }
            const char *name = v.u.obj->cls && v.u.obj->cls->u.obj->class_node &&
                v.u.obj->cls->u.obj->class_node->u.class_def.name
                ? v.u.obj->cls->u.obj->class_node->u.class_def.name : "object";
            char buf[128];
            int n = snprintf(buf, sizeof(buf), "<%s instance>", name);
            str_append(out, out_len, out_cap, buf, (size_t)n);
            return;
        }
        case VAL_RANGE: {
            char buf[128];
            int n;
            if (v.u.obj->range_step == 1)
                n = snprintf(buf, sizeof(buf), "range(%lld, %lld)",
                    (long long)v.u.obj->range_start, (long long)v.u.obj->range_stop);
            else
                n = snprintf(buf, sizeof(buf), "range(%lld, %lld, %lld)",
                    (long long)v.u.obj->range_start, (long long)v.u.obj->range_stop,
                    (long long)v.u.obj->range_step);
            str_append(out, out_len, out_cap, buf, (size_t)n);
            return;
        }
        case VAL_MODULE: {
            str_append_c(out, out_len, out_cap, "<module>");
            return;
        }
        case VAL_ITER: {
            str_append_c(out, out_len, out_cap, "<iterator>");
            return;
        }
        case VAL_THREAD: {
            char buf[64];
            int n = snprintf(buf, sizeof(buf), "<thread>");
            str_append(out, out_len, out_cap, buf, (size_t)n);
            return;
        }
        case VAL_LOCK: {
            str_append_c(out, out_len, out_cap, "<lock>");
            return;
        }
        case VAL_CORO: {
            str_append_c(out, out_len, out_cap, "<coroutine>");
            return;
        }
    }
}

/* ---------- truthiness & comparison ---------- */

static bool is_truthy(SxlValue v) {
    switch (v.kind) {
        case VAL_NONE:    return false;
        case VAL_BOOL:    return v.u.b;
        case VAL_INT:     return v.u.i != 0;
        case VAL_BIG: {
            const char *s = v.u.obj->str;
            for (size_t k = 1; k < v.u.obj->str_len; k++)
                if (s[k] != '0') return true;
            return false;
        }
        case VAL_FLOAT:   return v.u.f != 0.0;
        case VAL_STRING:  return v.u.obj->str_len > 0;
        case VAL_LIST: case VAL_TUPLE: return v.u.obj->list_count > 0;
        case VAL_DICT:    return v.u.obj->key_count > 0;
        case VAL_SET:     return v.u.obj->list_count > 0;
        default:          return true;
    }
}

static bool value_equals(SxlValue a, SxlValue b, bool *ok) {
    /* v1.37.0-wip: bigints compare equal to ints by value */
    if (a.kind == VAL_BIG || b.kind == VAL_BIG) {
        *ok = true;
        return sxl_big_cmp(a, b) == 0;
    }
    *ok = true;
    /* v1.38.0: identity fast path - the same object is trivially equal to
     * itself. Hot loops comparing single characters against literals hit
     * the immortal char cache, so this collapses the whole strcmp. */
    if (a.kind == b.kind && a.u.obj == b.u.obj) {
        switch (a.kind) {
            case VAL_NONE: case VAL_BOOL: case VAL_INT: case VAL_FLOAT:
                break;   /* not pointers - fall through to real compare */
            default:
                return true;
        }
    }
    if (a.kind != b.kind) {
        /* int/float equality allowed */
        if ((a.kind == VAL_INT && b.kind == VAL_FLOAT) ||
            (a.kind == VAL_FLOAT && b.kind == VAL_INT)) {
            if (a.kind == VAL_INT) return (sxl_f64)a.u.i == b.u.f;
            else return a.u.f == (sxl_f64)b.u.i;
        }
        if (a.kind == VAL_BOOL && b.kind == VAL_INT) return (sxl_i64)a.u.b == b.u.i;
        if (a.kind == VAL_INT && b.kind == VAL_BOOL) return a.u.i == (sxl_i64)b.u.b;
        return false;
    }
    switch (a.kind) {
        case VAL_NONE:   return true;
        case VAL_BOOL:   return a.u.b == b.u.b;
        case VAL_INT:    return a.u.i == b.u.i;
        case VAL_FLOAT:  return a.u.f == b.u.f;
        case VAL_STRING:
            if (a.u.obj == b.u.obj) return true;            /* v1.38.0 */
            return a.u.obj->str_len == b.u.obj->str_len &&
                   memcmp(a.u.obj->str, b.u.obj->str, a.u.obj->str_len) == 0;
        case VAL_LIST: case VAL_TUPLE: {
            if (a.u.obj->list_count != b.u.obj->list_count) return false;
            for (size_t i = 0; i < a.u.obj->list_count; i++) {
                bool ok2;
                if (!value_equals(a.u.obj->list[i], b.u.obj->list[i], &ok2)) return false;
            }
            return true;
        }
        case VAL_SET: {
            /* Order-independent: every member of a must be in b. */
            if (a.u.obj->list_count != b.u.obj->list_count) return false;
            for (size_t i = 0; i < a.u.obj->list_count; i++) {
                if (!set_contains(b, a.u.obj->list[i])) return false;
            }
            return true;
        }
        case VAL_DICT: {
            /* Compare by content: same keys with equal values. */
            if (a.u.obj->key_count != b.u.obj->key_count) return false;
            for (size_t i = 0; i < a.u.obj->key_count; i++) {
                SxlValue bv;
                if (!dict_get(b, a.u.obj->keys[i], &bv)) return false;
                bool ok2;
                if (!value_equals(a.u.obj->vals[i], bv, &ok2)) return false;
            }
            return true;
        }
        case VAL_INSTANCE: {
            /* v1.29.0: enum values compare structurally - same constructor
             * plus equal fields; plain instances stay identity-compared */
            if (a.u.obj->cls && b.u.obj->cls) {
                SxlValue fa, fb;
                bool ae = scope_get(a.u.obj->cls->u.obj->class_env->locals, "__enum_fields__", &fa);
                bool be = scope_get(b.u.obj->cls->u.obj->class_env->locals, "__enum_fields__", &fb);
                if (ae && be) {
                    if (a.u.obj->cls->u.obj != b.u.obj->cls->u.obj) return false;
                    size_t n = fa.u.obj->list_count;
                    if (fb.u.obj->list_count != n) return false;
                    for (size_t i = 0; i < n; i++) {
                        SxlValue av, bv;
                        if (!scope_get(a.u.obj->attrs->locals, fa.u.obj->list[i].u.obj->str, &av)) return false;
                        if (!scope_get(b.u.obj->attrs->locals, fb.u.obj->list[i].u.obj->str, &bv)) return false;
                        bool eok;
                        if (!value_equals(av, bv, &eok)) return false;
                    }
                    return true;
                }
            }
            /* v1.41.0: a class-defined __eq__ overrides identity compare */
            if (a.u.obj->cls && b.u.obj->cls && sxl_dunder_depth < 8) {
                SxlValue m;
                if (scope_get(a.u.obj->cls->u.obj->class_env->locals, "__eq__", &m) &&
                    m.kind == VAL_FUNC) {
                    SxlObject *bo = obj_new(VAL_BOUND);
                    bo->receiver = value_retain(a);
                    bo->method = value_retain(m);
                    SxlValue bnd = {0};
                    bnd.kind = VAL_BOUND;
                    bnd.u.obj = bo;
                    bool eok = true;
                    sxl_dunder_depth++;
                    SxlValue r = sxl_rt_call_value(
                        a.u.obj->cls->u.obj->class_env->globals,
                        bnd, (SxlValue *)&b, 1, SXL_LOC_HERE(NULL, 0, 0), &eok);
                    sxl_dunder_depth--;
                    value_release(bnd);
                    if (eok) {
                        bool res = is_truthy(r);
                        value_release(r);
                        return res;
                    }
                }
            }
            return a.u.obj == b.u.obj;
        }
        default:
            return a.u.obj == b.u.obj;
    }
}

static int value_cmp(SxlValue a, SxlValue b, bool *ok) {
    *ok = true;
    /* v1.37.0-wip: bigints order correctly against ints and bigints */
    if (a.kind == VAL_BIG || b.kind == VAL_BIG)
        return sxl_big_cmp(a, b);
    if (a.kind == VAL_INT && b.kind == VAL_INT) {
        if (a.u.i < b.u.i) return -1; if (a.u.i > b.u.i) return 1; return 0;
    }
    sxl_f64 fa = 0, fb = 0;
    if (a.kind == VAL_INT) fa = (sxl_f64)a.u.i;
    else if (a.kind == VAL_FLOAT) fa = a.u.f;
    else if (a.kind == VAL_BOOL) fa = (sxl_f64)a.u.b;
    else if (a.kind == VAL_STRING && b.kind == VAL_STRING) {
        size_t n = a.u.obj->str_len < b.u.obj->str_len ? a.u.obj->str_len : b.u.obj->str_len;
        int c = memcmp(a.u.obj->str, b.u.obj->str, n);
        if (c != 0) return c < 0 ? -1 : 1;
        if (a.u.obj->str_len < b.u.obj->str_len) return -1;
        if (a.u.obj->str_len > b.u.obj->str_len) return 1;
        return 0;
    } else { *ok = false; return 0; }
    if (b.kind == VAL_INT) fb = (sxl_f64)b.u.i;
    else if (b.kind == VAL_FLOAT) fb = b.u.f;
    else if (b.kind == VAL_BOOL) fb = (sxl_f64)b.u.b;
    else { *ok = false; return 0; }
    if (fa < fb) return -1; if (fa > fb) return 1; return 0;
}

/* ---------- arithmetic ---------- */

/* ============ v1.37.0-wip: VAL_BIG - arbitrary-precision integers ============
 * Decimal sign-magnitude on the object's string storage: str[0] is the sign
 * ('+' or '-') followed by the magnitude digits, no leading zeros. Produced
 * by integer ** on i64 overflow (Python-style exact bigints); supports
 * + - * // % ** equality ordering and printing. Division mirrors the typed
 * ops: // truncates like OP_FLOORDIV_I, % is floor-corrected like OP_MOD_I. */
static SxlValue big_from_parts(const char *mag, size_t n, bool neg) {
    size_t start = 0;
    while (start + 1 < n && mag[start] == '0') start++;
    size_t dn = n - start;
    if (dn == 1 && mag[start] == '0') neg = false;
    SxlValue v = {0};
    v.kind = VAL_BIG;
    v.u.obj = obj_new(VAL_BIG);
    char *s = malloc(dn + 2);
    s[0] = neg ? '-' : '+';
    memcpy(s + 1, mag + start, dn);
    s[dn + 1] = 0;
    v.u.obj->str = s;
    v.u.obj->str_len = dn + 1;
    return v;
}

static SxlValue big_from_i64(sxl_i64 x) {
    bool neg = x < 0;
    unsigned long long m = neg ? (unsigned long long)(-(x + 1)) + 1ULL : (unsigned long long)x;
    char buf[24];
    int n = 0;
    if (!m) buf[n++] = '0';
    while (m) { buf[n++] = (char)('0' + (int)(m % 10)); m /= 10; }
    char mag[24];
    for (int i = 0; i < n; i++) mag[i] = buf[n - 1 - i];
    return big_from_parts(mag, (size_t)n, neg);
}

static SxlValue big_neg(SxlValue v) {
    const char *s = v.u.obj->str;
    bool zero = v.u.obj->str_len == 2 && s[1] == '0';
    SxlValue r = {0};
    r.kind = VAL_BIG;
    r.u.obj = obj_new(VAL_BIG);
    char *ns = malloc(v.u.obj->str_len + 1);
    ns[0] = (s[0] == '-') ? '+' : (zero ? '+' : '-');
    memcpy(ns + 1, s + 1, v.u.obj->str_len - 1);
    ns[v.u.obj->str_len] = 0;
    r.u.obj->str = ns;
    r.u.obj->str_len = v.u.obj->str_len;
    return r;
}

static void big_parts(SxlValue v, const char **mag, size_t *n, bool *neg) {
    const char *s = v.u.obj->str;
    *neg = s[0] == '-';
    *mag = s + 1;
    *n = v.u.obj->str_len - 1;
}

static int cmp_mag(const char *x, size_t nx, const char *y, size_t ny) {
    while (nx > 1 && *x == '0') { x++; nx--; }
    while (ny > 1 && *y == '0') { y++; ny--; }
    if (nx != ny) return nx < ny ? -1 : 1;
    int c = memcmp(x, y, nx);
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

static char *add_mag(const char *x, size_t nx, const char *y, size_t ny, size_t *outn) {
    size_t n = (nx > ny ? nx : ny) + 1;
    char *z = calloc(n + 1, 1);
    int carry = 0;
    for (size_t k = 0; k < n; k++) {
        int d = carry;
        if (k < nx) d += x[nx - 1 - k] - '0';
        if (k < ny) d += y[ny - 1 - k] - '0';
        z[n - 1 - k] = (char)('0' + d % 10);
        carry = d / 10;
    }
    size_t lead = 0;
    while (lead + 1 < n && z[lead] == '0') lead++;
    *outn = n - lead;
    memmove(z, z + lead, *outn + 1);
    return z;
}

/* z = x - y; requires |x| >= |y| */
static char *sub_mag(const char *x, size_t nx, const char *y, size_t ny, size_t *outn) {
    char *z = calloc(nx + 1, 1);
    int borrow = 0;
    for (size_t k = 0; k < nx; k++) {
        int d = x[nx - 1 - k] - '0' - borrow;
        if (k < ny) d -= y[ny - 1 - k] - '0';
        if (d < 0) { d += 10; borrow = 1; } else borrow = 0;
        z[nx - 1 - k] = (char)('0' + d);
    }
    size_t lead = 0;
    while (lead + 1 < nx && z[lead] == '0') lead++;
    *outn = nx - lead;
    memmove(z, z + lead, *outn + 1);
    return z;
}

static char *mul_mag(const char *x, size_t nx, const char *y, size_t ny, size_t *outn) {
    size_t n = nx + ny;
    int *acc = calloc(n, sizeof(int));
    for (size_t i = 0; i < nx; i++) {
        int xi = x[nx - 1 - i] - '0';
        for (size_t j = 0; j < ny; j++)
            acc[i + j] += xi * (y[ny - 1 - j] - '0');
    }
    for (size_t k = 0; k + 1 < n; k++) {
        acc[k + 1] += acc[k] / 10;
        acc[k] %= 10;
    }
    char *z = malloc(n + 1);
    for (size_t k = 0; k < n; k++) z[k] = (char)('0' + acc[n - 1 - k]);
    z[n] = 0;
    free(acc);
    size_t lead = 0;
    while (lead + 1 < n && z[lead] == '0') lead++;
    *outn = n - lead;
    memmove(z, z + lead, *outn + 1);
    return z;
}

/* truncating long division: |x| = q*|y| + r, 0 <= r < |y| */
static void divmod_mag(const char *x, size_t nx, const char *y, size_t ny,
                       char **qout, size_t *qn, char **rout, size_t *rn) {
    char *q = calloc(nx + 2, 1);
    size_t qi = 0;
    char *rem = malloc(2);
    rem[0] = '0';
    size_t rn2 = 1;
    for (size_t k = 0; k < nx; k++) {
        char *t = malloc(rn2 + 2);
        memcpy(t, rem, rn2);
        t[rn2] = x[k];
        t[rn2 + 1] = 0;
        free(rem);
        rem = t;
        rn2++;
        size_t ls = 0;
        while (ls + 1 < rn2 && rem[ls] == '0') ls++;
        if (ls) { memmove(rem, rem + ls, rn2 - ls + 1); rn2 -= ls; }
        int d = 0;
        while (d < 9 && cmp_mag(rem, rn2, y, ny) >= 0) {
            size_t nn;
            char *ns = sub_mag(rem, rn2, y, ny, &nn);
            free(rem);
            rem = ns;
            rn2 = nn;
            d++;
        }
        q[qi++] = (char)('0' + d);
    }
    size_t ql = 0;
    while (ql + 1 < qi && q[ql] == '0') ql++;
    memmove(q, q + ql, qi - ql + 1);
    *qout = q;
    *qn = qi - ql;
    *rout = rem;
    *rn = rn2;
}

static SxlValue big_addsub(SxlValue a, SxlValue b, bool add) {
    const char *am, *bm;
    size_t an, bn;
    bool aneg, bneg;
    big_parts(a, &am, &an, &aneg);
    big_parts(b, &bm, &bn, &bneg);
    bool bsign = add ? bneg : !bneg;
    char *z;
    size_t zn;
    bool neg;
    if (aneg == bsign) {
        z = add_mag(am, an, bm, bn, &zn);
        neg = aneg;
    } else {
        int c = cmp_mag(am, an, bm, bn);
        if (c == 0) return big_from_i64(0);
        if (c > 0) { z = sub_mag(am, an, bm, bn, &zn); neg = aneg; }
        else { z = sub_mag(bm, bn, am, an, &zn); neg = bsign; }
    }
    SxlValue r = big_from_parts(z, zn, neg);
    free(z);
    return r;
}

static SxlValue big_mul_val(SxlValue a, SxlValue b) {
    const char *am, *bm;
    size_t an, bn;
    bool aneg, bneg;
    big_parts(a, &am, &an, &aneg);
    big_parts(b, &bm, &bn, &bneg);
    if ((an == 1 && am[0] == '0') || (bn == 1 && bm[0] == '0')) return big_from_i64(0);
    size_t zn;
    char *z = mul_mag(am, an, bm, bn, &zn);
    SxlValue r = big_from_parts(z, zn, aneg != bneg);
    free(z);
    return r;
}

static SxlValue big_divmod_val(SxlValue a, SxlValue b, bool want_mod, SxlLoc loc, bool *ok) {
    const char *am, *bm;
    size_t an, bn;
    bool aneg, bneg;
    big_parts(a, &am, &an, &aneg);
    big_parts(b, &bm, &bn, &bneg);
    if (bn == 1 && bm[0] == '0') {
        set_error_t(loc, "ZeroDivisionError", "Division by zero");
        *ok = false;
        return make_none();
    }
    char *qm, *rm;
    size_t qn, rn;
    divmod_mag(am, an, bm, bn, &qm, &qn, &rm, &rn);
    SxlValue r;
    if (want_mod) {
        /* mirror OP_MOD_I: truncating remainder with sign of a, then
         * floor-corrected so the result carries the sign of b */
        bool rzero = rn == 1 && rm[0] == '0';
        bool rneg = aneg && !rzero;
        if (rneg && !bneg) {
            size_t nn;
            char *z = sub_mag(bm, bn, rm, rn, &nn);
            free(rm);
            rm = z;
            rn = nn;
            rneg = false;
        } else if (!rneg && bneg && !rzero) {
            size_t nn;
            char *z = sub_mag(bm, bn, rm, rn, &nn);
            free(rm);
            rm = z;
            rn = nn;
            rneg = true;
        }
        r = big_from_parts(rm, rn, rneg);
    } else {
        r = big_from_parts(qm, qn, aneg != bneg);
    }
    free(qm);
    free(rm);
    return r;
}

/* v1.39.0: deopt protocol - a native overflow asks its caller to
 * re-run the call in the dynamic evaluator. SAFE only because the IR
 * builder refuses to lower functions with observable side effects
 * (import-module calls), so a re-run repeats pure computation only. */
/* v1.40.0: the module's side-effectful def names (import-module calls,
 * or calls into such defs - the transitive closure). Those defs stay on
 * the interpreter: the native deopt re-run must never repeat their calls. */
static char *g_se_names[64];
static int   g_se_n;

static __thread int g_deopt_pending;
int sxl_deopt_requested(void) { return g_deopt_pending; }
void sxl_deopt_clear(void) { g_deopt_pending = 0; }
void sxl_deopt_request(void) { g_deopt_pending = 1; }

/* v1.39.0: buffered output for VM/JIT execution. A deopted call's output
 * is discarded (the tree-walker re-emits it), so a partial native run
 * never doubles or corrupts what the user sees. */
static __thread char  *g_outbuf;
static __thread size_t g_outbuf_len, g_outbuf_cap;
static __thread int    g_outbuf_depth;
void sxl_outbuf_enter(void) { g_outbuf_depth++; }
void sxl_outbuf_exit(void) {
    if (--g_outbuf_depth == 0) {
        if (g_outbuf_len && !g_deopt_pending) fwrite(g_outbuf, 1, g_outbuf_len, stdout);
        g_outbuf_len = 0;
    }
}
void sxl_outbuf_write(const char *s, size_t n) {
    if (g_outbuf_depth == 0) { fwrite(s, 1, n, stdout); return; }
    if (g_outbuf_len + n > g_outbuf_cap) {
        size_t want = g_outbuf_cap ? g_outbuf_cap : 256;
        while (g_outbuf_len + n > want) want *= 2;
        g_outbuf = realloc(g_outbuf, want);
        g_outbuf_cap = want;
    }
    memcpy(g_outbuf + g_outbuf_len, s, n);
    g_outbuf_len += n;
}

/* v1.40.0: exact arithmetic entry for the VM/JIT in-place promotion.
 * A typed i64 op that overflowed (or has a promoted bigint operand)
 * calls this with the boxed operands; arith() promotes to bigint and
 * the result is written back into the frame's registers. Execution
 * continues at the next instruction - NO call is re-executed, so side
 * effects (file writes, appends, globals) happen exactly once. */
static SxlValue arith(BinOpKind op, SxlValue a, SxlValue b, SxlLoc loc, bool *ok);
SxlValue sxl_rt_arith_exact(int opkind, SxlValue a, SxlValue b, SxlLoc loc, bool *ok) {
    return arith((BinOpKind)opkind, a, b, loc, ok);
}

/* v1.40.0: bigint -> double for I2F on a promoted register */
double sxl_big_to_f64(SxlValue v) {
    const char *mag; size_t n; bool neg;
    big_parts(v, &mag, &n, &neg);
    char buf[512];
    size_t k = n < 500 ? n : 500;
    memcpy(buf, mag, k);
    buf[k] = 0;
    double d = strtod(buf, NULL);
    return neg ? -d : d;
}

int sxl_big_cmp(SxlValue a, SxlValue b) {
    SxlValue A = a.kind == VAL_BIG ? a : big_from_i64(a.kind == VAL_BOOL ? (sxl_i64)a.u.b : a.u.i);
    SxlValue B = b.kind == VAL_BIG ? b : big_from_i64(b.kind == VAL_BOOL ? (sxl_i64)b.u.b : b.u.i);
    const char *am, *bm;
    size_t an, bn;
    bool aneg, bneg;
    big_parts(A, &am, &an, &aneg);
    big_parts(B, &bm, &bn, &bneg);
    int r;
    if (aneg != bneg) r = aneg ? -1 : 1;
    else {
        int c = cmp_mag(am, an, bm, bn);
        r = aneg ? -c : c;
    }
    if (a.kind != VAL_BIG) value_release(A);
    if (b.kind != VAL_BIG) value_release(B);
    return r;
}

SxlValue sxl_big_pow_i64(sxl_i64 base, sxl_i64 ey) {
    SxlValue acc = big_from_i64(1);
    SxlValue b = big_from_i64(base);
    while (ey > 0) {
        if (ey & 1) { SxlValue t = big_mul_val(acc, b); value_release(acc); acc = t; }
        ey >>= 1;
        if (ey > 0) { SxlValue t = big_mul_val(b, b); value_release(b); b = t; }
    }
    value_release(b);
    return acc;
}

SxlValue sxl_big_arith(BinOpKind op, SxlValue a, SxlValue b, SxlLoc loc, bool *ok) {
    *ok = true;
    SxlValue A = a.kind == VAL_BIG ? a : big_from_i64(a.kind == VAL_BOOL ? (sxl_i64)a.u.b : a.u.i);
    SxlValue B = b.kind == VAL_BIG ? b : big_from_i64(b.kind == VAL_BOOL ? (sxl_i64)b.u.b : b.u.i);
    bool tmpA = a.kind != VAL_BIG, tmpB = b.kind != VAL_BIG;
    SxlValue r;
    switch (op) {
        case BIN_ADD: r = big_addsub(A, B, true); break;
        case BIN_SUB: r = big_addsub(A, B, false); break;
        case BIN_MUL: r = big_mul_val(A, B); break;
        case BIN_FLOORDIV: r = big_divmod_val(A, B, false, loc, ok); break;
        case BIN_MOD: r = big_divmod_val(A, B, true, loc, ok); break;
        case BIN_POW: {
            /* exponent must fit i64 and be non-negative */
            const char *bm;
            size_t bn;
            bool bneg;
            big_parts(B, &bm, &bn, &bneg);
            if (bneg || bn > 18) {
                set_error(loc, "Integer ** exponent too large");
                *ok = false;
                r = make_none();
                break;
            }
            sxl_i64 ey = 0;
            for (size_t k = 0; k < bn; k++) ey = ey * 10 + (bm[k] - '0');
            /* square-and-multiply with a BIG base */
            SxlValue acc = big_from_i64(1);
            SxlValue bas = big_from_i64(0);
            const char *am2;
            size_t an2;
            bool aneg2;
            big_parts(A, &am2, &an2, &aneg2);
            value_release(bas);
            {
                char *mcopy = malloc(an2 + 1);
                memcpy(mcopy, am2, an2);
                mcopy[an2] = 0;
                bas = big_from_parts(mcopy, an2, aneg2);
                free(mcopy);
            }
            while (ey > 0) {
                if (ey & 1) { SxlValue t = big_mul_val(acc, bas); value_release(acc); acc = t; }
                ey >>= 1;
                if (ey > 0) { SxlValue t = big_mul_val(bas, bas); value_release(bas); bas = t; }
            }
            value_release(bas);
            r = acc;
            break;
        }
        case BIN_AND: {
            /* v1.39.0: masking a promoted bigint with a non-negative int -
             * the hash/LCG idiom (h * K overflowing, then h & mask).
             * Python two's-complement semantics: the result = the low 64
             * bits of x AND the mask, which always fits i63. */
            const char *am3, *bm3;
            size_t an3, bn3;
            bool aneg3, bneg3;
            big_parts(A, &am3, &an3, &aneg3);
            big_parts(B, &bm3, &bn3, &bneg3);
            if (bneg3 || (b.kind == VAL_BIG && bn3 > 19)) {
                set_error(loc, "Bitwise & with a negative bigint mask is not supported");
                *ok = false;
                r = make_none();
                break;
            }
            unsigned long long mask = 0;
            for (size_t k = 0; k < bn3; k++) mask = mask * 10 + (unsigned long long)(unsigned char)(bm3[k] - '0');
            unsigned long long lo = 0;
            for (size_t k = 0; k < an3; k++) lo = lo * 10 + (unsigned long long)(unsigned char)(am3[k] - '0');
            if (aneg3) lo = (unsigned long long)0 - lo;
            r = make_int((sxl_i64)(lo & mask));
            break;
        }
        default:
            set_error(loc, "Unsupported operator on big integers");
            *ok = false;
            r = make_none();
    }
    if (tmpA) value_release(A);
    if (tmpB) value_release(B);
    return r;
}

/* v1.39.0: exact shift-left for counts/values that overflow i64 - kept
 * OUT of arith()'s switch so the hot numeric cases stay a small,
 * register-friendly function */
__attribute__((noinline))
static SxlValue sxl_big_shl_i64(sxl_i64 x, sxl_i64 y) {
    if (y >= 64 && x == 0) return make_int(0);
    SxlValue A = big_from_i64(x);
    SxlValue p2 = sxl_big_pow_i64(2, y);
    SxlValue r = big_mul_val(A, p2);
    value_release(A);
    value_release(p2);
    return r;
}

static SxlValue arith(BinOpKind op, SxlValue a, SxlValue b, SxlLoc loc, bool *ok) {
    *ok = true;
    /* String concat and repeat. */
    if (op == BIN_ADD && a.kind == VAL_STRING && b.kind == VAL_STRING) {
        size_t n = a.u.obj->str_len + b.u.obj->str_len;
        char *buf = malloc(n + 1);
        memcpy(buf, a.u.obj->str, a.u.obj->str_len);
        memcpy(buf + a.u.obj->str_len, b.u.obj->str, b.u.obj->str_len);
        buf[n] = 0;
        SxlValue v = make_string(buf, n);
        free(buf);
        return v;
    }
    if (op == BIN_MUL && a.kind == VAL_STRING && b.kind == VAL_INT) {
        sxl_i64 n = b.u.i;
        if (n < 0) n = 0;
        size_t total = a.u.obj->str_len * (size_t)n;
        char *buf = malloc(total + 1);
        for (sxl_i64 i = 0; i < n; i++) {
            memcpy(buf + i * a.u.obj->str_len, a.u.obj->str, a.u.obj->str_len);
        }
        buf[total] = 0;
        SxlValue v = make_string(buf, total);
        free(buf);
        return v;
    }
    if (op == BIN_ADD && (a.kind == VAL_LIST || a.kind == VAL_TUPLE) &&
                         (b.kind == VAL_LIST || b.kind == VAL_TUPLE)) {
        SxlValue out = make_list();
        for (size_t i = 0; i < a.u.obj->list_count; i++) list_push(out, a.u.obj->list[i]);
        for (size_t i = 0; i < b.u.obj->list_count; i++) list_push(out, b.u.obj->list[i]);
        return out;
    }
    if (op == BIN_MUL && (a.kind == VAL_LIST || a.kind == VAL_TUPLE) && b.kind == VAL_INT) {
        SxlValue out = make_list();
        for (sxl_i64 i = 0; i < b.u.i; i++)
            for (size_t j = 0; j < a.u.obj->list_count; j++) list_push(out, a.u.obj->list[j]);
        return out;
    }

    /* Set algebra: | union, & intersection, - difference, ^ symmetric
     * difference. Dicts support | as a merge operator. */
    if (op == BIN_OR && a.kind == VAL_SET && b.kind == VAL_SET) {
        SxlValue out = make_set();
        for (size_t i = 0; i < a.u.obj->list_count; i++) set_add(out, a.u.obj->list[i]);
        for (size_t i = 0; i < b.u.obj->list_count; i++) set_add(out, b.u.obj->list[i]);
        return out;
    }
    if (op == BIN_AND && a.kind == VAL_SET && b.kind == VAL_SET) {
        SxlValue out = make_set();
        for (size_t i = 0; i < a.u.obj->list_count; i++)
            if (set_contains(b, a.u.obj->list[i])) set_add(out, a.u.obj->list[i]);
        return out;
    }
    if (op == BIN_SUB && a.kind == VAL_SET && b.kind == VAL_SET) {
        SxlValue out = make_set();
        for (size_t i = 0; i < a.u.obj->list_count; i++)
            if (!set_contains(b, a.u.obj->list[i])) set_add(out, a.u.obj->list[i]);
        return out;
    }
    if (op == BIN_XOR && a.kind == VAL_SET && b.kind == VAL_SET) {
        SxlValue out = make_set();
        for (size_t i = 0; i < a.u.obj->list_count; i++)
            if (!set_contains(b, a.u.obj->list[i])) set_add(out, a.u.obj->list[i]);
        for (size_t i = 0; i < b.u.obj->list_count; i++)
            if (!set_contains(a, b.u.obj->list[i])) set_add(out, b.u.obj->list[i]);
        return out;
    }
    if (op == BIN_OR && a.kind == VAL_DICT && b.kind == VAL_DICT) {
        SxlValue out = make_dict();
        for (size_t i = 0; i < a.u.obj->key_count; i++)
            dict_set(out, a.u.obj->keys[i], a.u.obj->vals[i]);
        for (size_t i = 0; i < b.u.obj->key_count; i++)
            dict_set(out, b.u.obj->keys[i], b.u.obj->vals[i]);
        return out;
    }

    /* v1.37.0-wip: arbitrary-precision integers take over when either side
     * is a VAL_BIG (produced by ** overflow) */
    if (a.kind == VAL_BIG || b.kind == VAL_BIG)
        return sxl_big_arith(op, a, b, loc, ok);

    /* Numeric ops. Promote bool->int, int->float as needed. */
    bool both_int = (a.kind == VAL_INT || a.kind == VAL_BOOL) &&
                    (b.kind == VAL_INT || b.kind == VAL_BOOL);
    bool any_float = (a.kind == VAL_FLOAT || b.kind == VAL_FLOAT);

    if (both_int) {
        sxl_i64 x = a.kind == VAL_BOOL ? (sxl_i64)a.u.b : a.u.i;
        sxl_i64 y = b.kind == VAL_BOOL ? (sxl_i64)b.u.b : b.u.i;
        switch (op) {
            /* v1.39.0: silent i64 wrap is gone - overflow promotes to the
             * arbitrary-precision bigint exactly like Python semantics.
             * 9223372036854775807 + 1 is 9223372036854775808, not a
             * negative number. */
            case BIN_ADD: {
                sxl_i64 r;
                if (!__builtin_add_overflow(x, y, &r)) return make_int(r);
                return sxl_big_arith(op, a, b, loc, ok);
            }
            case BIN_SUB: {
                sxl_i64 r;
                if (!__builtin_sub_overflow(x, y, &r)) return make_int(r);
                return sxl_big_arith(op, a, b, loc, ok);
            }
            case BIN_MUL: {
                sxl_i64 r;
                if (!__builtin_mul_overflow(x, y, &r)) return make_int(r);
                return sxl_big_arith(op, a, b, loc, ok);
            }
            case BIN_FLOORDIV:
                if (y == 0) { set_error_t(loc, "ZeroDivisionError", "Integer division by zero"); *ok = false; return make_none(); }
                if (y == -1 && x == INT64_MIN) return sxl_big_arith(op, a, b, loc, ok);   /* v1.39.0: exact 2**63 */
                return make_int(x / y);
            case BIN_MOD: {
                if (y == 0) { set_error(loc, "Modulo by zero"); *ok = false; return make_none(); }
                if (y == -1) return make_int(0);   /* C idiv would SIGFPE */
                sxl_i64 r = x % y;
                if ((r != 0) && ((r < 0) != (y < 0))) r += y;
                return make_int(r);
            }
            case BIN_POW: {
                /* v1.34.0: exact integer pow - double pow() rounded 2**100
                 * silently; now multiplies in u64 with overflow detection */
                if (y < 0) return make_float(pow((double)x, (double)y));
                if (y > 64) { return sxl_big_pow_i64(x, y); }   /* v1.37.0-wip: exact bigint instead of an error */
                unsigned long long acc = 1, base = (unsigned long long)(x < 0 ? -(unsigned long long)x : (unsigned long long)x);
                bool neg = (x < 0) && (y % 2 == 1);
                for (sxl_i64 k = 0; k < y; k++) {
                    unsigned long long ov = 0;
                    if (__builtin_mul_overflow(acc, base, &ov)) { return sxl_big_pow_i64(x, y); }
                    acc = ov;
                }
                if (acc > 0x7fffffffffffffffULL && !(neg && acc == 0x8000000000000000ULL)) { return sxl_big_pow_i64(x, y); }
                sxl_i64 r = neg ? -(sxl_i64)acc : (sxl_i64)acc;
                return make_int(r);
            }
            case BIN_AND: return make_int(x & y);
            case BIN_OR:  return make_int(x | y);
            case BIN_XOR: return make_int(x ^ y);
            case BIN_SHL: {
                /* v1.39.0: defined semantics - negative counts error,
                 * overflow promotes to bigint (x << 100 is exact) */
                if (y < 0) { set_error(loc, "Negative shift count"); *ok = false; return make_none(); }
                sxl_i64 r;
                if (y < 64 && !__builtin_mul_overflow(x, (sxl_i64)1 << y, &r)) return make_int(r);
                return sxl_big_shl_i64(x, y);
            }
            case BIN_SHR: {
                if (y < 0) { set_error(loc, "Negative shift count"); *ok = false; return make_none(); }
                if (y >= 64) return make_int(x < 0 ? -1 : 0);   /* arithmetic floor, matches Python */
                return make_int(x >> y);
            }
            case BIN_DIV: {
                if (y == 0) { set_error_t(loc, "ZeroDivisionError", "Division by zero"); *ok = false; return make_none(); }
                return make_float((sxl_f64)x / (sxl_f64)y);
            }
        }
    }
    if (any_float || both_int) {
        sxl_f64 x, y;
        if (a.kind == VAL_FLOAT) x = a.u.f;
        else if (a.kind == VAL_INT) x = (sxl_f64)a.u.i;
        else if (a.kind == VAL_BOOL) x = (sxl_f64)a.u.b;
        else { set_error(loc, "Unsupported operand for arithmetic"); *ok = false; return make_none(); }
        if (b.kind == VAL_FLOAT) y = b.u.f;
        else if (b.kind == VAL_INT) y = (sxl_f64)b.u.i;
        else if (b.kind == VAL_BOOL) y = (sxl_f64)b.u.b;
        else { set_error(loc, "Unsupported operand for arithmetic"); *ok = false; return make_none(); }
        switch (op) {
            case BIN_ADD: return make_float(x + y);
            case BIN_SUB: return make_float(x - y);
            case BIN_MUL: return make_float(x * y);
            case BIN_DIV:
                if (y == 0) { set_error_t(loc, "ZeroDivisionError", "Division by zero"); *ok = false; return make_none(); }
                return make_float(x / y);
            case BIN_FLOORDIV:
                if (y == 0) { set_error_t(loc, "ZeroDivisionError", "Division by zero"); *ok = false; return make_none(); }
                return make_float(floor(x / y));
            case BIN_MOD: {
                if (y == 0) { set_error(loc, "Modulo by zero"); *ok = false; return make_none(); }
                sxl_f64 r = fmod(x, y);
                if (r != 0 && ((r < 0) != (y < 0))) r += y;
                return make_float(r);
            }
            case BIN_POW: return make_float(pow(x, y));
            default: break;
        }
    }
    set_error(loc, "Unsupported operand types for operator");
    *ok = false;
    return make_none();
}

/* ---------- iteration ---------- */

typedef struct {
    SxlValue source;       /* retained */
    size_t   index;        /* for list/tuple/string/dict */
    sxl_i64  range_pos;    /* for ranges */
    bool     exhausted;
    bool     gen_failed;   /* v1.37.0-wip: a generator resume raised */
} IterState;

static bool iter_init(SxlValue src, IterState *st) {
    st->source = value_retain(src);
    st->index = 0;
    st->range_pos = 0;
    st->exhausted = false;
    st->gen_failed = false;
    if (src.kind == VAL_LIST || src.kind == VAL_TUPLE || src.kind == VAL_STRING ||
        src.kind == VAL_DICT || src.kind == VAL_SET) return true;
    if (src.kind == VAL_RANGE) {
        st->range_pos = src.u.obj->range_start;
        return true;
    }
    /* v1.37.0-wip: generators iterate lazily, one resume per next() */
    if (src.kind == VAL_CORO && src.u.obj->conc && src.u.obj->conc_kind == SXL_CONC_GEN) {
        st->gen_failed = false;
        return true;
    }
    return false;
}

static bool iter_next(IterState *st, SxlValue *out) {
    if (st->exhausted) return false;
    SxlValue s = st->source;
    if (s.kind == VAL_LIST || s.kind == VAL_TUPLE || s.kind == VAL_SET) {
        if (st->index >= s.u.obj->list_count) { st->exhausted = true; return false; }
        /* Return a retained copy: callers release the item. */
        *out = value_retain(s.u.obj->list[st->index++]);
        return true;
    }
    if (s.kind == VAL_STRING) {
        if (st->index >= s.u.obj->str_len) { st->exhausted = true; return false; }
        char c = s.u.obj->str[st->index++];
        char buf[2] = {c, 0};
        *out = make_string(buf, 1);
        return true;
    }
    if (s.kind == VAL_DICT) {
        if (st->index >= s.u.obj->key_count) { st->exhausted = true; return false; }
        *out = value_retain(s.u.obj->keys[st->index++]);
        return true;
    }
    if (s.kind == VAL_CORO && s.u.obj->conc && s.u.obj->conc_kind == SXL_CONC_GEN) {
        SxlGen *g = s.u.obj->conc;
        SxlValue gitem = make_none();
        bool gok = true;
        SxlLoc gloc = {0};
        if (!gen_resume(g, &gitem, gloc, &gok)) {
            if (!gok) st->gen_failed = true;
            st->exhausted = true;
            return false;
        }
        *out = gitem;
        return true;
    }
    if (s.kind == VAL_RANGE) {
        sxl_i64 step = s.u.obj->range_step;
        sxl_i64 cur = st->range_pos;
        if ((step > 0 && cur >= s.u.obj->range_stop) ||
            (step < 0 && cur <= s.u.obj->range_stop)) {
            st->exhausted = true; return false;
        }
        *out = make_int(cur);
        st->range_pos = cur + step;
        return true;
    }
    return false;
}

static void iter_free(IterState *st) {
    value_release(st->source);
}

/* ---------- assignment helpers ---------- */

static void assign_target(AstNode *target, SxlValue v, SxlEnv *env, SxlLoc loc, bool *ok);

static void assign_target(AstNode *target, SxlValue v, SxlEnv *env, SxlLoc loc, bool *ok);

/* v1.34.0: declared numeric kind of a scalar annotation AST - a tiny local
 * resolver so the tree-walking evaluator handles annotations exactly like
 * the IR lowering does. 0 = untyped/dynamic, 1 = float (f32/f64/float),
 * 2 = int (i8..u64/int). */
static int8_t eval_annot_kind(const AstNode *ann) {
    if (!ann) return 0;
    if (ann->kind == AST_NAME) {
        const char *nm = ann->u.name.name;
        if (!nm) return 0;
        if (strcmp(nm, "f64") == 0 || strcmp(nm, "f32") == 0 || strcmp(nm, "float") == 0) return 1;
        if (strcmp(nm, "i64") == 0 || strcmp(nm, "i32") == 0 || strcmp(nm, "i16") == 0 ||
            strcmp(nm, "i8") == 0 || strcmp(nm, "u64") == 0 || strcmp(nm, "u32") == 0 ||
            strcmp(nm, "u16") == 0 || strcmp(nm, "u8") == 0 || strcmp(nm, "int") == 0) return 2;
        return 0;
    }
    return 0;
}

/* Coerce an int to float when a float-annotated boundary receives it -
 * the same widening the typechecker's int_literal_fits contract, the IR's
 * physical f64 slot (emit_copy I2F), the param-kind unbox and the ret-kind
 * unbox apply. Scalar RE-assigments and list content keep runtime
 * identities everywhere (the IR slot unpins to OBJ on a disagreeing
 * store), so coercion happens only at the annotated bind, the annotated
 * parameter and the annotated return. */
static SxlValue eval_coerce_kind(SxlValue v, int8_t kind) {
    if (kind == 1 && v.kind == VAL_INT) return make_float((sxl_f64)v.u.i);
    return v;
}

static void assign_target(AstNode *target, SxlValue v, SxlEnv *env, SxlLoc loc, bool *ok) {
    *ok = true;
    if (target->kind == AST_NAME) {
        env_set(env, target->u.name.name, v);
        return;
    }
    if (target->kind == AST_LIST || target->kind == AST_TUPLE) {
        /* tuple unpacking */
        if (!(v.kind == VAL_LIST || v.kind == VAL_TUPLE)) {
            set_error(loc, "Cannot unpack non-iterable value");
            *ok = false; return;
        }
        if (target->u.list.count != v.u.obj->list_count) {
            set_error(loc, "Wrong number of values to unpack");
            *ok = false; return;
        }
        for (size_t i = 0; i < target->u.list.count; i++) {
            assign_target(target->u.list.items[i], v.u.obj->list[i], env, loc, ok);
            if (!*ok) return;
        }
        return;
    }
    if (target->kind == AST_ATTR) {
        SxlValue obj = eval_node(target->u.attr.obj, env, ok);
        if (!*ok) return;
        if (obj.kind != VAL_INSTANCE) {
            set_error(loc, "Attribute assignment on non-instance");
            *ok = false; return;
        }
        scope_set(obj.u.obj->attrs->locals, target->u.attr.attr, v);
        value_release(obj);
        return;
    }
    if (target->kind == AST_INDEX) {
        SxlValue obj = eval_node(target->u.index.obj, env, ok);
        if (!*ok) return;
        SxlValue key = eval_node(target->u.index.index, env, ok);
        if (!*ok) { value_release(obj); return; }
        if (obj.kind == VAL_LIST) {
            if (key.kind != VAL_INT) {
                set_error(loc, "List index must be an integer");
                *ok = false; value_release(obj); value_release(key); return;
            }
            sxl_i64 idx = key.u.i;
            if (idx < 0) idx += (sxl_i64)obj.u.obj->list_count;
            if (idx < 0 || (size_t)idx >= obj.u.obj->list_count) {
                set_error_t(loc, "IndexError", "List index out of range");
                *ok = false; value_release(obj); value_release(key); return;
            }
            /* v1.47.0-wip: the explicit pre-release is gone - list_set
             * releases the old element itself (double-free otherwise) */
            sxl_rt_list_set(obj, idx, v);   /* keeps the flat mirror truthful */
        } else if (obj.kind == VAL_DICT) {
            dict_set(obj, key, v);
        } else {
            set_error(loc, "Index assignment on non-subscriptable value");
            *ok = false;
        }
        value_release(obj); value_release(key);
        return;
    }
    set_error(loc, "Invalid assignment target");
    *ok = false;
}

/* ---------- builtins (defined later) ---------- */
static void register_builtins(SxlScope *globals);
static SxlValue import_module(const char *name, SxlEnv *env, bool *ok);

/* ---------- expression evaluation ---------- */

static SxlValue eval_node(AstNode *n, SxlEnv *env, bool *ok) {
    *ok = true;
    if (!n) return make_none();
    switch (n->kind) {
        case AST_INT:
            /* v1.37.0-wip: a big literal is an exact VAL_BIG */
            if (n->u.integer.is_big)
                return big_from_parts(n->u.integer.digits, strlen(n->u.integer.digits), false);
            return make_int(n->u.integer.v);
        case AST_FLOAT:  return make_float(n->u.floating.v);
        case AST_STRING: return make_string(n->u.string.v, n->u.string.len);
        case AST_BOOL:   return make_bool(n->u.boolean.v);
        case AST_NONE:   return make_none();

        case AST_NAME: {
            SxlValue v;
            if (!env_get(env, n->u.name.name, &v)) {
                set_error_t(n->loc, "NameError", "Undefined variable: %s", n->u.name.name);
                *ok = false;
                return make_none();
            }
            /* Return a retained copy: callers release the result of
             * eval_node, so we must retain scope-owned values. */
            return value_retain(v);
        }

        case AST_MOVE: {
            /* Dynamic semantics of `move x`: evaluate the inner expression
             * once and return the value. The "ownership transfer" meaning
             * only matters under the borrow checker and the native backend;
             * the tree-walking evaluator is reference-counted, so a move is
             * observationally identical to a copy. We still evaluate inner
             * rather than reading the name directly so that `move xs[i]`
             * and `move f()` work too. */
            SxlValue v = eval_node(n->u.move_expr.expr, env, ok);
            return v;
        }

        case AST_LIST: case AST_TUPLE: {
            SxlValue lst = make_list();
            if (n->u.list.count) {
                for (size_t i = 0; i < n->u.list.count; i++) {
                    SxlValue item = eval_node(n->u.list.items[i], env, ok);
                    if (!*ok) { value_release(lst); return make_none(); }
                    list_push(lst, item);
                    value_release(item);
                }
            }
            if (n->kind == AST_TUPLE) lst.kind = VAL_TUPLE;
            return lst;
        }

        case AST_SET: {
            SxlValue st = make_set();
            for (size_t i = 0; i < n->u.list.count; i++) {
                SxlValue item = eval_node(n->u.list.items[i], env, ok);
                if (!*ok) { value_release(st); return make_none(); }
                set_add(st, item);
                value_release(item);
            }
            return st;
        }

        case AST_DICT: {
            SxlValue d = make_dict();
            for (size_t i = 0; i < n->u.dict.key_count; i++) {
                SxlValue k = eval_node(n->u.dict.keys[i], env, ok);
                if (!*ok) { value_release(d); return make_none(); }
                SxlValue v = eval_node(n->u.dict.vals[i], env, ok);
                if (!*ok) { value_release(d); value_release(k); return make_none(); }
                dict_set(d, k, v);
                value_release(k); value_release(v);
            }
            return d;
        }

        case AST_BINOP: {
            SxlValue l = eval_node(n->u.binop.lhs, env, ok);
            if (!*ok) return make_none();
            SxlValue r = eval_node(n->u.binop.rhs, env, ok);
            if (!*ok) { value_release(l); return make_none(); }
            SxlValue out = arith(n->u.binop.op, l, r, n->loc, ok);
            value_release(l); value_release(r);
            return out;
        }

        case AST_UNARY: {
            SxlValue v = eval_node(n->u.unary.operand, env, ok);
            if (!*ok) return make_none();
            SxlValue out;
            switch (n->u.unary.op) {
                case UN_NEG:
                    if (v.kind == VAL_INT) {
                        /* v1.39.0: -INT64_MIN is exactly 2**63 */
                        out = (v.u.i == INT64_MIN)
                            ? big_neg(big_from_i64(v.u.i))
                            : make_int(-v.u.i);
                    }
                    else if (v.kind == VAL_BIG) out = big_neg(v);
                    else if (v.kind == VAL_FLOAT) out = make_float(-v.u.f);
                    else if (v.kind == VAL_BOOL) out = make_int(-(sxl_i64)v.u.b);
                    else { set_error(n->loc, "Cannot negate value"); *ok = false; out = make_none(); }
                    break;
                case UN_POS:
                    out = v; value_retain(out);
                    break;
                case UN_NOT:
                    out = make_bool(!is_truthy(v));
                    break;
                case UN_BITNOT:
                    if (v.kind == VAL_INT) out = make_int(~v.u.i);
                    else if (v.kind == VAL_BOOL) out = make_int(~(sxl_i64)v.u.b);
                    else { set_error(n->loc, "Cannot bitwise-negate value"); *ok = false; out = make_none(); }
                    break;
                default: out = make_none();
            }
            value_release(v);
            return out;
        }

        case AST_LOGICAL: {
            SxlValue l = eval_node(n->u.logical.lhs, env, ok);
            if (!*ok) return make_none();
            bool lt = is_truthy(l);
            if (n->u.logical.is_or) {
                if (lt) return l;  /* retained by env, caller retains */
                value_release(l);
                return eval_node(n->u.logical.rhs, env, ok);
            } else {
                if (!lt) return l;
                value_release(l);
                return eval_node(n->u.logical.rhs, env, ok);
            }
        }

        case AST_COMPARE: {
            SxlValue l = eval_node(n->u.compare.lhs, env, ok);
            if (!*ok) return make_none();
            SxlValue r = eval_node(n->u.compare.rhs, env, ok);
            if (!*ok) { value_release(l); return make_none(); }
            bool result = false;
            bool cmp_ok = true;
            switch (n->u.compare.op) {
                case CMP_EQ: result = value_equals(l, r, &cmp_ok); break;
                case CMP_NE: result = !value_equals(l, r, &cmp_ok); break;
                case CMP_LT: { int c = value_cmp(l, r, &cmp_ok); if (cmp_ok) result = c < 0; } break;
                case CMP_GT: { int c = value_cmp(l, r, &cmp_ok); if (cmp_ok) result = c > 0; } break;
                case CMP_LE: { int c = value_cmp(l, r, &cmp_ok); if (cmp_ok) result = c <= 0; } break;
                case CMP_GE: { int c = value_cmp(l, r, &cmp_ok); if (cmp_ok) result = c >= 0; } break;
                case CMP_IN: case CMP_NOTIN: {
                    bool found = false;
                    if (r.kind == VAL_LIST || r.kind == VAL_TUPLE) {
                        for (size_t i = 0; i < r.u.obj->list_count; i++) {
                            bool eq; if (value_equals(l, r.u.obj->list[i], &eq) && eq) { found = true; break; }
                        }
                    } else if (r.kind == VAL_SET) {
                        found = set_contains(r, l);
                    } else if (r.kind == VAL_STRING && l.kind == VAL_STRING) {
                        if (l.u.obj->str_len == 0) found = true;
                        else if (l.u.obj->str_len <= r.u.obj->str_len) {
                            found = !!memmem(r.u.obj->str, r.u.obj->str_len,
                                             l.u.obj->str, l.u.obj->str_len);
                        }
                    } else if (r.kind == VAL_DICT) {
                        SxlValue tmp; found = dict_get(r, l, &tmp);
                    } else if (r.kind == VAL_RANGE) {
                        if (l.kind == VAL_INT) {
                            sxl_i64 st = r.u.obj->range_step;
                            for (sxl_i64 x = r.u.obj->range_start;
                                 (st > 0 ? x < r.u.obj->range_stop : x > r.u.obj->range_stop);
                                 x += st) {
                                if (x == l.u.i) { found = true; break; }
                            }
                        }
                    } else {
                        set_error(n->loc, "'in' on non-iterable");
                        *ok = false; value_release(l); value_release(r); return make_none();
                    }
                    result = (n->u.compare.op == CMP_IN) ? found : !found;
                    break;
                }
                case CMP_IS: case CMP_ISNOT: {
                    bool same = (l.kind == r.kind) && (l.u.obj == r.u.obj ||
                                 ((l.kind == VAL_INT || l.kind == VAL_BOOL || l.kind == VAL_NONE) &&
                                  value_equals(l, r, &cmp_ok) && cmp_ok));
                    result = (n->u.compare.op == CMP_IS) ? same : !same;
                    break;
                }
            }
            if (!cmp_ok) { set_error(n->loc, "Cannot compare these values"); *ok = false; value_release(l); value_release(r); return make_none(); }
            value_release(l); value_release(r);
            return make_bool(result);
        }

        case AST_CALL: {
            return eval_call(n->u.call.callee, n->u.call.args, (int)n->u.call.arg_count,
                             n->u.call.kwargs, (int)n->u.call.kw_count, env, n->loc, ok);
        }

        case AST_YIELD: {
            /* v1.37.0-wip: suspend the generator fiber with the value */
            if (!g_cur_gen) {
                set_error(n->loc, "yield outside a generator");
                *ok = false;
                return make_none();
            }
            SxlValue yval = make_none();
            if (n->u.await_expr.expr) {
                yval = eval_node(n->u.await_expr.expr, env, ok);
                if (!*ok) return make_none();
            }
            value_release(g_cur_gen->current);
            g_cur_gen->current = yval;   /* ownership moves */
            sxl_fiber_switch(g_gen_driver);
            /* resumed: the yield expression evaluates to the value the
             * driver sent (None for plain next()/for-in), one-shot */
            SxlValue yres = g_cur_gen->send_val;
            g_cur_gen->send_val = make_none();
            return yres;
        }
        case AST_AWAIT: {
            /* v1.28.0: await a coroutine - only meaningful inside an async
             * function body running under asyncio.run() (the body only
             * runs inside a coro fiber, so g_cur_coro is the guard) */
            if (!g_cur_coro) {
                set_error(n->loc, "await is only valid inside async functions");
                *ok = false;
                return make_none();
            }
            SxlValue x = eval_node(n->u.await_expr.expr, env, ok);
            if (!*ok) return make_none();
            SxlValue r = sxl_conc_await_value(x, n->loc, ok);
            value_release(x);
            return r;
        }

        case AST_INDEX: {
            SxlValue obj = eval_node(n->u.index.obj, env, ok);
            if (!*ok) return make_none();
            if (n->u.index.is_slice) {
                /* slicing on list/string */
                sxl_i64 start = 0, stop = 0, step = 1;
                bool has_start = false, has_stop = false;
                if (n->u.index.slice_start) {
                    SxlValue v = eval_node(n->u.index.slice_start, env, ok);
                    if (!*ok) { value_release(obj); return make_none(); }
                    if (v.kind != VAL_INT) { set_error(n->loc, "Slice start must be int"); *ok = false; value_release(obj); value_release(v); return make_none(); }
                    start = v.u.i; has_start = true; value_release(v);
                }
                if (n->u.index.slice_stop) {
                    SxlValue v = eval_node(n->u.index.slice_stop, env, ok);
                    if (!*ok) { value_release(obj); return make_none(); }
                    if (v.kind != VAL_INT) { set_error(n->loc, "Slice stop must be int"); *ok = false; value_release(obj); value_release(v); return make_none(); }
                    stop = v.u.i; has_stop = true; value_release(v);
                }
                if (n->u.index.slice_step) {
                    SxlValue v = eval_node(n->u.index.slice_step, env, ok);
                    if (!*ok) { value_release(obj); return make_none(); }
                    if (v.kind != VAL_INT || v.u.i == 0) { set_error(n->loc, "Slice step must be non-zero int"); *ok = false; value_release(obj); value_release(v); return make_none(); }
                    step = v.u.i; value_release(v);
                }
                /* v1.35.0: delegate to sxl_rt_slice - ONE implementation for
                 * the evaluator, the VM and the JIT. The inline copy here
                 * stayed byte-based after the IR path went char-based, and
                 * the comp suite failed with "output diverges (--no-vm)". */
                bool sok = true;
                /* the evaluator branch has no has_step flag - an explicit
                 * step of 1 is semantically identical to the default */
                SxlValue out = sxl_rt_slice(obj, start, stop, step,
                                            has_start, has_stop, step != 1, n->loc, &sok);
                value_release(obj);
                if (!sok) { *ok = false; return make_none(); }
                return out;
            }
            SxlValue idx = eval_node(n->u.index.index, env, ok);
            if (!*ok) { value_release(obj); return make_none(); }
            /* v1.35.0: delegate to sxl_rt_index - the shared char-based
             * implementation (list/tuple/string/dict) keeps the evaluator,
             * the VM and the JIT byte-identical; the inline string case
             * here still indexed BYTES on the --no-vm path. */
            bool iok = true;
            SxlValue out = sxl_rt_index(obj, idx, n->loc, &iok);
            value_release(obj); value_release(idx);
            if (!iok) { *ok = false; return make_none(); }
            return out;
        }

        case AST_ATTR: {
            SxlValue obj = eval_node(n->u.attr.obj, env, ok);
            if (!*ok) return make_none();
            SxlValue out = make_none();
            bool found = false;
            if (obj.kind == VAL_INSTANCE) {
                if (scope_get(obj.u.obj->attrs->locals, n->u.attr.attr, &out)) {
                    out = value_retain(out);  /* borrowed from scope */
                    found = true;
                }
                else if (obj.u.obj->cls) {
                    /* v1.41.0: look up the attribute on the class env.
                     * Functions bind as methods; class DATA attributes
                     * (legs = 4) return raw - binding them produced
                     * <bound method> for plain values. */
                    if (scope_get(obj.u.obj->cls->u.obj->class_env->locals, n->u.attr.attr, &out)) {
                        if (out.kind == VAL_FUNC) {
                            SxlObject *b = obj_new(VAL_BOUND);
                            b->receiver = value_retain(obj);
                            b->method = value_retain(out);
                            value_release(out);
                            SxlValue bv = {0}; bv.kind = VAL_BOUND; bv.u.obj = b;
                            out = bv;
                        } else {
                            out = value_retain(out);
                        }
                        found = true;
                    }
                }
            } else if (obj.kind == VAL_MODULE) {
                if (scope_get(obj.u.obj->module_env->locals, n->u.attr.attr, &out)) {
                    out = value_retain(out);
                    found = true;
                }
            } else if (obj.kind == VAL_CLASS) {
                if (scope_get(obj.u.obj->class_env->locals, n->u.attr.attr, &out)) {
                    out = value_retain(out);
                    found = true;
                }
            } else if (obj.kind == VAL_DICT) {
                /* Allow attribute-style access to dict keys (e.g. result.sha256). */
                SxlValue key = make_string_c(n->u.attr.attr);
                if (dict_get(obj, key, &out)) {
                    out = value_retain(out);
                    found = true;
                }
                value_release(key);
            }
            if (!found) {
                set_error(n->loc, "Object has no attribute '%s'", n->u.attr.attr);
                *ok = false;
            }
            value_release(obj);
            return out;
        }

        case AST_TERNARY: {
            if (n->u.ternary.cond) {
                /* ternary expression form: X if C else Y */
                SxlValue c = eval_node(n->u.ternary.cond, env, ok);
                if (!*ok) return make_none();
                bool t = is_truthy(c);
                value_release(c);
                return eval_node(t ? n->u.ternary.then_branch : n->u.ternary.else_branch, env, ok);
            }
            return make_none();
        }

        case AST_LAMBDA: {
            /* Build a VAL_FUNC that wraps the lambda. We synthesise an
             * AST_FUNC node that points at the lambda's body as a single
             * return statement, so the existing call path handles it. */
            SxlObject *o = obj_new(VAL_FUNC);
            /* Synthesise an AstNode wrapper that the evaluator treats like
             * a function: we set func_node directly to a node whose body
             * is a single return. We allocate that wrapper on the heap so
             * it outlives the AST arena (closures may outlive the parse). */
            AstNode *fnode = calloc(1, sizeof(AstNode));
            fnode->kind = AST_FUNC;
            fnode->u.func.params = n->u.lambda.params;
            fnode->u.func.param_count = n->u.lambda.param_count;
        fnode->u.func.vararg_index = -1;   /* lambdas have no *args (ast_alloc zeroes) */
            fnode->u.func.param_cap = n->u.lambda.param_cap;
            fnode->u.func.defaults = n->u.lambda.defaults;
            /* body is a single AST_RETURN wrapping the body expression */
            AstBlock *body = calloc(1, sizeof(AstBlock));
            body->capacity = 1;
            body->items = calloc(1, sizeof(AstNode *));
            AstNode *ret = calloc(1, sizeof(AstNode));
            ret->kind = AST_RETURN;
            ret->loc = n->loc;
            ret->u.ret.value = n->u.lambda.body;
            body->items[body->count++] = ret;
            fnode->u.func.body = body;
            fnode->u.func.name = NULL;
            fnode->u.func.name_len = 0;
            o->func_node = fnode;
            /* capture environment by sharing the defining scope chain
             * (refcounted): Python-style late binding, and `nonlocal`
             * writes from the lambda body reach the defining frame. */
            o->closure = env_new(env->globals);
            o->closure->locals = env->locals;
            scope_retain(o->closure->locals);
            SxlValue fv = {0};
            fv.kind = VAL_FUNC;
            fv.u.obj = o;
            return fv;
        }

        case AST_FSTRING: {
            /* Concatenate the parts: literal AST_STRING chunks and
             * embedded expressions stringified without repr quoting. */
            size_t cap = 32, len = 0;
            char *buf = malloc(cap);
            for (size_t i = 0; i < n->u.list.count; i++) {
                AstNode *part = n->u.list.items[i];
                if (part->kind == AST_STRING) {
                    if (len + part->u.string.len + 1 >= cap) {
                        while (len + part->u.string.len + 1 >= cap) cap *= 2;
                        buf = realloc(buf, cap);
                    }
                    memcpy(buf + len, part->u.string.v, part->u.string.len);
                    len += part->u.string.len;
                    continue;
                }
                SxlValue v = eval_node(part, env, ok);
                if (!*ok) { free(buf); return make_none(); }
                char *s2 = NULL; size_t l2 = 0, c2 = 0;
                sxl_value_str(v, &s2, &l2, &c2, false);
                if (len + l2 + 1 >= cap) {
                    while (len + l2 + 1 >= cap) cap *= 2;
                    buf = realloc(buf, cap);
                }
                memcpy(buf + len, s2, l2);
                len += l2;
                free(s2);
                value_release(v);
            }
            SxlValue out = make_string(buf, len);
            free(buf);
            return out;
        }

        case AST_LISTCOMP: {
            /* Evaluate [expr for target in iter (if cond)]. We iterate over
             * the source, bind each item to the target in a fresh child
             * scope, evaluate the optional condition, and if truthy append
             * the output expression. Nested for-clauses chain via .next. */
            SxlValue src = eval_node(n->u.listcomp.iter, env, ok);
            if (!*ok) return make_none();
            SxlValue out = make_list();
            IterState st;
            if (!iter_init(src, &st)) {
                set_error(n->loc, "Cannot iterate over this value in comprehension");
                *ok = false;
                value_release(src);
                value_release(out);
                return make_none();
            }
            SxlValue item;
            while (iter_next(&st, &item) && *ok) {
                /* Bind target in a child scope so it does not leak. */
                SxlEnv *child = env_new(env->globals);
                child->locals = scope_new(env->locals);
                bool aok = true;
                assign_target(n->u.listcomp.target, item, child, n->loc, &aok);
                value_release(item);
                if (!aok) { *ok = false; env_free(child); break; }
                if (n->u.listcomp.cond) {
                    SxlValue c = eval_node(n->u.listcomp.cond, child, ok);
                    if (!*ok) { env_free(child); break; }
                    bool t = is_truthy(c);
                    value_release(c);
                    if (!t) { env_free(child); continue; }
                }
                SxlValue e = eval_node(n->u.listcomp.expr, child, ok);
                env_free(child);
                if (!*ok) break;
                list_push(out, e);
                value_release(e);
            }
            iter_free(&st);
            value_release(src);
            if (!*ok) { value_release(out); return make_none(); }
            return out;
        }

        case AST_SETCOMP: {
            /* Evaluate [expr for target in iter (if cond)]. We iterate over
             * the source, bind each item to the target in a fresh child
             * scope, evaluate the optional condition, and if truthy append
             * the output expression. Nested for-clauses chain via .next. */
            SxlValue src = eval_node(n->u.listcomp.iter, env, ok);
            if (!*ok) return make_none();
            SxlValue out = make_set();
            IterState st;
            if (!iter_init(src, &st)) {
                set_error(n->loc, "Cannot iterate over this value in set comprehension");
                *ok = false;
                value_release(src);
                value_release(out);
                return make_none();
            }
            SxlValue item;
            while (iter_next(&st, &item) && *ok) {
                /* Bind target in a child scope so it does not leak. */
                SxlEnv *child = env_new(env->globals);
                child->locals = scope_new(env->locals);
                bool aok = true;
                assign_target(n->u.listcomp.target, item, child, n->loc, &aok);
                value_release(item);
                if (!aok) { *ok = false; env_free(child); break; }
                if (n->u.listcomp.cond) {
                    SxlValue c = eval_node(n->u.listcomp.cond, child, ok);
                    if (!*ok) { env_free(child); break; }
                    bool t = is_truthy(c);
                    value_release(c);
                    if (!t) { env_free(child); continue; }
                }
                SxlValue e = eval_node(n->u.listcomp.expr, child, ok);
                env_free(child);
                if (!*ok) break;
                set_add(out, e);
                value_release(e);
            }
            iter_free(&st);
            value_release(src);
            if (!*ok) { value_release(out); return make_none(); }
            return out;
        }

        case AST_ASSIGN: {
            SxlValue v = eval_node(n->u.assign.value, env, ok);
            if (!*ok) return make_none();
            /* v1.34.0: a scalar annotation widens an int initializer to
             * float at the bind (`acc: f64 = 0` binds 0.0), matching the
             * IR's physical f64 slot + emit_copy I2F. Later plain stores
             * keep runtime identities on both sides. */
            int8_t dk = eval_annot_kind(n->u.assign.annotation);
            if (dk) v = eval_coerce_kind(v, dk);
            assign_target(n->u.assign.target, v, env, n->loc, ok);
            return v;
        }

        case AST_AUGASSIGN: {
            /* evaluate target as expression, combine, store back */
            SxlValue cur = eval_node(n->u.augassign.target, env, ok);
            if (!*ok) return make_none();
            SxlValue add = eval_node(n->u.augassign.value, env, ok);
            if (!*ok) { value_release(cur); return make_none(); }
            SxlValue nv = arith(n->u.augassign.op, cur, add, n->loc, ok);
            value_release(cur); value_release(add);
            if (!*ok) return make_none();
            assign_target(n->u.augassign.target, nv, env, n->loc, ok);
            return nv;
        }

        default:
            set_error(n->loc, "Cannot evaluate node kind %d as expression", n->kind);
            *ok = false;
            return make_none();
    }
}

/* ---------- function call ---------- */

/* v1.37.0: recursion depth guard - a deep SXL call chain recurses in C;
 * unbounded depth segfaults the stack. 8000 frames with a proper
 * RecursionError instead (Python uses 1000). */
#define SXL_MAX_CALL_DEPTH 1500
static SxlValue eval_call_impl(AstNode *callee, AstNode **args, int n_args,
                               AstNode **kwargs, int n_kwargs,
                               SxlEnv *env, SxlLoc loc, bool *ok);
static SxlValue eval_call(AstNode *callee, AstNode **args, int n_args,
                          AstNode **kwargs, int n_kwargs,
                          SxlEnv *env, SxlLoc loc, bool *ok) {
    static __thread int s_call_depth = 0;
    if (s_call_depth >= SXL_MAX_CALL_DEPTH) {
        set_error_t(loc, "RecursionError", "maximum recursion depth exceeded (%d)", SXL_MAX_CALL_DEPTH);
        *ok = false;
        return make_none();
    }
    s_call_depth++;
    SxlValue r = eval_call_impl(callee, args, n_args, kwargs, n_kwargs, env, loc, ok);
    s_call_depth--;
    return r;
}

static SxlValue eval_call_impl(AstNode *callee, AstNode **args, int n_args,
                               AstNode **kwargs, int n_kwargs,
                               SxlEnv *env, SxlLoc loc, bool *ok) {
    *ok = true;
    SxlValue fn;
    SxlValue bound_self = make_none();
    bool has_self = false;

    if (callee->kind == AST_ATTR) {
        /* v1.37.0-wip: super().method(args) inside a method body - resolve
         * against the DEFINING class's base chain with self from the
         * enclosing method scope (lexical class semantics). */
        if (callee->u.attr.obj->kind == AST_CALL &&
            callee->u.attr.obj->u.call.callee->kind == AST_NAME &&
            strcmp(callee->u.attr.obj->u.call.callee->u.name.name, "super") == 0 &&
            callee->u.attr.obj->u.call.arg_count == 0) {
            SxlValue clsv, selfv;
            if (!scope_get(env->locals, "__class__", &clsv) || clsv.kind != VAL_CLASS ||
                !scope_get(env->locals, "self", &selfv)) {
                set_error(loc, "super() outside of a method");
                *ok = false;
                return make_none();
            }
            /* args are evaluated after this dispatch in the normal path -
             * the super path evaluates them here */
            SxlValue sargvals[64];
            for (int ai = 0; ai < n_args && ai < 64; ai++) {
                sargvals[ai] = eval_node(args[ai], env, ok);
                if (!*ok) return make_none();
            }
            const char *mname = callee->u.attr.attr;
            SxlValue cur = clsv, mfn = make_none();
            bool found = false;
            for (int guard = 0; guard < 64 && !found; guard++) {
                SxlValue basev;
                if (!scope_get(cur.u.obj->class_env->locals, "__base__", &basev)) break;
                if (basev.kind != VAL_CLASS) break;
                if (scope_get(basev.u.obj->class_env->locals, mname, &mfn) && mfn.kind == VAL_FUNC) {
                    cur = basev;
                    found = true;
                    break;
                }
                cur = basev;
            }
            if (!found) {
                set_error(loc, "super(): no method '%s' in base classes", mname);
                *ok = false;
                return make_none();
            }
            mfn = value_retain(mfn);
            SxlEnv *scallenv = env_new(env->globals);
            scallenv->locals = scope_new(mfn.u.obj->closure ? mfn.u.obj->closure->locals : NULL);
            scope_set(scallenv->locals, "self", selfv);
            scope_set(scallenv->locals, "__class__", value_retain(cur));
            AstNode *sfn = mfn.u.obj->func_node;
            for (size_t i = 1; i < sfn->u.func.param_count; i++) {
                if ((int)i == sfn->u.func.vararg_index) continue;
                int idx = (int)i - 1;
                if (idx < n_args) scope_set(scallenv->locals, sfn->u.func.params[i], sargvals[idx]);
                else if (sfn->u.func.defaults[i]) {
                    bool dok;
                    SxlValue dv = eval_node(sfn->u.func.defaults[i], mfn.u.obj->closure, &dok);
                    scope_set(scallenv->locals, sfn->u.func.params[i], dv);
                    value_release(dv);
                }
            }
            if (sfn->u.func.vararg_index >= 0) {
                SxlValue lst = make_list();
                for (size_t k = sfn->u.func.param_count - 2; k < (size_t)n_args; k++)
                    list_push(lst, sargvals[k]);
                scope_set(scallenv->locals, sfn->u.func.params[sfn->u.func.vararg_index], lst);
            }
            bool sbok;
            sxl_rt_arena_enter();
            Flow sf = eval_block(sfn->u.func.body, scallenv, &sbok);
            sxl_rt_arena_leave();
            SxlValue sres = make_none();
            if (sbok && sf.kind == FLOW_RETURN) sres = sf.value;
            if (!sbok) *ok = false;
            value_release(mfn);
            return sres;
        }
        /* method call: evaluate obj, then look up attribute as method */
        SxlValue obj = eval_node(callee->u.attr.obj, env, ok);
        if (!*ok) return make_none();
        if (obj.kind == VAL_INSTANCE) {
            if (scope_get(obj.u.obj->attrs->locals, callee->u.attr.attr, &fn)) {
                /* attribute is a callable value */
                fn = value_retain(fn);  /* borrowed from scope */
                value_release(obj);
            } else if (obj.u.obj->cls &&
                       scope_get(obj.u.obj->cls->u.obj->class_env->locals, callee->u.attr.attr, &fn)) {
                bound_self = obj;  /* obj is retained (eval_node retains) */
                has_self = true;
                fn = value_retain(fn);  /* scope_get returns a borrowed value */
            } else {
                set_error(loc, "Instance has no method '%s'", callee->u.attr.attr);
                *ok = false; value_release(obj); return make_none();
            }
        } else if (obj.kind == VAL_STRING || obj.kind == VAL_LIST || obj.kind == VAL_TUPLE ||
                   obj.kind == VAL_THREAD || obj.kind == VAL_LOCK || obj.kind == VAL_CORO ||
                   obj.kind == VAL_DICT || obj.kind == VAL_SET || obj.kind == VAL_INT ||
                   obj.kind == VAL_FLOAT || obj.kind == VAL_BOOL || obj.kind == VAL_NONE) {
            /* builtin method dispatch on core types */
            bound_self = obj; has_self = true;
            /* Look up a builtin method like .append / .upper */
            /* Implemented in builtins.c-equivalent inline section below. */
            /* For now we route through a small dispatch: */
            const char *m = callee->u.attr.attr;
            /* v1.37.0-wip: generator .send(v) - resume with v as the value
             * of the pending yield expression; returns the next yield */
            if (obj.kind == VAL_CORO && strcmp(m, "send") == 0 && n_args == 1) {
                SxlGen *g = obj.u.obj->conc;
                if (g->done || !g->started) {
                    set_error(loc, "send(): generator is not running (use next() once first)");
                    *ok = false; value_release(obj); return make_none();
                }
                value_release(g->send_val);
                g->send_val = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                SxlValue gitem = make_none();
                bool gok = true;
                if (!gen_resume(g, &gitem, loc, &gok)) {
                    set_error_t(loc, "StopIteration", "send(): generator is exhausted");
                    *ok = false; value_release(obj); return make_none();
                }
                value_release(obj);
                return gitem;
            }
            if (obj.kind == VAL_LIST && strcmp(m, "append") == 0) {
                if (n_args != 1) { set_error(loc, "list.append expects 1 argument"); *ok = false; value_release(obj); return make_none(); }
                SxlValue item = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                list_push(obj, item);
                value_release(item);
                value_release(obj);
                return make_none();
            }
            if (obj.kind == VAL_LIST && strcmp(m, "pop") == 0) {
                if (obj.u.obj->list_count == 0) { set_error(loc, "pop from empty list"); *ok = false; value_release(obj); return make_none(); }
                SxlValue out = obj.u.obj->list[--obj.u.obj->list_count];
                value_release(obj);
                return out;
            }
            if (obj.kind == VAL_LIST && strcmp(m, "len") == 0) {
                SxlValue out = make_int((sxl_i64)obj.u.obj->list_count);
                value_release(obj); return out;
            }
            if (obj.kind == VAL_LIST && strcmp(m, "extend") == 0 && n_args == 1) {
                SxlValue other = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                if (other.kind != VAL_LIST && other.kind != VAL_TUPLE) {
                    set_error(loc, "list.extend expects a list");
                    *ok = false; value_release(obj); value_release(other);
                    return make_none();
                }
                for (size_t i = 0; i < other.u.obj->list_count; i++) list_push(obj, other.u.obj->list[i]);
                value_release(other);
                value_release(obj); return make_none();
            }
            if (obj.kind == VAL_LIST && strcmp(m, "insert") == 0 && n_args == 2) {
                flat_kill(obj.u.obj);   /* memmove rewrite - mirror dies */
                SxlValue idxv = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                SxlValue item = eval_node(args[1], env, ok);
                if (!*ok) { value_release(obj); value_release(idxv); return make_none(); }
                if (idxv.kind != VAL_INT) { set_error(loc, "list.insert index must be int"); *ok = false; value_release(obj); value_release(idxv); value_release(item); return make_none(); }
                sxl_i64 idx = idxv.u.i;
                if (idx < 0) idx += (sxl_i64)obj.u.obj->list_count;
                if (idx < 0) idx = 0;
                if (idx > (sxl_i64)obj.u.obj->list_count) idx = (sxl_i64)obj.u.obj->list_count;
                size_t pos = (size_t)idx;
                if (obj.u.obj->list_count >= obj.u.obj->list_cap) {
                    obj.u.obj->list_cap = obj.u.obj->list_cap ? obj.u.obj->list_cap * 2 : 8;
                    obj_grow_list(obj.u.obj, obj.u.obj->list_cap);
                }
                memmove(obj.u.obj->list + pos + 1, obj.u.obj->list + pos,
                        (obj.u.obj->list_count - pos) * sizeof(SxlValue));
                obj.u.obj->list[pos] = value_retain(item);
                obj.u.obj->list_count++;
                value_release(idxv); value_release(item); value_release(obj);
                return make_none();
            }
            if (obj.kind == VAL_LIST && strcmp(m, "remove") == 0 && n_args == 1) {
                flat_kill(obj.u.obj);   /* shift rewrite - mirror dies */
                SxlValue item = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                bool found = false;
                for (size_t i = 0; i < obj.u.obj->list_count; i++) {
                    bool eq; if (value_equals(obj.u.obj->list[i], item, &eq) && eq) {
                        value_release(obj.u.obj->list[i]);
                        memmove(obj.u.obj->list + i, obj.u.obj->list + i + 1,
                                (obj.u.obj->list_count - i - 1) * sizeof(SxlValue));
                        obj.u.obj->list_count--;
                        found = true;
                        break;
                    }
                }
                value_release(item);
                if (!found) { set_error(loc, "list.remove: value not in list"); *ok = false; value_release(obj); return make_none(); }
                value_release(obj); return make_none();
            }
            if (obj.kind == VAL_LIST && strcmp(m, "reverse") == 0) {
                flat_kill(obj.u.obj);   /* swap rewrite - mirror dies */
                for (size_t i = 0, j = obj.u.obj->list_count - 1; i < j; i++, j--) {
                    SxlValue t = obj.u.obj->list[i];
                    obj.u.obj->list[i] = obj.u.obj->list[j];
                    obj.u.obj->list[j] = t;
                }
                value_release(obj); return make_none();
            }
            if (obj.kind == VAL_LIST && strcmp(m, "sort") == 0) {
                flat_kill(obj.u.obj);   /* reorder rewrite - mirror dies */
                /* insertion sort by value_cmp */
                for (size_t i = 1; i < obj.u.obj->list_count; i++) {
                    SxlValue cur = obj.u.obj->list[i];
                    sxl_i64 j = (sxl_i64)i - 1;
                    while (j >= 0) {
                        int c = value_cmp(cur, obj.u.obj->list[j], ok);
                        if (!*ok) { value_release(obj); return make_none(); }
                        if (c < 0) { obj.u.obj->list[j+1] = obj.u.obj->list[j]; j--; }
                        else break;
                    }
                    obj.u.obj->list[j+1] = cur;
                }
                value_release(obj); return make_none();
            }
            if (obj.kind == VAL_LIST && strcmp(m, "copy") == 0) {
                SxlValue out = make_list();
                for (size_t i = 0; i < obj.u.obj->list_count; i++) list_push(out, obj.u.obj->list[i]);
                value_release(obj); return out;
            }
            if (obj.kind == VAL_LIST && strcmp(m, "index") == 0 && n_args == 1) {
                SxlValue item = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                sxl_i64 found = -1;
                for (size_t i = 0; i < obj.u.obj->list_count; i++) {
                    bool eq; if (value_equals(obj.u.obj->list[i], item, &eq) && eq) { found = (sxl_i64)i; break; }
                }
                value_release(item);
                if (found < 0) { set_error(loc, "list.index: value not in list"); *ok = false; value_release(obj); return make_none(); }
                value_release(obj); return make_int(found);
            }
            if (obj.kind == VAL_LIST && strcmp(m, "count") == 0 && n_args == 1) {
                SxlValue item = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                sxl_i64 cnt = 0;
                for (size_t i = 0; i < obj.u.obj->list_count; i++) {
                    bool eq; if (value_equals(obj.u.obj->list[i], item, &eq) && eq) cnt++;
                }
                value_release(item); value_release(obj);
                return make_int(cnt);
            }
            if (obj.kind == VAL_DICT && strcmp(m, "keys") == 0) {
                SxlValue out = make_list();
                for (size_t i = 0; i < obj.u.obj->key_count; i++) list_push(out, obj.u.obj->keys[i]);
                value_release(obj); return out;
            }
            if (obj.kind == VAL_DICT && strcmp(m, "values") == 0) {
                SxlValue out = make_list();
                for (size_t i = 0; i < obj.u.obj->val_count; i++) list_push(out, obj.u.obj->vals[i]);
                value_release(obj); return out;
            }
            if (obj.kind == VAL_DICT && (strcmp(m, "get") == 0) && n_args >= 1) {
                SxlValue key = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                SxlValue out;
                if (!dict_get(obj, key, &out)) {
                    out = (n_args >= 2) ? eval_node(args[1], env, ok) : make_none();
                } else {
                    out = value_retain(out);  /* borrowed from dict */
                }
                value_release(key); value_release(obj);
                return out;
            }
            if (obj.kind == VAL_DICT && strcmp(m, "items") == 0) {
                SxlValue out = make_list();
                for (size_t i = 0; i < obj.u.obj->key_count; i++) {
                    SxlValue pair = make_list();
                    pair.kind = VAL_TUPLE;
                    list_push(pair, obj.u.obj->keys[i]);
                    list_push(pair, obj.u.obj->vals[i]);
                    list_push(out, pair);
                    value_release(pair);
                }
                value_release(obj); return out;
            }
            if (obj.kind == VAL_DICT && strcmp(m, "pop") == 0 && n_args >= 1) {
                SxlValue key = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                SxlValue out;
                bool found = dict_get(obj, key, &out);
                if (!found) {
                    if (n_args >= 2) out = eval_node(args[1], env, ok);
                    else { set_error(loc, "dict.pop: key not found"); *ok = false; value_release(obj); value_release(key); return make_none(); }
                } else {
                    out = value_retain(out);  /* borrowed from dict; retain before rebuild */
                }
                /* Rebuild the dict without the popped entry (avoids memmove
                 * bookkeeping against potentially-out-of-sync counts). */
                char tmp[32]; const char *kstr; size_t kstrlen;
                bool have_kstr = true;
                if (key.kind == VAL_STRING) { kstr = key.u.obj->str; kstrlen = key.u.obj->str_len; }
                else if (key.kind == VAL_INT) { snprintf(tmp, sizeof(tmp), "%lld", (long long)key.u.i); kstr = tmp; kstrlen = strlen(tmp); }
                else { have_kstr = false; }
                if (have_kstr) {
                    SxlValue newd = make_dict();
                    for (size_t i = 0; i < obj.u.obj->key_count; i++) {
                        bool match = (obj.u.obj->keys[i].kind == VAL_STRING &&
                                      obj.u.obj->keys[i].u.obj->str_len == kstrlen &&
                                      memcmp(obj.u.obj->keys[i].u.obj->str, kstr, kstrlen) == 0);
                        if (!match) {
                            dict_set(newd, obj.u.obj->keys[i], obj.u.obj->vals[i]);
                        }
                    }
                    /* Replace obj contents with newd contents in place.
                     * Evacuate both to the heap first: the arrays are
                     * about to be free()d / handed across objects, which
                     * the arena-owned memory cannot tolerate. */
                    obj_evacuate(obj.u.obj);
                    obj_evacuate(newd.u.obj);
                    /* the arrays move across objects - the (slot-based)
                     * index is rebuilt lazily on the next lookup */
                    dict_index_free(obj.u.obj);
                    dict_index_free(newd.u.obj);
                    /* free old arrays */
                    for (size_t i = 0; i < obj.u.obj->key_count; i++) value_release(obj.u.obj->keys[i]);
                    for (size_t i = 0; i < obj.u.obj->val_count; i++) value_release(obj.u.obj->vals[i]);
                    free(obj.u.obj->keys); free(obj.u.obj->vals);
                    obj.u.obj->keys = newd.u.obj->keys; obj.u.obj->key_count = newd.u.obj->key_count; obj.u.obj->key_cap = newd.u.obj->key_cap;
                    obj.u.obj->vals = newd.u.obj->vals; obj.u.obj->val_count = newd.u.obj->val_count; obj.u.obj->val_cap = newd.u.obj->val_cap;
                    /* detach from newd so we don't double-free */
                    newd.u.obj->keys = NULL; newd.u.obj->vals = NULL;
                    newd.u.obj->key_count = newd.u.obj->val_count = 0;
                    value_release(newd);
                }
                value_release(key); value_release(obj);
                return out;
            }
            if (obj.kind == VAL_DICT && strcmp(m, "update") == 0 && n_args == 1) {
                SxlValue other = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                if (other.kind != VAL_DICT) { set_error(loc, "dict.update expects a dict"); *ok = false; value_release(obj); value_release(other); return make_none(); }
                for (size_t i = 0; i < other.u.obj->key_count; i++) {
                    dict_set(obj, other.u.obj->keys[i], other.u.obj->vals[i]);
                }
                value_release(other); value_release(obj);
                return make_none();
            }
            if (obj.kind == VAL_DICT && strcmp(m, "copy") == 0) {
                SxlValue out = make_dict();
                for (size_t i = 0; i < obj.u.obj->key_count; i++) {
                    dict_set(out, obj.u.obj->keys[i], obj.u.obj->vals[i]);
                }
                value_release(obj); return out;
            }
            if (obj.kind == VAL_DICT && strcmp(m, "contains") == 0 && n_args == 1) {
                SxlValue key = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                SxlValue tmp;
                bool found = dict_get(obj, key, &tmp);
                value_release(key); value_release(obj);
                return make_bool(found);
            }
            if (obj.kind == VAL_SET && strcmp(m, "add") == 0 && n_args == 1) {
                SxlValue item = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                set_add(obj, item);
                value_release(item); value_release(obj);
                return make_none();
            }
            if (obj.kind == VAL_SET && (strcmp(m, "remove") == 0 || strcmp(m, "discard") == 0) && n_args == 1) {
                SxlValue item = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                bool found = false;
                for (size_t i = 0; i < obj.u.obj->list_count; i++) {
                    bool eq;
                    if (value_equals(obj.u.obj->list[i], item, &eq) && eq) {
                        value_release(obj.u.obj->list[i]);
                        memmove(obj.u.obj->list + i, obj.u.obj->list + i + 1,
                                (obj.u.obj->list_count - i - 1) * sizeof(SxlValue));
                        obj.u.obj->list_count--;
                        found = true;
                        break;
                    }
                }
                value_release(item);
                if (!found && strcmp(m, "remove") == 0) {
                    set_error(loc, "set.remove: element not in set");
                    *ok = false; value_release(obj); return make_none();
                }
                value_release(obj); return make_none();
            }
            if (obj.kind == VAL_SET && strcmp(m, "clear") == 0) {
                for (size_t i = 0; i < obj.u.obj->list_count; i++)
                    value_release(obj.u.obj->list[i]);
                obj.u.obj->list_count = 0;
                value_release(obj); return make_none();
            }
            if (obj.kind == VAL_SET && strcmp(m, "copy") == 0) {
                SxlValue out = make_set();
                for (size_t i = 0; i < obj.u.obj->list_count; i++)
                    set_add(out, obj.u.obj->list[i]);
                value_release(obj); return out;
            }
            if (obj.kind == VAL_SET && strcmp(m, "contains") == 0 && n_args == 1) {
                SxlValue item = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                bool found = set_contains(obj, item);
                value_release(item); value_release(obj);
                return make_bool(found);
            }
            if (obj.kind == VAL_SET && strcmp(m, "union") == 0 && n_args == 1) {
                SxlValue other = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                if (other.kind != VAL_SET && other.kind != VAL_LIST && other.kind != VAL_TUPLE) {
                    set_error(loc, "set.union expects a set or list");
                    *ok = false; value_release(obj); value_release(other); return make_none();
                }
                SxlValue out = make_set();
                for (size_t i = 0; i < obj.u.obj->list_count; i++) set_add(out, obj.u.obj->list[i]);
                if (other.kind == VAL_SET) {
                    for (size_t i = 0; i < other.u.obj->list_count; i++) set_add(out, other.u.obj->list[i]);
                } else {
                    for (size_t i = 0; i < other.u.obj->list_count; i++) set_add(out, other.u.obj->list[i]);
                }
                value_release(other); value_release(obj);
                return out;
            }
            if (obj.kind == VAL_SET && (strcmp(m, "intersection") == 0 || strcmp(m, "difference") == 0) && n_args == 1) {
                SxlValue other = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                bool inter = (strcmp(m, "intersection") == 0);
                SxlValue out = make_set();
                for (size_t i = 0; i < obj.u.obj->list_count; i++) {
                    SxlValue el = obj.u.obj->list[i];
                    bool in_other = false;
                    if (other.kind == VAL_SET) in_other = set_contains(other, el);
                    else if (other.kind == VAL_LIST || other.kind == VAL_TUPLE) {
                        for (size_t j = 0; j < other.u.obj->list_count; j++) {
                            bool eq; if (value_equals(el, other.u.obj->list[j], &eq) && eq) { in_other = true; break; }
                        }
                    }
                    if (in_other == inter) set_add(out, el);
                }
                value_release(other); value_release(obj);
                return out;
            }
            if (obj.kind == VAL_SET && strcmp(m, "symmetric_difference") == 0 && n_args == 1) {
                SxlValue other = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                if (other.kind != VAL_SET) {
                    set_error(loc, "set.symmetric_difference expects a set");
                    *ok = false; value_release(obj); value_release(other); return make_none();
                }
                SxlValue out = make_set();
                for (size_t i = 0; i < obj.u.obj->list_count; i++)
                    if (!set_contains(other, obj.u.obj->list[i])) set_add(out, obj.u.obj->list[i]);
                for (size_t i = 0; i < other.u.obj->list_count; i++)
                    if (!set_contains(obj, other.u.obj->list[i])) set_add(out, other.u.obj->list[i]);
                value_release(other); value_release(obj);
                return out;
            }
            if (obj.kind == VAL_SET && (strcmp(m, "issubset") == 0 || strcmp(m, "issuperset") == 0) && n_args == 1) {
                SxlValue other = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                if (other.kind != VAL_SET) {
                    set_error(loc, "set.%s expects a set", m);
                    *ok = false; value_release(obj); value_release(other); return make_none();
                }
                bool result = true;
                if (strcmp(m, "issubset") == 0) {
                    for (size_t i = 0; i < obj.u.obj->list_count && result; i++)
                        if (!set_contains(other, obj.u.obj->list[i])) result = false;
                } else {
                    for (size_t i = 0; i < other.u.obj->list_count && result; i++)
                        if (!set_contains(obj, other.u.obj->list[i])) result = false;
                }
                value_release(other); value_release(obj);
                return make_bool(result);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "upper") == 0) {
                char *buf = malloc(obj.u.obj->str_len + 1);
                for (size_t i = 0; i < obj.u.obj->str_len; i++) buf[i] = toupper((unsigned char)obj.u.obj->str[i]);
                buf[obj.u.obj->str_len] = 0;
                SxlValue out = make_string(buf, obj.u.obj->str_len);
                free(buf); value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "lower") == 0) {
                char *buf = malloc(obj.u.obj->str_len + 1);
                for (size_t i = 0; i < obj.u.obj->str_len; i++) buf[i] = tolower((unsigned char)obj.u.obj->str[i]);
                buf[obj.u.obj->str_len] = 0;
                SxlValue out = make_string(buf, obj.u.obj->str_len);
                free(buf); value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "split") == 0) {
                /* split on whitespace or given sep */
                SxlValue out = make_list();
                const char *s = obj.u.obj->str; size_t sl = obj.u.obj->str_len;
                if (n_args == 0) {
                    size_t i = 0;
                    while (i < sl) {
                        while (i < sl && isspace((unsigned char)s[i])) i++;
                        size_t start = i;
                        while (i < sl && !isspace((unsigned char)s[i])) i++;
                        if (i > start) list_push(out, make_string(s + start, i - start));
                    }
                } else {
                    SxlValue sep = eval_node(args[0], env, ok);
                    if (!*ok) { value_release(obj); value_release(out); return make_none(); }
                    if (sep.kind != VAL_STRING) { set_error(loc, "split separator must be string"); *ok = false; value_release(obj); value_release(out); value_release(sep); return make_none(); }
                    const char *p = sep.u.obj->str; size_t pl = sep.u.obj->str_len;
                    if (pl == 0) {
                        /* split into characters */
                        for (size_t i = 0; i < sl; i++) list_push(out, make_string(s + i, 1));
                    } else {
                        size_t i = 0, start = 0;
                        while (i + pl <= sl) {
                            if (memcmp(s + i, p, pl) == 0) {
                                list_push(out, make_string(s + start, i - start));
                                i += pl; start = i;
                            } else i++;
                        }
                        list_push(out, make_string(s + start, sl - start));
                    }
                    value_release(sep);
                }
                value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "strip") == 0) {
                size_t a = 0, b = obj.u.obj->str_len;
                while (a < b && isspace((unsigned char)obj.u.obj->str[a])) a++;
                while (b > a && isspace((unsigned char)obj.u.obj->str[b-1])) b--;
                SxlValue out = make_string(obj.u.obj->str + a, b - a);
                value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "replace") == 0 && n_args == 2) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                SxlValue b = eval_node(args[1], env, ok); if (!*ok) { value_release(obj); value_release(a); return make_none(); }
                if (a.kind != VAL_STRING || b.kind != VAL_STRING) { set_error(loc, "replace args must be strings"); *ok = false; value_release(obj); value_release(a); value_release(b); return make_none(); }
                /* simple replace */
                size_t cap = obj.u.obj->str_len + 16; char *buf = malloc(cap); size_t blen = 0;
                const char *s = obj.u.obj->str; size_t sl = obj.u.obj->str_len;
                const char *p = a.u.obj->str; size_t pl = a.u.obj->str_len;
                const char *r = b.u.obj->str; size_t rl = b.u.obj->str_len;
                size_t i = 0;
                while (i < sl) {
                    if (pl > 0 && i + pl <= sl && memcmp(s + i, p, pl) == 0) {
                        if (blen + rl + 1 >= cap) { cap = cap*2 + rl; buf = realloc(buf, cap); }
                        memcpy(buf + blen, r, rl); blen += rl; i += pl;
                    } else {
                        if (blen + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
                        buf[blen++] = s[i++];
                    }
                }
                SxlValue out = make_string(buf, blen);
                free(buf); value_release(obj); value_release(a); value_release(b);
                return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "contains") == 0 && n_args == 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                bool found = false;
                if (a.kind == VAL_STRING && a.u.obj->str_len <= obj.u.obj->str_len) {
                    found = a.u.obj->str_len == 0 || !!memmem(obj.u.obj->str, obj.u.obj->str_len, a.u.obj->str, a.u.obj->str_len);
                }
                value_release(obj); value_release(a);
                return make_bool(found);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "starts_with") == 0 && n_args == 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                bool yes = false;
                if (a.kind == VAL_STRING && a.u.obj->str_len <= obj.u.obj->str_len) {
                    yes = memcmp(obj.u.obj->str, a.u.obj->str, a.u.obj->str_len) == 0;
                }
                value_release(obj); value_release(a);
                return make_bool(yes);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "ends_with") == 0 && n_args == 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                bool yes = false;
                if (a.kind == VAL_STRING && a.u.obj->str_len <= obj.u.obj->str_len) {
                    yes = memcmp(obj.u.obj->str + obj.u.obj->str_len - a.u.obj->str_len, a.u.obj->str, a.u.obj->str_len) == 0;
                }
                value_release(obj); value_release(a);
                return make_bool(yes);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "find") == 0 && n_args >= 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                sxl_i64 result = -1;
                if (a.kind == VAL_STRING && a.u.obj->str_len <= obj.u.obj->str_len) {
                    if (a.u.obj->str_len == 0) result = 0;
                    else {
                        void *p = memmem(obj.u.obj->str, obj.u.obj->str_len, a.u.obj->str, a.u.obj->str_len);
                        if (p) result = (sxl_i64)((char*)p - obj.u.obj->str);
                    }
                }
                value_release(obj); value_release(a);
                return make_int(result);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "rfind") == 0 && n_args >= 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                sxl_i64 result = -1;
                if (a.kind == VAL_STRING && a.u.obj->str_len <= obj.u.obj->str_len) {
                    if (a.u.obj->str_len == 0) result = (sxl_i64)obj.u.obj->str_len;
                    else {
                        for (sxl_i64 i = (sxl_i64)obj.u.obj->str_len - (sxl_i64)a.u.obj->str_len; i >= 0; i--) {
                            if (memcmp(obj.u.obj->str + i, a.u.obj->str, a.u.obj->str_len) == 0) { result = i; break; }
                        }
                    }
                }
                value_release(obj); value_release(a);
                return make_int(result);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "count") == 0 && n_args == 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                sxl_i64 cnt = 0;
                if (a.kind == VAL_STRING && a.u.obj->str_len <= obj.u.obj->str_len) {
                    if (a.u.obj->str_len == 0) cnt = (sxl_i64)obj.u.obj->str_len + 1;
                    else {
                        size_t i = 0;
                        while (i + a.u.obj->str_len <= obj.u.obj->str_len) {
                            if (memcmp(obj.u.obj->str + i, a.u.obj->str, a.u.obj->str_len) == 0) { cnt++; i += a.u.obj->str_len; }
                            else i++;
                        }
                    }
                }
                value_release(obj); value_release(a);
                return make_int(cnt);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "join") == 0 && n_args == 1) {
                SxlValue lst = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                if (lst.kind != VAL_LIST && lst.kind != VAL_TUPLE) {
                    set_error(loc, "string.join expects a list");
                    *ok = false; value_release(obj); value_release(lst); return make_none();
                }
                size_t cap = 16, len = 0; char *buf = malloc(cap);
                for (size_t i = 0; i < lst.u.obj->list_count; i++) {
                    if (i) {
                        if (len + obj.u.obj->str_len + 1 >= cap) { while (len + obj.u.obj->str_len + 1 >= cap) cap *= 2; buf = realloc(buf, cap); }
                        memcpy(buf + len, obj.u.obj->str, obj.u.obj->str_len); len += obj.u.obj->str_len;
                    }
                    SxlValue v = lst.u.obj->list[i];
                    char *s2 = NULL; size_t l2 = 0, c2 = 0;
                    sxl_value_str(v, &s2, &l2, &c2, false);
                    if (len + l2 + 1 >= cap) { while (len + l2 + 1 >= cap) cap *= 2; buf = realloc(buf, cap); }
                    memcpy(buf + len, s2, l2); len += l2;
                    free(s2);
                }
                SxlValue out = make_string(buf, len);
                free(buf); value_release(obj); value_release(lst);
                return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "lstrip") == 0) {
                size_t a = 0, b = obj.u.obj->str_len;
                while (a < b && isspace((unsigned char)obj.u.obj->str[a])) a++;
                SxlValue out = make_string(obj.u.obj->str + a, b - a);
                value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "rstrip") == 0) {
                size_t a = 0, b = obj.u.obj->str_len;
                while (b > a && isspace((unsigned char)obj.u.obj->str[b-1])) b--;
                SxlValue out = make_string(obj.u.obj->str + a, b - a);
                value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && (strcmp(m, "startswith") == 0 || strcmp(m, "starts_with") == 0) && n_args == 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                bool yes = false;
                if (a.kind == VAL_STRING && a.u.obj->str_len <= obj.u.obj->str_len) {
                    yes = memcmp(obj.u.obj->str, a.u.obj->str, a.u.obj->str_len) == 0;
                }
                value_release(obj); value_release(a);
                return make_bool(yes);
            }
            if (obj.kind == VAL_STRING && (strcmp(m, "endswith") == 0 || strcmp(m, "ends_with") == 0) && n_args == 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                bool yes = false;
                if (a.kind == VAL_STRING && a.u.obj->str_len <= obj.u.obj->str_len) {
                    yes = memcmp(obj.u.obj->str + obj.u.obj->str_len - a.u.obj->str_len, a.u.obj->str, a.u.obj->str_len) == 0;
                }
                value_release(obj); value_release(a);
                return make_bool(yes);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "title") == 0) {
                size_t n2 = obj.u.obj->str_len;
                char *buf = malloc(n2 + 1);
                bool word_start = true;
                for (size_t i = 0; i < n2; i++) {
                    unsigned char c = (unsigned char)obj.u.obj->str[i];
                    if (isalnum(c)) {
                        buf[i] = word_start ? toupper(c) : tolower(c);
                        word_start = false;
                    } else {
                        buf[i] = (char)c;
                        word_start = true;
                    }
                }
                buf[n2] = 0;
                SxlValue out = make_string(buf, n2);
                free(buf); value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "capitalize") == 0) {
                size_t n2 = obj.u.obj->str_len;
                char *buf = malloc(n2 + 1);
                for (size_t i = 0; i < n2; i++)
                    buf[i] = (char)tolower((unsigned char)obj.u.obj->str[i]);
                if (n2 > 0) buf[0] = (char)toupper((unsigned char)buf[0]);
                buf[n2] = 0;
                SxlValue out = make_string(buf, n2);
                free(buf); value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "isdigit") == 0) {
                bool all = obj.u.obj->str_len > 0;
                for (size_t i = 0; i < obj.u.obj->str_len && all; i++)
                    if (!isdigit((unsigned char)obj.u.obj->str[i])) all = false;
                value_release(obj); return make_bool(all);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "isalpha") == 0) {
                bool all = obj.u.obj->str_len > 0;
                for (size_t i = 0; i < obj.u.obj->str_len && all; i++)
                    if (!isalpha((unsigned char)obj.u.obj->str[i])) all = false;
                value_release(obj); return make_bool(all);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "isalnum") == 0) {
                bool all = obj.u.obj->str_len > 0;
                for (size_t i = 0; i < obj.u.obj->str_len && all; i++)
                    if (!isalnum((unsigned char)obj.u.obj->str[i])) all = false;
                value_release(obj); return make_bool(all);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "isspace") == 0) {
                bool all = obj.u.obj->str_len > 0;
                for (size_t i = 0; i < obj.u.obj->str_len && all; i++)
                    if (!isspace((unsigned char)obj.u.obj->str[i])) all = false;
                value_release(obj); return make_bool(all);
            }
            if (obj.kind == VAL_STRING && strcmp(m, "splitlines") == 0) {
                SxlValue out = make_list();
                const char *s = obj.u.obj->str; size_t sl = obj.u.obj->str_len;
                size_t start = 0;
                for (size_t i = 0; i < sl; i++) {
                    if (s[i] == '\n') {
                        size_t end = i;
                        if (end > start && s[end-1] == '\r') end--;
                        list_push(out, make_string(s + start, end - start));
                        start = i + 1;
                    }
                }
                if (start < sl) list_push(out, make_string(s + start, sl - start));
                value_release(obj); return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "center") == 0 && n_args == 1) {
                SxlValue w = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                if (w.kind != VAL_INT) {
                    set_error(loc, "string.center expects an int width");
                    *ok = false; value_release(obj); value_release(w); return make_none();
                }
                sxl_i64 width = w.u.i;
                size_t n2 = obj.u.obj->str_len;
                if ((sxl_i64)n2 >= width) {
                    SxlValue out = make_string(obj.u.obj->str, n2);
                    value_release(w); value_release(obj); return out;
                }
                sxl_i64 total = width;
                sxl_i64 left = (total - (sxl_i64)n2) / 2;
                sxl_i64 right = total - (sxl_i64)n2 - left;
                char *buf = malloc((size_t)total + 1);
                size_t k = 0;
                for (sxl_i64 i = 0; i < left; i++) buf[k++] = ' ';
                memcpy(buf + k, obj.u.obj->str, n2); k += n2;
                for (sxl_i64 i = 0; i < right; i++) buf[k++] = ' ';
                SxlValue out = make_string(buf, k);
                free(buf); value_release(w); value_release(obj);
                return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "zfill") == 0 && n_args == 1) {
                SxlValue w = eval_node(args[0], env, ok);
                if (!*ok) { value_release(obj); return make_none(); }
                if (w.kind != VAL_INT) {
                    set_error(loc, "string.zfill expects an int width");
                    *ok = false; value_release(obj); value_release(w); return make_none();
                }
                size_t n2 = obj.u.obj->str_len;
                sxl_i64 width = w.u.i;
                bool has_sign = (n2 > 0 && (obj.u.obj->str[0] == '+' || obj.u.obj->str[0] == '-'));
                if ((sxl_i64)n2 >= width) {
                    SxlValue out = make_string(obj.u.obj->str, n2);
                    value_release(w); value_release(obj); return out;
                }
                char *buf = malloc((size_t)width + 1);
                size_t k = 0;
                if (has_sign) buf[k++] = obj.u.obj->str[0];
                while (k < (size_t)width - (n2 - (has_sign ? 1 : 0))) buf[k++] = '0';
                memcpy(buf + k, obj.u.obj->str + (has_sign ? 1 : 0), n2 - (has_sign ? 1 : 0));
                k += n2 - (has_sign ? 1 : 0);
                SxlValue out = make_string(buf, k);
                free(buf); value_release(w); value_release(obj);
                return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "repeat") == 0 && n_args == 1) {
                SxlValue a = eval_node(args[0], env, ok); if (!*ok) { value_release(obj); return make_none(); }
                if (a.kind != VAL_INT) { set_error(loc, "string.repeat expects int"); *ok = false; value_release(obj); value_release(a); return make_none(); }
                sxl_i64 n = a.u.i < 0 ? 0 : a.u.i;
                size_t total = obj.u.obj->str_len * (size_t)n;
                char *buf = malloc(total + 1);
                for (sxl_i64 i = 0; i < n; i++) memcpy(buf + i * obj.u.obj->str_len, obj.u.obj->str, obj.u.obj->str_len);
                buf[total] = 0;
                SxlValue out = make_string(buf, total);
                free(buf); value_release(obj); value_release(a);
                return out;
            }
            if (obj.kind == VAL_STRING && strcmp(m, "format") == 0) {
                /* Simple {} {0} {name} substitution. Empty {} uses an
                 * auto-incrementing positional index. {N} uses positional N.
                 * {name} is not supported in v1.1 (roadmap). */
                SxlValue *vals = n_args > 0 ? malloc(sizeof(SxlValue) * n_args) : NULL;
                for (int i = 0; i < n_args; i++) vals[i] = eval_node(args[i], env, ok);
                if (!*ok) { for (int i = 0; i < n_args; i++) value_release(vals[i]); free(vals); value_release(obj); return make_none(); }
                size_t cap = 16, len = 0; char *buf = malloc(cap);
                const char *s = obj.u.obj->str; size_t sl = obj.u.obj->str_len;
                size_t i = 0;
                int auto_idx = 0;
                while (i < sl) {
                    if (s[i] == '{' && i + 1 < sl && s[i+1] == '}') {
                        /* empty positional {} */
                        if (auto_idx < n_args) {
                            char *s2 = NULL; size_t l2 = 0, c2 = 0;
                            sxl_value_str(vals[auto_idx], &s2, &l2, &c2, false);
                            if (len + l2 + 1 >= cap) { while (len + l2 + 1 >= cap) cap *= 2; buf = realloc(buf, cap); }
                            memcpy(buf + len, s2, l2); len += l2;
                            free(s2);
                        }
                        auto_idx++;
                        i += 2;
                        continue;
                    }
                    if (s[i] == '{') {
                        /* find closing } */
                        size_t j = i + 1;
                        while (j < sl && s[j] != '}') j++;
                        if (j < sl) {
                            char spec[32]; size_t sp = j - i - 1;
                            if (sp >= sizeof(spec)) sp = sizeof(spec)-1;
                            memcpy(spec, s + i + 1, sp); spec[sp] = 0;
                            char *end; long idx = strtol(spec, &end, 10);
                            if (*end == 0 && idx >= 0 && idx < n_args) {
                                char *s2 = NULL; size_t l2 = 0, c2 = 0;
                                sxl_value_str(vals[idx], &s2, &l2, &c2, false);
                                if (len + l2 + 1 >= cap) { while (len + l2 + 1 >= cap) cap *= 2; buf = realloc(buf, cap); }
                                memcpy(buf + len, s2, l2); len += l2;
                                free(s2);
                            }
                            i = j + 1;
                            continue;
                        }
                    }
                    if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
                    buf[len++] = s[i++];
                }
                for (int k = 0; k < n_args; k++) value_release(vals[k]);
                free(vals);
                SxlValue out = make_string(buf, len);
                free(buf); value_release(obj);
                return out;
            }
            /* v1.28.0: threading objects - evaluate args to values and
             * route to the shared concurrency method impl */
            if (obj.kind == VAL_THREAD || obj.kind == VAL_LOCK) {
                SxlValue *vargs = NULL;
                if (n_args > 0) vargs = malloc(sizeof(SxlValue) * (size_t)n_args);
                for (int i = 0; i < n_args; i++) {
                    vargs[i] = eval_node(args[i], env, ok);
                    if (!*ok) {
                        for (int j = 0; j < i; j++) value_release(vargs[j]);
                        free(vargs);
                        value_release(obj);
                        return make_none();
                    }
                }
                SxlValue r = sxl_conc_core_method(obj, m, vargs, n_args, loc, ok);
                if (vargs) { for (int i = 0; i < n_args; i++) value_release(vargs[i]); free(vargs); }
                value_release(obj);
                return r;
            }
            set_error(loc, "Value has no method '%s'", m);
            *ok = false; value_release(obj);
            return make_none();
        } else if (obj.kind == VAL_MODULE || obj.kind == VAL_CLASS) {
            /* module.func() or Class.method(): look up the attribute and call
             * it as a regular function (no self binding). */
            SxlScope *scope = (obj.kind == VAL_MODULE)
                ? obj.u.obj->module_env->locals
                : obj.u.obj->class_env->locals;
            if (!scope_get(scope, callee->u.attr.attr, &fn)) {
                set_error(loc, "%s has no attribute '%s'",
                    obj.kind == VAL_MODULE ? "Module" : "Class",
                    callee->u.attr.attr);
                *ok = false; value_release(obj); return make_none();
            }
            fn = value_retain(fn);  /* borrowed from scope */
            value_release(obj);
        } else {
            set_error_t(loc, "TypeError", "Cannot call method on this value");
            *ok = false; value_release(obj); return make_none();
        }
    } else {
        fn = eval_node(callee, env, ok);
        if (!*ok) return make_none();
    }

    /* Evaluate positional args. */
    SxlValue *argvals = NULL;
    if (n_args > 0) {
        argvals = malloc(sizeof(SxlValue) * n_args);
        for (int i = 0; i < n_args; i++) {
            argvals[i] = eval_node(args[i], env, ok);
            if (!*ok) {
                for (int j = 0; j < i; j++) value_release(argvals[j]);
                /* argvals[i] is already released-or-scalar; don't touch it. */
                free(argvals);
                /* fn is borrowed from scope (eval_node returns unretained
                 * values for AST_NAME). Do NOT release it here. */
                if (has_self) value_release(bound_self);
                /* but bound_self was retained when we built it - safe to release */
                return make_none();
            }
        }
    }

    /* Dispatch. */
    SxlValue result = make_none();
    if (fn.kind == VAL_BUILTIN) {
        /* builtins take a packed args array. */
        bool bok = true;
        result = fn.u.obj->builtin(env, argvals ? argvals : NULL, n_args, NULL, 0, &bok);
        if (!bok) { *ok = false; }
    } else if (fn.kind == VAL_FUNC) {
        /* Phase 1 fast path: IR-compiled functions run on the register VM.
         * Bound methods, kwargs and default parameters keep the dynamic
         * path - the IR only lowers plain positional calls. */
        if (fn.u.obj->ir_func && !has_self && n_kwargs == 0 &&
            ((IrFunc *)fn.u.obj->ir_func)->n_caps > 0) {
            /* v1.14.0: closure with hidden capture params - append the
             * cells from the closure scope and take the register path. */
            result = sxl_rt_call_ir_captures(env->globals, fn, argvals, n_args, loc, ok);
            if (argvals) { for (int i = 0; i < n_args; i++) value_release(argvals[i]); free(argvals); }
            if (has_self) value_release(bound_self);
            value_release(fn);
            return result;
        }
        if (fn.u.obj->ir_func && !has_self && n_kwargs == 0) {
            bool vok = true;
            SxlValue vr = sxl_vm_call(fn.u.obj->ir_func, argvals, n_args,
                                      env->globals, loc, &vok);
            if (!vok) *ok = false;
            /* v1.39.0: native overflow deopts this call to the evaluator;
             * lowered functions are side-effect-free so the re-run is safe */
            if (!sxl_deopt_requested()) return vr;
            sxl_deopt_clear();
            *ok = true;
        }
        AstNode *fnode = fn.u.obj->func_node;
        /* v1.31.0: enforce declared generic annotations on the arguments */
        if (fnode && fnode->u.func.type_param_count > 0) {
            sxl_generics_check(fnode, argvals, n_args, env, loc, ok);
            if (!*ok) {
                if (argvals) { for (int i = 0; i < n_args; i++) value_release(argvals[i]); free(argvals); }
                if (has_self) value_release(bound_self);
                value_release(fn);
                return make_none();
            }
        }
        /* v1.28.0: calling an async def produces a coroutine object - the
         * body runs only when awaited under asyncio.run() */
        /* v1.37.0-wip: a generator function call returns a lazy generator */
        if (fnode && stmts_have_yield(fnode->u.func.body)) {
            SxlEnv *genv = env_new(env->globals);
            genv->locals = scope_new(fn.u.obj->closure ? fn.u.obj->closure->locals : NULL);
            size_t gstart = has_self ? 1 : 0;
            if (has_self && fnode->u.func.param_count > 0)
                scope_set(genv->locals, fnode->u.func.params[0], bound_self);
            for (size_t gi = gstart; gi < fnode->u.func.param_count; gi++) {
                if ((int)gi == fnode->u.func.vararg_index) continue;
                int gidx = (int)gi - (int)gstart;
                if (gidx < n_args) scope_set(genv->locals, fnode->u.func.params[gi], argvals[gidx]);
                else if (fnode->u.func.defaults[gi]) {
                    bool gdok;
                    SxlValue gdv = eval_node(fnode->u.func.defaults[gi], fn.u.obj->closure ? fn.u.obj->closure : env, &gdok);
                    scope_set(genv->locals, fnode->u.func.params[gi], gdv);
                    value_release(gdv);
                }
            }
            if (fnode->u.func.vararg_index >= 0) {
                SxlValue lst = make_list();
                size_t nnamed = fnode->u.func.param_count - gstart - 1;
                for (size_t k = nnamed; k < (size_t)n_args; k++)
                    list_push(lst, argvals[k]);
                scope_set(genv->locals, fnode->u.func.params[fnode->u.func.vararg_index], lst);
            }
            return make_gen_value(fnode, genv);
        }
        if (fnode && fnode->u.func.is_async) {
            SxlValue coro = sxl_conc_coro_from_call(fn, bound_self, has_self,
                                                    argvals, n_args,
                                                    kwargs, n_kwargs,
                                                    env, env->globals, loc, ok);
            if (argvals) { for (int i = 0; i < n_args; i++) value_release(argvals[i]); free(argvals); }
            if (has_self) value_release(bound_self);
            value_release(fn);
            return coro;
        }
        SxlEnv *callenv = env_new(env->globals);
        callenv->locals = scope_new(fn.u.obj->closure ? fn.u.obj->closure->locals : NULL);
        /* bind parameters. When called as a bound method, the first
         * parameter (self) is bound to the receiver and the user-supplied
         * positional args map to params[1..]. */
        size_t param_start = 0;
        if (has_self) {
            if (fnode->u.func.param_count > 0) {
                scope_set(callenv->locals, fnode->u.func.params[0], bound_self);
                param_start = 1;
            }
        }
        /* v1.37.0-wip: bind the defining class so super() resolves
         * lexically (the method object carries its class tag) */
        if (fn.u.obj->cls)
            scope_set(callenv->locals, "__class__", value_retain(*fn.u.obj->cls));
        /* v1.39.0: which keyword args a named parameter consumed */
        bool *kwused = n_kwargs > 0 ? calloc((size_t)n_kwargs, 1) : NULL;
        for (size_t i = param_start; i < fnode->u.func.param_count; i++) {
            if ((int)i == fnode->u.func.vararg_index) continue;  /* filled below */
            const char *pname = fnode->u.func.params[i];
            int idx = (int)i - (int)param_start;
            /* v1.34.0: numeric parameter annotations coerce int args to
             * float exactly like the IR's param-kind unbox at the call
             * boundary (def f(x: f64) called with 2 -> x is 2.0). */
            int8_t pk = (fnode->u.func.param_types && fnode->u.func.param_types[i])
                        ? eval_annot_kind(fnode->u.func.param_types[i]) : 0;
            if (idx >= 0 && idx < n_args) {
                scope_set(callenv->locals, pname, eval_coerce_kind(argvals[idx], pk));
            } else {
                /* v1.39.0: an explicit keyword argument beats the default
                 * value (it used to be shadowed by it) */
                bool found_kw = false;
                for (int k = 0; k < n_kwargs; k++) {
                    if (strcmp(kwargs[k]->u.kwarg.key, pname) == 0) {
                        SxlValue kv = eval_node(kwargs[k]->u.kwarg.value, env, ok);
                        if (!*ok) { /* handle */ }
                        scope_set(callenv->locals, pname, eval_coerce_kind(kv, pk));
                        value_release(kv);
                        found_kw = true;
                        if (kwused) kwused[k] = true;
                        break;
                    }
                }
                if (!found_kw && fnode->u.func.defaults[i]) {
                    bool defok;
                    SxlValue dv = eval_node(fnode->u.func.defaults[i], fn.u.obj->closure ? fn.u.obj->closure : env, &defok);
                    if (!defok) { *ok = false; }
                    scope_set(callenv->locals, pname, eval_coerce_kind(dv, pk));
                    value_release(dv);
                } else if (!found_kw) {
                    set_error(loc, "Missing argument '%s' to function", pname);
                    *ok = false;
                }
            }
        }
        if (!fnode->u.func.kwargs_name) { free(kwused); kwused = NULL; }   /* v1.39.0 */
        /* v1.37.0-wip: *args - every positional argument left over after the
         * named parameters becomes a list on the vararg param */
        if (*ok && fnode->u.func.vararg_index >= 0) {
            size_t vi = (size_t)fnode->u.func.vararg_index;
            SxlValue lst = make_list();
            /* named non-vararg params = param_count - param_start - 1; the
             * leftovers start at that index in argvals */
            size_t nnamed = fnode->u.func.param_count - param_start - 1;
            for (size_t k = nnamed; k < (size_t)n_args; k++)
                list_push(lst, argvals[k]);
            scope_set(callenv->locals, fnode->u.func.params[vi], lst);
        }
        /* v1.39.0: **kwargs - the keyword arguments NOT consumed by named
         * parameters land in a dict on the kwargs parameter. */
        if (*ok && fnode->u.func.kwargs_name) {
            SxlValue d = make_dict();
            /* the named parameters consumed their kwargs above; only the
             * leftovers land in the dict */
            for (int k = 0; k < n_kwargs; k++) {
                if (kwused[k]) continue;
                SxlValue key = make_string_c(kwargs[k]->u.kwarg.key);
                SxlValue kv = eval_node(kwargs[k]->u.kwarg.value, env, ok);
                if (!*ok) {
                    free(kwused);
                    value_release(key);
                    value_release(d);
                    return make_none();
                }
                dict_set(d, key, kv);
                value_release(key);
                value_release(kv);
            }
            free(kwused);
            kwused = NULL;
            scope_set(callenv->locals, fnode->u.func.kwargs_name, d);
            value_release(d);
        }
        if (*ok) {
            bool bkok;
            sxl_rt_arena_enter();
            Flow fl = eval_block(fnode->u.func.body, callenv, &bkok);
            sxl_rt_arena_leave();
            if (!bkok) *ok = false;
            if (fl.kind == FLOW_RETURN) {
                result = fl.value;  /* already retained by scope */
                /* v1.34.0: a numeric return annotation widens an int
                 * result to float, matching the IR ret-kind unbox at the
                 * call boundary (def p() -> f64 returning 0 yields 0.0). */
                int8_t rk = eval_annot_kind(fnode->u.func.return_type);
                if (rk == 1 && result.kind == VAL_INT) {
                    SxlValue fv = make_float((sxl_f64)result.u.i);
                    value_release(result);
                    result = fv;
                }
                value_retain(result);
            } else {
                result = make_none();
            }
            if (*ok && fl.kind == FLOW_RETURN && fnode->u.func.type_param_count > 0) {
                sxl_generics_ret(fnode, result, env, loc, ok);
            }
        }
        env_free(callenv);
    } else if (fn.kind == VAL_CLASS) {
        /* instantiation */
        SxlObject *o = obj_new(VAL_INSTANCE);
        o->cls = malloc(sizeof(SxlValue));
        o->cls[0] = value_retain(fn);
        o->attrs = env_new(env->globals);
        o->attrs->locals = scope_new(NULL);
        SxlValue inst = {0}; inst.kind = VAL_INSTANCE; inst.u.obj = o;
        /* v1.29.0: enum constructor - bind fields positionally onto the
         * instance already created above; no __init__ runs */
        bool enum_ctor = false;
        SxlValue ef;
        if (scope_get(fn.u.obj->class_env->locals, "__enum_fields__", &ef)) {
            enum_ctor = true;
            size_t nfields = ef.u.obj->list_count;
            if (n_args != (int)nfields) {
                SxlValue tagv;
                scope_get(fn.u.obj->class_env->locals, "__enum_tag__", &tagv);
                set_error(loc, "enum constructor '%s' expects %zu argument(s), got %d",
                          tagv.u.obj->str, nfields, n_args);
                *ok = false;
            } else {
                for (size_t i = 0; i < nfields; i++) {
                    scope_set(o->attrs->locals, ef.u.obj->list[i].u.obj->str, argvals[i]);
                }
            }
        }
        if (!enum_ctor)
        /* run __init__ if present */
        {
        SxlValue init;
        if (scope_get(fn.u.obj->class_env->locals, "__init__", &init)) {
            if (init.kind == VAL_FUNC) {
                SxlEnv *callenv = env_new(env->globals);
                callenv->locals = scope_new(init.u.obj->closure ? init.u.obj->closure->locals : NULL);
                scope_set(callenv->locals, "self", inst);
                scope_set(callenv->locals, "__class__", value_retain(fn));
                AstNode *ifn = init.u.obj->func_node;
                for (int i = 0; i < n_args && i + 1 < (int)ifn->u.func.param_count; i++) {
                    if (i + 1 == ifn->u.func.vararg_index) break;  /* the rest goes to *args */
                    scope_set(callenv->locals, ifn->u.func.params[i+1], argvals[i]);
                }
                if (ifn->u.func.vararg_index >= 0) {
                    SxlValue lst = make_list();
                    for (int k = (int)ifn->u.func.param_count - 2; k < n_args; k++)
                        list_push(lst, argvals[k]);
                    scope_set(callenv->locals, ifn->u.func.params[ifn->u.func.vararg_index], lst);
                }
                bool bkok;
                sxl_rt_arena_enter();
                eval_block(ifn->u.func.body, callenv, &bkok);
                sxl_rt_arena_leave();
                if (!bkok) *ok = false;
                env_free(callenv);
            }
        }
        }
        result = inst;
    } else if (fn.kind == VAL_BOUND) {
        /* call bound method: prepend receiver to args */
        SxlValue method = fn.u.obj->method;
        SxlValue recv = fn.u.obj->receiver;
        SxlValue *newargs = malloc(sizeof(SxlValue) * (n_args + 1));
        newargs[0] = value_retain(recv);
        for (int i = 0; i < n_args; i++) newargs[i+1] = value_retain(argvals[i]);
        /* recurse */
        bool bok;
        /* call as a plain function value */
        if (method.kind == VAL_FUNC) {
            SxlEnv *callenv = env_new(env->globals);
            callenv->locals = scope_new(method.u.obj->closure ? method.u.obj->closure->locals : NULL);
            scope_set(callenv->locals, "self", recv);
            AstNode *fnode = method.u.obj->func_node;
            if (method.u.obj->cls)
                scope_set(callenv->locals, "__class__", value_retain(*method.u.obj->cls));
            for (size_t i = 1; i < fnode->u.func.param_count; i++) {
                if ((int)i == fnode->u.func.vararg_index) continue;  /* filled below */
                int idx = (int)i - 1;
                if (idx < n_args) scope_set(callenv->locals, fnode->u.func.params[i], argvals[idx]);
                else if (fnode->u.func.defaults[i]) {
                    bool defok; SxlValue dv = eval_node(fnode->u.func.defaults[i], method.u.obj->closure, &defok);
                    scope_set(callenv->locals, fnode->u.func.params[i], dv);
                    value_release(dv);
                }
            }
            /* v1.37.0-wip: *args on methods */
            if (fnode->u.func.vararg_index >= 0) {
                SxlValue lst = make_list();
                for (size_t k = fnode->u.func.param_count - 2; k < (size_t)n_args; k++)
                    list_push(lst, argvals[k]);
                scope_set(callenv->locals, fnode->u.func.params[fnode->u.func.vararg_index], lst);
            }
            sxl_rt_arena_enter();
            Flow fl = eval_block(fnode->u.func.body, callenv, &bok);
            sxl_rt_arena_leave();
            if (!bok) *ok = false;
            if (fl.kind == FLOW_RETURN) { result = fl.value; value_retain(result); }
            env_free(callenv);
        } else if (method.kind == VAL_BUILTIN) {
            bool bok2 = true;
            result = method.u.obj->builtin(env, newargs, n_args + 1, NULL, 0, &bok2);
            if (!bok2) *ok = false;
        }
        for (int i = 0; i < n_args + 1; i++) value_release(newargs[i]);
        free(newargs);
    } else {
        set_error(loc, "Cannot call non-callable value");
        *ok = false;
    }

    /* release argvals */
    if (argvals) {
        for (int i = 0; i < n_args; i++) value_release(argvals[i]);
        free(argvals);
    }
    if (has_self) value_release(bound_self);
    value_release(fn);
    return result;
}

/* ---------- statement / block evaluation ---------- */

/* ---------- v1.29.0: enums, pattern matching, traits ---------- */

/* enum constructors are synthetic VAL_CLASS objects: class_node == NULL,
 * class_env carries hidden __enum_name__ / __enum_tag__ / __enum_fields__. */
static SxlValue make_enum_ctor(SxlEnv *env, const char *ename, const char *tag,
                               char **fields, size_t nfields, SxlLoc loc) {
    (void)loc;
    SxlValue cv = {0};
    cv.kind = VAL_CLASS;
    SxlObject *o = obj_new(VAL_CLASS);
    o->class_node = NULL;
    o->class_env = env_new(env->globals);
    o->class_env->locals = scope_new(env->locals);
    scope_set(o->class_env->locals, "__enum_name__", make_string_c(ename));
    scope_set(o->class_env->locals, "__enum_tag__", make_string_c(tag));
    SxlValue fl = make_list();
    for (size_t i = 0; i < nfields; i++) list_push(fl, make_string_c(fields[i]));
    scope_set(o->class_env->locals, "__enum_fields__", fl);
    value_release(fl);
    cv.u.obj = o;
    return cv;
}

static bool value_is_enum_tagged(SxlValue v) {
    if (v.kind != VAL_INSTANCE || !v.u.obj->cls) return false;
    SxlValue tag;
    return scope_get(v.u.obj->cls->u.obj->class_env->locals, "__enum_tag__", &tag);
}

static bool scope_has_name(SxlScope *s, const char *name) {
    for (size_t i = 0; i < s->count; i++)
        if (strcmp(s->names[i], name) == 0) return true;
    return false;
}

static bool is_trait_value(SxlValue v) {
    if (v.kind != VAL_CLASS) return false;
    SxlValue flag;
    return scope_get(v.u.obj->class_env->locals, "__is_trait__", &flag);
}

/* pattern matching: try to match `pat` against `subj`, binding captures
 * into env->locals. Bound capture names are recorded so a failed guard
 * can roll them back. Returns true on match; sets *ok=false on error. */
static bool match_one_pattern(AstNode *pat, SxlValue subj, SxlEnv *env,
                              char ***bound, size_t *nbound, size_t *bcap,
                              SxlLoc loc, bool *ok) {
    *ok = true;
    switch (pat->kind) {
        case AST_INT: case AST_FLOAT: case AST_STRING: case AST_BOOL: case AST_NONE: {
            SxlValue lit = eval_node(pat, env, ok);
            if (!*ok) return false;
            /* value_equals RETURNS the equality; its ok-flag is error state */
            bool eq = value_equals(lit, subj, ok);
            value_release(lit);
            return eq;
        }
        case AST_NAME: {
            const char *nm = pat->u.name.name;
            if (strcmp(nm, "_") == 0) return true;   /* wildcard */
            /* an in-scope enum constructor name is a TAG pattern: it matches
             * only that constructor's values and never captures */
            SxlValue cv;
            if (env_get(env, nm, &cv) && cv.kind == VAL_CLASS &&
                !is_trait_value(cv)) {
                SxlValue tag;
                if (scope_get(cv.u.obj->class_env->locals, "__enum_tag__", &tag)) {
                    /* the constructor value ITSELF is the singleton for a
                     * no-field tag; instances match through their class */
                    if (subj.kind == VAL_CLASS)
                        return subj.u.obj == cv.u.obj;
                    return value_is_enum_tagged(subj) &&
                           subj.u.obj->cls->u.obj == cv.u.obj;
                }
            }
            /* capture: bind the name */
            scope_set(env->locals, nm, subj);
            if (*nbound >= *bcap) {
                *bcap = *bcap ? *bcap * 2 : 8;
                *bound = realloc(*bound, *bcap * sizeof(char *));
            }
            (*bound)[(*nbound)++] = strdup(nm);
            return true;
        }
        case AST_CALL: {
            /* constructor pattern: Tag(pat1, ..., patN) */
            if (pat->u.call.callee->kind != AST_NAME) {
                set_error(loc, "match constructor pattern must use a plain name");
                *ok = false;
                return false;
            }
            const char *tag = pat->u.call.callee->u.name.name;
            if (!value_is_enum_tagged(subj)) {
                /* non-enum subject (bare tag, string, plain instance, ...)
                 * simply does not match a constructor pattern */
                return false;
            }
            SxlValue tagv;
            scope_get(subj.u.obj->cls->u.obj->class_env->locals, "__enum_tag__", &tagv);
            if (strcmp(tagv.u.obj->str, tag) != 0) return false;
            SxlValue fv;
            scope_get(subj.u.obj->cls->u.obj->class_env->locals, "__enum_fields__", &fv);
            size_t nfields = fv.u.obj->list_count;
            if (nfields != pat->u.call.arg_count) {
                set_error(loc, "pattern '%s' expects %zu field(s), enum value has %zu",
                          tag, pat->u.call.arg_count, nfields);
                *ok = false;
                return false;
            }
            for (size_t i = 0; i < nfields; i++) {
                const char *fname = fv.u.obj->list[i].u.obj->str;
                SxlValue fieldv;
                if (!scope_get(subj.u.obj->attrs->locals, fname, &fieldv)) return false;
                if (!match_one_pattern(pat->u.call.args[i], fieldv, env,
                                       bound, nbound, bcap, loc, ok)) {
                    if (!*ok) return false;
                    return false;   /* field pattern failed */
                }
            }
            return true;
        }
        case AST_LIST: {
            /* sequence pattern: [p1, ..., pN] matches lists and tuples */
            if (subj.kind != VAL_LIST && subj.kind != VAL_TUPLE) return false;
            size_t n = subj.u.obj->list_count;
            if (n != pat->u.list.count) return false;
            for (size_t i = 0; i < n; i++) {
                if (!match_one_pattern(pat->u.list.items[i], subj.u.obj->list[i], env,
                                       bound, nbound, bcap, loc, ok)) {
                    return false;
                }
            }
            return true;
        }
        default:
            set_error(loc, "unsupported pattern kind in match");
            *ok = false;
            return false;
    }
}

/* ---------- v1.32.0: debugger ---------- */
static int g_dbg_active = 0;
static int g_dbg_step = 0;
static int g_dbg_quit = 0;
static int *g_dbg_breaks = NULL;
static int g_dbg_breaks_n = 0, g_dbg_breaks_cap = 0;

void sxl_dbg_enable(void)  { g_dbg_active = 1; }
void sxl_dbg_disable(void) { g_dbg_active = 0; g_dbg_quit = 0; g_dbg_step = 0; }
void sxl_dbg_break_add(int line) {
    if (g_dbg_breaks_n >= g_dbg_breaks_cap) {
        g_dbg_breaks_cap = g_dbg_breaks_cap ? g_dbg_breaks_cap * 2 : 8;
        g_dbg_breaks = realloc(g_dbg_breaks, sizeof(int) * (size_t)g_dbg_breaks_cap);
    }
    g_dbg_breaks[g_dbg_breaks_n++] = line;
}
void sxl_dbg_break_del(int line) {
    for (int i = 0; i < g_dbg_breaks_n; i++)
        if (g_dbg_breaks[i] == line) { g_dbg_breaks[i] = g_dbg_breaks[--g_dbg_breaks_n]; return; }
}
static int sxl_dbg_hit(int line) {
    for (int i = 0; i < g_dbg_breaks_n; i++)
        if (g_dbg_breaks[i] == line) return 1;
    return 0;
}

/* the debugger prompt: runs between statements with live scope access */
static void sxl_dbg_repl(int line, SxlEnv *env) {
    char prompt[64];
    snprintf(prompt, sizeof(prompt), "dbg (line %d)> ", line);
    for (;;) {
        fputs(prompt, stdout);
        fflush(stdout);
        char cmd[512];
        if (!fgets(cmd, sizeof(cmd), stdin)) { g_dbg_quit = 1; return; }
        size_t cl = strlen(cmd);
        while (cl && (cmd[cl-1] == '\n' || cmd[cl-1] == '\r')) cmd[--cl] = 0;
        if (cl == 0) { g_dbg_step = 1; return; }
        if (strcmp(cmd, "c") == 0) { g_dbg_step = 0; return; }
        if (strcmp(cmd, "n") == 0) { g_dbg_step = 1; return; }
        if (strcmp(cmd, "q") == 0) { g_dbg_quit = 1; return; }
        if ((cmd[0] == 'b' || cmd[0] == 'd') && cmd[1] == ' ') {
            int ln = atoi(cmd + 2);
            if (cmd[0] == 'b') sxl_dbg_break_add(ln);
            else sxl_dbg_break_del(ln);
            printf("breakpoints:");
            for (int i = 0; i < g_dbg_breaks_n; i++) printf(" %d", g_dbg_breaks[i]);
            printf("\n");
            continue;
        }
        if (strncmp(cmd, "p ", 2) == 0) {
            /* evaluate an expression in the live scope */
            SxlLexResult lr = sxl_lex(cmd + 2, "<dbg>");
            if (!lr.error) {
                SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, "<dbg>");
                if (!pr.error.message && pr.program->count > 0) {
                    AstNode *e = pr.program->items[0];
                    if (e->kind == AST_EXPR_STMT && e->u.block.body->count > 0) {
                        bool ok;
                        SxlValue v = eval_node(e->u.block.body->items[0], env, &ok);
                        if (ok) {
                            char *out = NULL; size_t ol = 0, oc = 0;
                            sxl_value_str(v, &out, &ol, &oc, false);
                            printf("%s\n", out ? out : "None");
                            free(out);
                        } else {
                            char *msg = NULL; SxlLoc eloc;
                            if (sxl_error_take(&eloc, &msg)) { printf("error: %s\n", msg); free(msg); }
                        }
                        value_release(v);
                    } else printf("? (not an expression)\n");
                } else if (pr.error.message) printf("parse: %s\n", pr.error.message);
                sxl_parse_free(&pr);
            } else {
                printf("lex: %s\n", lr.error);
                sxl_lex_free(&lr);
                continue;
            }
            sxl_lex_free(&lr);
            continue;
        }
        printf("commands: b <line> | d <line> | n | c | p <expr> | q\n");
    }
}

static Flow eval_block(AstBlock *b, SxlEnv *env, bool *ok) {
    *ok = true;
    Flow flow = {0};
    flow.kind = FLOW_NORMAL;
    if (!b) return flow;
    for (size_t i = 0; i < b->count; i++) {
        AstNode *s = b->items[i];
        /* v1.32.0: debugger stop points (breakpoints / single stepping) */
        if (g_dbg_active && s && !g_dbg_quit &&
            (g_dbg_step || sxl_dbg_hit(s->loc.line))) {
            sxl_dbg_repl(s->loc.line, env);
            if (g_dbg_quit) {
                set_error(s->loc, "debugger quit");
                *ok = false;
                return flow;
            }
        }
        switch (s->kind) {
            case AST_EXPR_STMT: {
                /* body holds the expression */
                AstNode *e = s->u.block.body->items[0];
                SxlValue v = eval_node(e, env, ok);
                if (!*ok) return flow;
                value_release(v);
                break;
            }
            case AST_ASSIGN: case AST_AUGASSIGN: {
                SxlValue v = eval_node(s, env, ok);
                if (!*ok) return flow;
                value_release(v);
                break;
            }
            case AST_IF: {
                bool taken = false;
                for (size_t c = 0; c < s->u.if_stmt.clause_count; c++) {
                    AstNode *clause = s->u.if_stmt.clauses[c];
                    SxlValue cond = eval_node(clause->u.ternary.cond, env, ok);
                    if (!*ok) return flow;
                    bool t = is_truthy(cond);
                    value_release(cond);
                    if (t) {
                        flow = eval_block((AstBlock *)clause->u.ternary.then_branch, env, ok);
                        taken = true;
                        if (!*ok || flow.kind != FLOW_NORMAL) return flow;
                        break;
                    }
                }
                if (!taken && s->u.if_stmt.else_branch) {
                    flow = eval_block(s->u.if_stmt.else_branch, env, ok);
                    if (!*ok || flow.kind != FLOW_NORMAL) return flow;
                }
                break;
            }
            case AST_WHILE: {
                while (true) {
                    SxlValue cond = eval_node(s->u.while_stmt.cond, env, ok);
                    if (!*ok) return flow;
                    bool t = is_truthy(cond);
                    value_release(cond);
                    if (!t) break;
                    flow = eval_block(s->u.while_stmt.body, env, ok);
                    if (!*ok) return flow;
                    if (flow.kind == FLOW_BREAK) { flow.kind = FLOW_NORMAL; break; }
                    if (flow.kind == FLOW_CONTINUE) { flow.kind = FLOW_NORMAL; continue; }
                    if (flow.kind == FLOW_RETURN) return flow;
                }
                if (s->u.while_stmt.else_branch) {
                    flow = eval_block(s->u.while_stmt.else_branch, env, ok);
                    if (!*ok || flow.kind != FLOW_NORMAL) return flow;
                }
                break;
            }
            case AST_FOR: {
                SxlValue iter = eval_node(s->u.for_stmt.iterable, env, ok);
                if (!*ok) return flow;
                IterState st;
                if (!iter_init(iter, &st)) {
                    set_error(s->loc, "Cannot iterate over this value");
                    *ok = false;
                    value_release(iter);
                    return flow;
                }
                SxlValue item;
                while (iter_next(&st, &item) && *ok) {
                    assign_target(s->u.for_stmt.target, item, env, s->loc, ok);
                    value_release(item);
                    if (!*ok) break;
                    flow = eval_block(s->u.for_stmt.body, env, ok);
                    if (!*ok) break;
                    if (flow.kind == FLOW_BREAK) { flow.kind = FLOW_NORMAL; break; }
                    if (flow.kind == FLOW_CONTINUE) { flow.kind = FLOW_NORMAL; continue; }
                    if (flow.kind == FLOW_RETURN) { iter_free(&st); value_release(iter); return flow; }
                }
                iter_free(&st);
                value_release(iter);
                if (!*ok) return flow;
                if (st.gen_failed) { *ok = false; return flow; }
                if (s->u.for_stmt.else_branch) {
                    flow = eval_block(s->u.for_stmt.else_branch, env, ok);
                    if (!*ok || flow.kind != FLOW_NORMAL) return flow;
                }
                break;
            }
            case AST_FUNC: {
                SxlValue fv = {0};
                fv.kind = VAL_FUNC;
                SxlObject *o = obj_new(VAL_FUNC);
                o->func_node = s;
                /* Phase 1: try to lower this function to typed register IR.
                 * NULL means the body needs the full dynamic evaluator.
                 * v1.40.0: side-effectful defs (module-attr calls, or calls
                 * into such defs) never lower - the native deopt re-run
                 * must not repeat their observable calls. */
                {
                    bool se_def = ir_func_calls_module_attr(s);
                    if (!se_def && s->u.func.name) {
                        for (int k = 0; k < g_se_n; k++)
                            if (strcmp(s->u.func.name, g_se_names[k]) == 0) { se_def = true; break; }
                    }
                    o->ir_func = se_def ? NULL : sxl_ir_build_func(s);
                }
                /* Capture the defining scope chain by sharing it. Scopes
                 * are reference-counted, so the chain stays alive even when
                 * the defining call frame has returned. This gives closures
                 * Python-style late binding and makes `nonlocal` writes
                 * reach the defining frame. */
                o->closure = env_new(env->globals);
                o->closure->locals = env->locals;
                scope_retain(o->closure->locals);
                fv.u.obj = o;
                env_set(env, s->u.func.name, fv);
                value_release(fv);
                break;
            }
            case AST_CLASS: {
                SxlValue cv = {0};
                cv.kind = VAL_CLASS;
                SxlObject *o = obj_new(VAL_CLASS);
                o->class_node = s;
                o->class_env = env_new(env->globals);
                o->class_env->locals = scope_new(env->locals);
                /* run class body to populate methods */
                bool bkok;
                eval_block(s->u.class_def.body, o->class_env, &bkok);
                if (!bkok) { *ok = false; return flow; }
                /* Inherit methods from base classes. For each base, copy any
                 * method the derived class did not itself define. */
                SxlValue traits_list = make_list();   /* v1.29.0: trait bases */
                SxlValue first_base = make_none();
                bool have_first_base = false;
                for (size_t bi = 0; bi < s->u.class_def.base_count; bi++) {
                    SxlValue base_val = eval_node(s->u.class_def.bases[bi], env, &bkok);
                    if (!bkok) { *ok = false; value_release(traits_list); return flow; }
                    if (base_val.kind != VAL_CLASS) {
                        set_error(s->loc, "Base class is not a class");
                        *ok = false; value_release(base_val);
                        return flow;
                    }
                    /* v1.37.0-wip: remember the first real (non-trait) base
                     * for super() resolution */
                    if (!have_first_base) {
                        SxlValue itf;
                        if (!scope_get(base_val.u.obj->class_env->locals, "__is_trait__", &itf)) {
                            first_base = value_retain(base_val);
                            have_first_base = true;
                        }
                    }
                    SxlScope *bs = base_val.u.obj->class_env->locals;
                    bool base_is_trait = is_trait_value(base_val);   /* v1.29.0 */
                    for (size_t i = 0; i < bs->count && !base_is_trait; i++) {
                        if (bs->names[i][0] == '_' && bs->names[i][1] == '_') continue;
                        bool already = false;
                        for (size_t j = 0; j < o->class_env->locals->count; j++) {
                            if (strcmp(o->class_env->locals->names[j], bs->names[i]) == 0) {
                                already = true; break;
                            }
                        }
                        if (!already) {
                            scope_set(o->class_env->locals, bs->names[i], bs->vals[i]);
                        }
                    }
                    /* v1.29.0: a trait base copies only its concrete
                     * defaults (abstract defs stay abstract) and its
                     * requireds must be implemented by this class */
                    if (base_is_trait) {
                        SxlScope *bs2 = base_val.u.obj->class_env->locals;
                        for (size_t i = 0; i < bs2->count; i++) {
                            if (bs2->names[i][0] == '_' && bs2->names[i][1] == '_') continue;
                            SxlValue mv = bs2->vals[i];
                            bool concrete = mv.kind == VAL_FUNC && mv.u.obj->func_node &&
                                            mv.u.obj->func_node->u.func.body->count > 0;
                            if (!concrete) continue;   /* abstract: not copied */
                            bool already = false;
                            for (size_t j = 0; j < o->class_env->locals->count; j++) {
                                if (strcmp(o->class_env->locals->names[j], bs2->names[i]) == 0) {
                                    already = true; break;
                                }
                            }
                            if (!already) scope_set(o->class_env->locals, bs2->names[i], mv);
                        }
                        SxlValue reqv;
                        scope_get(bs2, "__trait_required__", &reqv);
                        SxlValue tn;
                        scope_get(bs2, "__trait_name__", &tn);
                        for (size_t i = 0; i < reqv.u.obj->list_count; i++) {
                            const char *req = reqv.u.obj->list[i].u.obj->str;
                            if (!scope_has_name(o->class_env->locals, req)) {
                                set_error(s->loc,
                                    "class '%s' does not implement trait method '%s' "
                                    "(required by trait '%s')",
                                    s->u.class_def.name, req, tn.u.obj->str);
                                *ok = false;
                                value_release(base_val);
                                value_release(traits_list);
                                return flow;
                            }
                        }
                        list_push(traits_list, base_val);
                    }
                    value_release(base_val);
                }
                scope_set(o->class_env->locals, "__traits__", traits_list);
                value_release(traits_list);
                /* v1.37.0-wip: super() support - bind the base chain root
                 * and tag every method defined HERE with its defining class
                 * (inherited copies keep the base's tag, so a method's
                 * super() always resolves against its own class) */
                if (have_first_base)
                    scope_set(o->class_env->locals, "__base__", first_base);
                {
                    SxlValue clsself = {0};
                    clsself.kind = VAL_CLASS;
                    clsself.u.obj = o;
                    for (size_t mi = 0; mi < o->class_env->locals->count; mi++) {
                        SxlValue mv2 = o->class_env->locals->vals[mi];
                        if (mv2.kind == VAL_FUNC && mv2.u.obj && !mv2.u.obj->cls) {
                            mv2.u.obj->cls = malloc(sizeof(SxlValue));
                            mv2.u.obj->cls[0] = value_retain(clsself);
                        }
                    }
                }
                cv.u.obj = o;
                env_set(env, s->u.class_def.name, cv);
                value_release(cv);
                break;
            }
            case AST_ENUM: {
                /* v1.29.0: user-defined enum - synthetic constructor classes
                 * plus a module-like namespace bound to the enum name */
                SxlScope *members = scope_new(NULL);
                for (size_t i = 0; i < s->u.enum_def.ctor_count; i++) {
                    SxlValue ctor = make_enum_ctor(env, s->u.enum_def.name,
                                                   s->u.enum_def.ctors[i].tag,
                                                   s->u.enum_def.ctors[i].fields,
                                                   s->u.enum_def.ctors[i].field_count,
                                                   s->loc);
                    env_set(env, s->u.enum_def.ctors[i].tag, ctor);
                    scope_set(members, s->u.enum_def.ctors[i].tag, ctor);
                    value_release(ctor);
                }
                SxlValue ns = {0};
                ns.kind = VAL_MODULE;
                SxlObject *no = obj_new(VAL_MODULE);
                no->module_env = env_new(NULL);
                no->module_env->locals = members;
                no->module_env->globals = members;
                ns.u.obj = no;
                env_set(env, s->u.enum_def.name, ns);
                value_release(ns);
                break;
            }
            case AST_TRAIT: {
                /* v1.29.0: trait - a VAL_CLASS marked __is_trait__; body defs
                 * with empty blocks are abstract (required), others defaults */
                SxlValue tv = {0};
                tv.kind = VAL_CLASS;
                SxlObject *o = obj_new(VAL_CLASS);
                o->class_node = NULL;
                o->class_env = env_new(env->globals);
                o->class_env->locals = scope_new(env->locals);
                bool bkok;
                eval_block(s->u.trait_def.body, o->class_env, &bkok);
                if (!bkok) { *ok = false; return flow; }
                SxlValue req = make_list();
                for (size_t i = 0; i < s->u.trait_def.body->count; i++) {
                    AstNode *d = s->u.trait_def.body->items[i];
                    if (d->kind == AST_FUNC && d->u.func.body->count == 0 && d->u.func.name)
                        list_push(req, make_string_c(d->u.func.name));
                }
                scope_set(o->class_env->locals, "__is_trait__", make_bool(true));
                scope_set(o->class_env->locals, "__trait_name__", make_string_c(s->u.trait_def.name));
                scope_set(o->class_env->locals, "__trait_required__", req);
                value_release(req);
                tv.u.obj = o;
                env_set(env, s->u.trait_def.name, tv);
                value_release(tv);
                break;
            }
            case AST_MATCH: {
                /* v1.29.0: match/case with alternation, guards, captures.
                 * Failed guards roll their captures back. */
                bool bkok;
                SxlValue subj = eval_node(s->u.match_stmt.subject, env, ok);
                if (!*ok) return flow;
                char **bound = NULL;
                size_t nb = 0, bc = 0;
                bool ran = false;
                for (size_t ci = 0; ci < s->u.match_stmt.case_count && !ran; ci++) {
                    bool matched = false;
                    for (size_t ai = 0; ai < s->u.match_stmt.alt_counts[ci]; ai++) {
                        /* roll back the previous attempt's captures */
                        for (size_t k = 0; k < nb; k++) scope_remove(env->locals, bound[k]);
                        nb = 0;
                        if (!match_one_pattern(s->u.match_stmt.alts[ci][ai], subj, env,
                                               &bound, &nb, &bc, s->loc, ok)) {
                            if (!*ok) {
                                value_release(subj);
                                for (size_t k = 0; k < nb; k++) free(bound[k]);
                                free(bound);
                                return flow;
                            }
                            continue;   /* pattern did not match */
                        }
                        matched = true;
                        break;
                    }
                    if (!matched) continue;
                    if (s->u.match_stmt.guards[ci]) {
                        SxlValue g = eval_node(s->u.match_stmt.guards[ci], env, ok);
                        if (!*ok) {
                            value_release(subj);
                            for (size_t k = 0; k < nb; k++) { scope_remove(env->locals, bound[k]); free(bound[k]); }
                            free(bound);
                            return flow;
                        }
                        bool t = is_truthy(g);
                        value_release(g);
                        if (!t) continue;   /* guard failed: captures rolled back below */
                    }
                    Flow bf = eval_block(s->u.match_stmt.bodies[ci], env, &bkok);
                    ran = true;
                    for (size_t k = 0; k < nb; k++) free(bound[k]);   /* keep bindings live */
                    free(bound);
                    value_release(subj);
                    if (!bkok) { *ok = false; return flow; }
                    if (bf.kind != FLOW_NORMAL) return bf;
                }
                if (!ran) {
                    value_release(subj);
                    free(bound);
                }
                break;
            }
            case AST_IMPORT: {
                for (size_t i = 0; i < s->u.import.name_count; i++) {
                    const char *modname = s->u.import.names[i];
                    SxlValue mv = import_module(modname, env, ok);
                    if (!*ok) {
                        /* v1.31.0: fall back to filesystem modules
                         * (sxl_modules/) - SXP installs there */
                        char *emsg = NULL;
                        SxlLoc eloc;
                        bool have_err = sxl_error_take(&eloc, &emsg);
                        free(emsg);
                        bool fok;
                        mv = fs_import_module(modname, env, &fok);
                        if (!fok) {
                            if (have_err) set_error(eloc, "%s", "");
                            /* restore the builtin-table error message */
                            char *msg2 = NULL;
                            SxlLoc l2;
                            (void)sxl_error_take(&l2, &msg2);
                            free(msg2);
                            sxl_err_clear();
                            set_error(s->loc, "No module named '%s' "
                                "(looked in the builtin table and sxl_modules/)", modname);
                            *ok = false;
                            return flow;
                        }
                        *ok = true;
                    }
                    if (!*ok) return flow;
                    const char *bind_name = modname;
                    /* for "from X import a", the imported name is a binding
                     * from the module's namespace, not the module itself. */
                    if (s->u.import.module) {
                        /* from-form: pull attribute from module */
                        SxlValue attr;
                        if (!scope_get(mv.u.obj->module_env->locals, modname, &attr)) {
                            set_error(s->loc, "Module '%s' has no name '%s'",
                                      s->u.import.module, modname);
                            *ok = false;
                            value_release(mv);
                            return flow;
                        }
                        env_set(env, modname, attr);
                    } else {
                        if (s->u.import.alias) bind_name = s->u.import.alias;
                        env_set(env, bind_name, mv);
                    }
                    value_release(mv);
                }
                break;
            }
            case AST_RETURN: {
                SxlValue v = make_none();
                if (s->u.ret.value) {
                    v = eval_node(s->u.ret.value, env, ok);
                    if (!*ok) return flow;
                    value_retain(v);
                }
                flow.kind = FLOW_RETURN;
                flow.value = v;
                return flow;
            }
            case AST_BREAK:    flow.kind = FLOW_BREAK; return flow;
            case AST_CONTINUE: flow.kind = FLOW_CONTINUE; return flow;
            case AST_PASS:     break;
            case AST_GLOBAL: {
                for (size_t i = 0; i < s->u.names_list.name_count; i++) {
                    env_declare_global(env, s->u.names_list.names[i]);
                }
                break;
            }
            case AST_NONLOCAL: {
                for (size_t i = 0; i < s->u.names_list.name_count; i++) {
                    env_declare_nonlocal(env, s->u.names_list.names[i]);
                }
                break;
            }
            case AST_DELETE: {
                /* `del a, b` - unbind each name from the nearest enclosing
                 * scope that defines it. A name that is not bound at all is
                 * a runtime NameError, mirroring Python. This is also the
                 * dynamic counterpart of the borrow checker's "explicit
                 * move-out" - after `del x`, any later `x` read raises. */
                for (size_t i = 0; i < s->u.names_list.name_count; i++) {
                    const char *nm = s->u.names_list.names[i];
                    if (!env_remove(env, nm)) {
                        set_error(s->loc, "cannot delete name '%s' that is not bound", nm);
                        *ok = false;
                        return flow;
                    }
                }
                break;
            }
            case AST_TRY: {
                bool bkok;
                Flow tf = eval_block((AstBlock *)s->u.try_stmt.try_body, env, &bkok);
                if (!bkok && g_err.set) {
                    /* try to find a matching handler */
                    bool handled = false;
                    for (size_t i = 0; i < s->u.try_stmt.handler_count; i++) {
                        AstNode *h = s->u.try_stmt.handlers[i];
                        /* v1.37.0: match by exception TYPE. Bare except and
                         * `except Exception` catch everything; a named
                         * handler matches its class name (with a legacy
                         * message-prefix fallback for old scripts). */
                        const char *en = h->u.kwarg.key;
                        const char *et = sxl_err_type();
                        bool m = !en || !en[0] || strcmp(en, "Exception") == 0 ||
                                 strcmp(en, et) == 0 ||
                                 (g_err.msg && strncmp(g_err.msg, en, strlen(en)) == 0 &&
                                  g_err.msg[strlen(en)] == ':');
                        handled = m;
                        if (!m) continue;
                        if (s->u.try_stmt.finally_branch) {
                            Flow ff = eval_block(s->u.try_stmt.finally_branch, env, &bkok);
                            (void)ff;
                        }
                        /* v1.35.0: `except ... as e` binds the error message
                         * as a string for the handler body */
                        if (h->u.kwarg.as_name && g_err.msg) {
                            SxlValue ev = make_string(g_err.msg, (sxl_u32)strlen(g_err.msg));
                            scope_set(env->locals, h->u.kwarg.as_name, ev);
                        }
                        /* clear error and run handler body */
                        sxl_err_clear();
                        Flow hf = eval_block((AstBlock *)h->u.kwarg.value, env, &bkok);
                        if (!bkok) { *ok = false; return flow; }
                        if (hf.kind != FLOW_NORMAL) return hf;
                        break;
                    }
                    if (!handled) {
                        if (s->u.try_stmt.finally_branch) {
                            eval_block(s->u.try_stmt.finally_branch, env, &bkok);
                        }
                        *ok = false;
                        return flow;
                    }
                } else if (!bkok) {
                    *ok = false; return flow;
                } else {
                    if (tf.kind != FLOW_NORMAL) {
                        if (s->u.try_stmt.finally_branch) {
                            Flow ff = eval_block(s->u.try_stmt.finally_branch, env, &bkok);
                            (void)ff;
                            if (!bkok) { *ok = false; return flow; }
                        }
                        return tf;
                    }
                    if (s->u.try_stmt.else_branch) {
                        Flow ef = eval_block(s->u.try_stmt.else_branch, env, &bkok);
                        if (!bkok) { *ok = false; return flow; }
                        if (ef.kind != FLOW_NORMAL) return ef;
                    }
                }
                if (s->u.try_stmt.finally_branch) {
                    bool fkok;
                    Flow ff = eval_block(s->u.try_stmt.finally_branch, env, &fkok);
                    if (!fkok) { *ok = false; return flow; }
                    if (ff.kind != FLOW_NORMAL) return ff;
                }
                break;
            }
            case AST_RAISE: {
                /* v1.37.0: the raised value becomes the error message
                 * (raise ValueError("boom") -> typed via the ctor; the
                 * ctor's typed error wins if it already fired) */
                if (s->u.raise.exc) {
                    SxlValue v = eval_node(s->u.raise.exc, env, ok);
                    if (!*ok) return flow;
                    char *rbuf = NULL; size_t rl = 0, rc = 0;
                    sxl_value_str(v, &rbuf, &rl, &rc, false);
                    set_error_t(s->loc, "Exception", "%.*s", (int)rl, rbuf);
                    free(rbuf);
                    value_release(v);
                } else {
                    set_error_t(s->loc, "Exception", "User-raised exception");
                }
                *ok = false;
                return flow;
            }
            default:
                set_error(s->loc, "Cannot execute statement kind %d", s->kind);
                *ok = false;
                return flow;
        }
    }
    return flow;
}

/* ---------- builtins & stdlib modules ---------- */
/* look up an attribute like the AST_ATTR evaluator does (instances,
 * modules, classes, dicts) - shared by hasattr/getattr */
static bool sxl_attr_lookup(SxlValue v, const char *nm, SxlValue *out) {
    if (v.kind == VAL_INSTANCE) {
        if (scope_get(v.u.obj->attrs->locals, nm, out)) return true;
        return v.u.obj->cls &&
               scope_get(v.u.obj->cls->u.obj->class_env->locals, nm, out);
    }
    if (v.kind == VAL_MODULE)
        return scope_get(v.u.obj->module_env->locals, nm, out);
    if (v.kind == VAL_CLASS)
        return scope_get(v.u.obj->class_env->locals, nm, out);
    if (v.kind == VAL_DICT) {
        SxlValue key = make_string_c(nm);
        bool f = dict_get(v, key, out);
        value_release(key);
        return f;
    }
    return false;
}
#include "builtins.inc"

/* ---------- program entry ---------- */

/* v1.39.0: evaluator-only source run - the AOT binary carries the source
 * text so a typed-overflow deopt can re-run the whole program on the
 * tree-walker, whose bigint promotion is exact. */
int sxl_eval_source_only(const char *source, const char *file) {
    SxlLexResult lr = sxl_lex(source, file);
    if (lr.error) {
        fprintf(stderr, "SXL: lex error in deopt re-run\n");
        sxl_lex_free(&lr);
        return 3;
    }
    SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, file);
    if (pr.error.message) {
        fprintf(stderr, "SXL: parse error in deopt re-run\n");
        sxl_parse_free(&pr);
        sxl_lex_free(&lr);
        return 3;
    }
    int vm_saved = sxl_vm_enabled;
    sxl_vm_enabled = 0;   /* pure tree-walker: exact bigint arithmetic */
    SxlEvalResult err = {0};
    int code = sxl_eval_program(pr.program, file, &err);
    sxl_vm_enabled = vm_saved;
    sxl_parse_free(&pr);
    sxl_lex_free(&lr);
    return code;
}

int sxl_eval_program(AstBlock *program, const char *file, SxlEvalResult *err) {
    err->ok = true;
    err->message = NULL;
    g_err.set = false;
    g_err.msg = NULL;

    SxlScope *globals = scope_new(NULL);
    register_builtins(globals);
    g_rt_globals = globals;
    sxl_vm_registry_reset();
    sxl_vm_stats_reset();
    sxl_ir_program_scan(program);   /* record annotated return kinds */
    if (sxl_arena_enabled && !g_rt_arena_inited) {
        sxl_arena_init(&g_rt_arena);
        g_rt_arena_inited = true;
    }
    SxlEnv *env = env_new(globals);
    env->locals = globals;

    /* expose __name__ */
    scope_set(globals, "__name__", make_string_c("__main__"));

    /* v1.23.0-wip: module statements on the VM. sxl_ir_build_top existed
     * only on the build (AOT) path - 'run' kept every module statement on
     * the evaluator, so the v1.18.0 typed-module-scalar work (annotation
     * when present, else infer from the value, merge_kind toward OBJ)
     * never actually reached the interpreter's top level. Bind the
     * module defs first (the __top__ IR filters them out; their registry
     * entries let __top__ call them through OP_CALL_USER), then build
     * __top__ itself. ANY build bail falls through to the evaluator
     * completely unchanged; a VM runtime error is NOT retried on the
     * evaluator (the failure already surfaced through g_err - re-running
     * would double every side effect before the error line). */
    bool top_ran = false;
    bool top_ok_all = true;
    SxlValue top_rv;
    top_rv.kind = VAL_NONE;
    /* v1.40.0: the side-effectful def set, computed before the VM top.
     * Import-module calls (fs.read, ...) and calls into side-effectful
     * defs, transitively, can observe the world - the native deopt
     * re-run must never repeat their calls. When any such def exists
     * the whole module stays on the evaluator, whose in-place bigint
     * promotion continues from the overflow point without re-executing. */
    g_se_n = 0;
    memset(g_se_names, 0, sizeof(g_se_names));
    for (size_t di = 0; di < program->count; di++) {
        AstNode *ds = program->items[di];
        if (ds && ds->kind == AST_FUNC && ds->u.func.name) {
            int se = ir_func_calls_module_attr(ds);
            if (getenv("SXL_SE_DEBUG"))
                fprintf(stderr, "[se] def %s module-attr=%d\n", ds->u.func.name, se);
            if (se && g_se_n < 64) g_se_names[g_se_n++] = ds->u.func.name;
        }
    }
    for (int round = 0; round < 4; round++) {
        for (size_t di = 0; di < program->count; di++) {
            AstNode *ds = program->items[di];
            if (!ds || ds->kind != AST_FUNC || !ds->u.func.name) continue;
            bool already = false;
            for (int k = 0; k < g_se_n; k++)
                if (ds->u.func.name == g_se_names[k]) { already = true; break; }
            if (already) continue;
            if (ir_func_calls_side_effect(ds, g_se_names, g_se_n) && g_se_n < 64)
                g_se_names[g_se_n++] = ds->u.func.name;
        }
    }
    int se_n = g_se_n;
    if (getenv("SXL_SE_DEBUG")) fprintf(stderr, "[se] side-effectful defs = %d\n", se_n);
    if (sxl_vm_enabled && !getenv("SXL_NO_TOPVM") && se_n == 0) {
        sxl_ir_last_bail_fn = NULL; sxl_ir_last_bail_why = NULL;
        for (size_t di = 0; di < program->count; di++) {
            AstNode *ds = program->items[di];
            if (!ds || ds->kind != AST_FUNC || !ds->u.func.name) continue;
            SxlValue fv = {0};
            fv.kind = VAL_FUNC;
            SxlObject *do_ = obj_new(VAL_FUNC);
            do_->func_node = ds;
            do_->ir_func = sxl_ir_build_func(ds);
            do_->closure = env_new(env->globals);
            do_->closure->locals = env->locals;
            scope_retain(do_->closure->locals);
            fv.u.obj = do_;
            env_set(env, ds->u.func.name, fv);
            value_release(fv);
        }
        /* v1.37.0-wip: a module with a *args def skips the VM top-level
         * entirely - the def's own IR build bails, so it has no registry
         * entry and __top__'s OP_CALL_USER/GNAME cannot reach it. The
         * evaluator path binds and calls it with the exact vararg
         * semantics (same rule as any other build bail). */
        bool has_vararg_def = false;
        for (size_t di = 0; di < program->count; di++) {
            AstNode *ds = program->items[di];
            if (ds && ds->kind == AST_FUNC &&
                (ds->u.func.vararg_index >= 0 || stmts_have_yield(ds->u.func.body) ||
                 stmts_have_biglit(ds->u.func.body))) {
                has_vararg_def = true;
                break;
            }
        }
        IrFunc *topfn = has_vararg_def ? NULL : sxl_ir_build_top(program);
        if (topfn && !sxl_ir_last_bail_why) {
            SxlLoc tloc = SXL_LOC_HERE(file, 1, 1);
            top_rv = sxl_vm_call(topfn, NULL, 0, globals, tloc, &top_ok_all);
            if (sxl_deopt_requested()) {
                sxl_deopt_clear();
                top_ran = false;
                top_ok_all = true;
            } else {
                top_ran = true;
            }
        }
        sxl_ir_last_bail_fn = NULL; sxl_ir_last_bail_why = NULL;
    }

    bool ok = true;
    Flow fl = {0};
    fl.kind = FLOW_NORMAL;
    int exit_code = SXL_EXIT_OK;
    if (top_ran && !top_ok_all) {
        ok = false;
    } else if (top_ran) {
        /* top-level return: if int, use as exit code */
        if (top_rv.kind == VAL_INT) exit_code = (int)top_rv.u.i;
    } else {
        fl = eval_block(program, env, &ok);
        if (ok && fl.kind == FLOW_RETURN) {
            /* top-level return: if int, use as exit code */
            if (fl.value.kind == VAL_INT) exit_code = (int)fl.value.u.i;
        }
    }
    if (!ok) {
        err->ok = false;
        err->message = g_err.msg ? strdup(g_err.msg) : strdup("Runtime error");
        err->loc = g_err.loc;
        exit_code = SXL_EXIT_RUNTIME;
    }

    /* v1.28.0: join any threads still running before the globals scope is
     * freed - thread bodies reference it (like Python's non-daemon
     * threads at interpreter exit). */
    sxl_conc_threads_wait_all();

    env_free(env);
    /* globals freed by env_free because env->locals == globals */
    if (sxl_ir_stats) sxl_vm_stats_report();
    if (sxl_arena_enabled && g_rt_arena_inited) {
        size_t bytes = 0, chunks = 0;
        sxl_arena_stats(&g_rt_arena, &bytes, &chunks);
        fprintf(stderr, "[arena] total allocated: %zu bytes across %zu chunk(s)\n",
                bytes, chunks);
    }
    free(g_err.msg);
    g_err.msg = NULL;
    return exit_code;
}

/* ---- Phase 4 (v1.10.0): per-call scratch-arena scopes ----
 *
 * sxl_vm_call and the evaluator's user-function call sites push a scope on
 * entry and pop it on exit (when --arena is on). Lists/dicts/sets created
 * during the call get arena-backed arrays; the leave-time eviction
 * evacuates whatever escaped, and everything else is reclaimed in one
 * shot instead of free() per object. */
static SxlArenaScope *g_rt_scope = NULL;

void sxl_rt_arena_enter(void) {
    if (!sxl_arena_enabled) return;
    if (!g_rt_arena_inited) {
        sxl_arena_init(&g_rt_arena);
        g_rt_arena_inited = true;
    }
    /* (Re-)registering is idempotent; run_program may already have created
     * the arena for its stats report, so this cannot be tied to the init. */
    sxl_arena_set_evict(rt_arena_evict);
    g_rt_scope = sxl_arena_enter(&g_rt_arena);
}

void sxl_rt_arena_leave(void) {
    if (!g_rt_scope) return;
    SxlArenaScope *s = g_rt_scope;
    g_rt_scope = NULL;
    sxl_arena_leave(s);
}

/* ============================================================
 * Runtime bridge: IR VM <-> evaluator (see rt_bridge.h).
 * Implemented here because the value constructors, refcounting
 * and call machinery are static to this file.
 * ============================================================ */

SxlValue sxl_rt_make_string(const char *s, size_t n) { return make_string(s, n); }
SxlValue sxl_rt_make_list(void)  { return make_list(); }
SxlValue sxl_rt_make_dict(void)  { return make_dict(); }
SxlValue sxl_rt_retain(SxlValue v) { return value_retain(v); }
void     sxl_rt_release(SxlValue v) { value_release(v); }

void sxl_rt_list_push(SxlValue list, SxlValue item) { list_push(list, item); }

void sxl_rt_list_set(SxlValue list, sxl_i64 idx, SxlValue v) {
    SxlObject *o = list.u.obj;
    /* v1.47.0-wip: the header contract ("releases old") is real now -
     * retain-before-release keeps xs[i] = xs[j] self-alias stores alive
     * exactly like the VM's frame_set_obj */
    SxlValue old_el = o->list[idx];
    o->list[idx] = value_retain(v);
    value_release(old_el);
    /* v1.19.0-wip Phase D: keep the flat mirror truthful */
    if (o->flat) {
        if ((v.kind == VAL_INT || v.kind == VAL_BOOL) && (size_t)idx < o->flat_cap)
            o->flat[idx] = v.kind == VAL_INT ? v.u.i : (sxl_i64)v.u.b;
        else
            flat_kill(o);
    }
}

/* v1.47.0-wip: JIT helper SXH_FLAT_KILL - the native SET_LIST store
 * drops the flat i64 mirror when the inline update cannot keep it true */
void sxl_rt_flat_kill(SxlObject *o) { flat_kill(o); }

bool sxl_rt_global_get(SxlScope *globals, const char *name, SxlValue *out) {
    return scope_get(globals ? globals : g_rt_globals, name, out);
}
void sxl_rt_global_set(SxlScope *globals, const char *name, SxlValue v) {
    scope_set(globals ? globals : g_rt_globals, name, v);
}

SxlValue sxl_rt_arith(int op, SxlValue a, SxlValue b, SxlLoc loc, bool *ok) {
    static int arith_dbg = -1;   /* v1.47.0-wip: getenv scans the environ */
    if (arith_dbg < 0) arith_dbg = getenv("SXL_ARITH_DEBUG") ? 1 : 0;
    if (arith_dbg)
        fprintf(stderr, "[arith] op=%d ak=%d bk=%d\n", op, a.kind, b.kind);
    return arith((BinOpKind)op, a, b, loc, ok);
}

bool sxl_rt_equals(SxlValue a, SxlValue b) {
    bool eq = false;
    if (!value_equals(a, b, &eq)) return false;
    return eq;
}

int sxl_rt_cmp(SxlValue a, SxlValue b, bool *ok) { return value_cmp(a, b, ok); }

bool sxl_rt_truthy(SxlValue v) { return is_truthy(v); }

SxlValue sxl_rt_len(SxlValue v, SxlLoc loc, bool *ok) {
    (void)loc;
    *ok = true;
    switch (v.kind) {
        case VAL_STRING: return make_int((sxl_i64)v.u.obj->str_len);
        case VAL_LIST: case VAL_TUPLE: case VAL_SET:
            return make_int((sxl_i64)v.u.obj->list_count);
        case VAL_DICT: return make_int((sxl_i64)v.u.obj->key_count);
        default:
            *ok = false;
            return make_none();
    }
}

SxlValue sxl_rt_unary(int op, SxlValue v, SxlLoc loc, bool *ok) {
    (void)loc;
    *ok = true;
    switch ((UnaryOpKind)op) {
        case UN_NEG:
            if (v.kind == VAL_INT) {
                /* v1.39.0: -INT64_MIN is exactly 2**63 */
                return (v.u.i == INT64_MIN)
                    ? big_neg(big_from_i64(v.u.i))
                    : make_int(-v.u.i);
            }
            if (v.kind == VAL_BIG) return big_neg(v);
            if (v.kind == VAL_FLOAT) return make_float(-v.u.f);
            if (v.kind == VAL_BOOL) return make_int(-(sxl_i64)v.u.b);
            *ok = false; return make_none();
        case UN_POS: return value_retain(v);
        case UN_NOT: return make_bool(!is_truthy(v));
        case UN_BITNOT:
            if (v.kind == VAL_INT) return make_int(~v.u.i);
            if (v.kind == VAL_BOOL) return make_int(~(sxl_i64)v.u.b);
            *ok = false; return make_none();
    }
    *ok = false;
    return make_none();
}

/* Dynamic indexing: lists/tuples (negative index allowed), strings
 * (1-char result), dicts (key lookup). Mirrors the AST_INDEX evaluator. */
SxlValue sxl_rt_index(SxlValue obj, SxlValue idx, SxlLoc loc, bool *ok) {
    *ok = true;
    if ((obj.kind == VAL_LIST || obj.kind == VAL_TUPLE || obj.kind == VAL_SET) &&
        idx.kind == VAL_INT) {
        sxl_i64 i = idx.u.i;
        if (i < 0) i += (sxl_i64)obj.u.obj->list_count;
        if (i < 0 || (size_t)i >= obj.u.obj->list_count) {
            sxl_rt_error(loc, "List index out of range: %lld", (long long)idx.u.i);
            *ok = false;
            return make_none();
        }
        return value_retain(obj.u.obj->list[i]);
    }
    if (obj.kind == VAL_STRING && idx.kind == VAL_INT) {
        /* v1.34.0: string indexing counts Unicode CODE POINTS like Python
         * (len("سلام") == 4 and w[0] is "س") - the shared sxl_rt_index is
         * used by the evaluator, the VM's INDEX_DYN and the JIT.
         * v1.38.0: O(1) reads. Pure-ASCII strings (the hot case: parser
         * and text-scanning loops) index bytes directly and return an
         * immortal cached 1-char object - zero scans, zero allocations.
         * Non-ASCII does ONE scan until the index is found. */
        SxlObject *o = obj.u.obj;
        size_t n = o->str_len;
        /* v1.39.0: pure ASCII AND binary (invalid UTF-8) strings index
         * bytes directly - gzip/deflate payloads stay byte-honest */
        if (sxl_str_is_bytewise(o)) {
            sxl_i64 i = idx.u.i;
            if (i < 0) i += (sxl_i64)n;
            if (i < 0 || (size_t)i >= n) {
                sxl_rt_error(loc, "String index out of range");
                *ok = false;
                return make_none();
            }
            unsigned char b = (unsigned char)o->str[i];
            return (b < 128) ? sxl_char_cached(b) : make_string(o->str + i, 1);
        }
        size_t nchars = sxl_str_nchars(o);
        sxl_i64 i = idx.u.i;
        if (i < 0) i += (sxl_i64)nchars;
        if (i < 0 || (size_t)i >= nchars) {
            sxl_rt_error(loc, "String index out of range");
            *ok = false;
            return make_none();
        }
        const char *s = o->str;
        size_t off = 0, cnt = 0;
        if (i >= 0) {
            for (size_t q = 0; q < n; q++) {
                if (((unsigned char)s[q] & 0xC0) != 0x80) {
                    if (cnt == (size_t)i) { off = q; break; }
                    cnt++;
                }
            }
        } else {
            for (size_t q = n; q-- > 0;) {
                if (((unsigned char)s[q] & 0xC0) != 0x80) {
                    if (cnt == (size_t)(-i - 1)) { off = q; break; }
                    cnt++;
                }
            }
        }
        size_t clen = 1;
        while (off + clen < n && (((unsigned char)s[off + clen] & 0xC0) == 0x80)) clen++;
        if (clen == 1 && (unsigned char)s[off] < 128) return sxl_char_cached((unsigned char)s[off]);
        return make_string(s + off, clen);
    }
    if (obj.kind == VAL_DICT) {
        SxlValue out;
        if (!dict_get(obj, idx, &out)) {
            sxl_rt_error(loc, "Key not found in dict");
            *ok = false;
            return make_none();
        }
        return value_retain(out);
    }
    sxl_rt_error(loc, "Cannot index this value");
    *ok = false;
    return make_none();
}

void sxl_rt_set_index(SxlValue obj, SxlValue idx, SxlValue v, SxlLoc loc, bool *ok) {
    *ok = true;
    if ((obj.kind == VAL_LIST) && idx.kind == VAL_INT) {
        sxl_i64 i = idx.u.i;
        if (i < 0) i += (sxl_i64)obj.u.obj->list_count;
        if (i < 0 || (size_t)i >= obj.u.obj->list_count) {
            sxl_rt_error(loc, "List index out of range: %lld", (long long)idx.u.i);
            *ok = false;
            return;
        }
        sxl_rt_list_set(obj, i, v);
        return;
    }
    if (obj.kind == VAL_DICT) {
        dict_set(obj, idx, v);
        return;
    }
    sxl_rt_error(loc, "Cannot assign into this value");
    *ok = false;
}

/* v1.37.0: typed variant for the VM/JIT runtimes (RecursionError etc.) */
void sxl_rt_error_t(SxlLoc loc, const char *etype, const char *fmt, ...) {
    if (g_err.set) return;
    g_err.set = true;
    g_err.loc = loc;
    g_err.etype = strdup(etype);
    va_list ap; va_start(ap, fmt);
    vasprintf(&g_err.msg, fmt, ap);
    va_end(ap);
}

void sxl_rt_error(SxlLoc loc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    set_error(loc, "%s", buf);
}

/* ---- v1.13.0 Phase B: attribute access for the IR/VM ----
 * Exact mirrors of eval_node's AST_ATTR read and the evaluator's
 * attribute-assignment rule; they live here because the object/scope
 * internals are file-static. The VM's OP_GET_ATTR / OP_SET_ATTR and the
 * JIT's helper fallback call these. */
bool sxl_rt_attr_get(SxlValue obj, const char *name, SxlValue *out) {
    if (getenv("SXL_ATTR_DEBUG") && obj.kind == VAL_INSTANCE)
        fprintf(stderr, "[getattr] %s\n", name);
    SxlValue v = {0}; v.kind = VAL_NONE;
    bool found = false;
    if (obj.kind == VAL_INSTANCE) {
        if (scope_get(obj.u.obj->attrs->locals, name, &v)) {
            *out = value_retain(v);
            return true;
        }
        if (obj.u.obj->cls) {
            SxlValue method;
            if (scope_get(obj.u.obj->cls->u.obj->class_env->locals, name, &method)) {
                /* v1.41.0: only functions bind as methods; class DATA
                 * attributes return raw (mirrors the evaluator fix) */
                if (method.kind == VAL_FUNC) {
                    SxlObject *b = obj_new(VAL_BOUND);
                    b->receiver = value_retain(obj);
                    b->method = value_retain(method);
                    value_release(method);
                    SxlValue bv = {0}; bv.kind = VAL_BOUND; bv.u.obj = b;
                    *out = bv;
                    return true;
                }
                *out = value_retain(method);
                return true;
            }
        }
        return false;
    }
    if (obj.kind == VAL_MODULE) {
        if (scope_get(obj.u.obj->module_env->locals, name, &v)) { *out = value_retain(v); return true; }
        return false;
    }
    if (obj.kind == VAL_CLASS) {
        if (scope_get(obj.u.obj->class_env->locals, name, &v)) { *out = value_retain(v); return true; }
        return false;
    }
    if (obj.kind == VAL_DICT) {
        SxlValue key = make_string_c(name);
        if (dict_get(obj, key, &v)) { *out = value_retain(v); value_release(key); return true; }
        value_release(key);
        return false;
    }
    return false;
}

bool sxl_rt_attr_set(SxlValue obj, const char *name, SxlValue v) {
    if (obj.kind != VAL_INSTANCE) return false;
    scope_set(obj.u.obj->attrs->locals, name, v);
    return true;
}

/* v1.14.0 Phase B: the iteration sequence of a value, exact iter_next
 * semantics - dicts yield a fresh keys list, sets/lists/tuples iterate
 * their element storage, strings their characters. */
/* v1.14.0 Phase B: dict/set literal construction for the IR
 * (OP_BUILD_DICT / OP_BUILD_SET). Thin exports of the static
 * constructors and insertors so the VM shares the exact insert
 * semantics (stringified keys, dedup). */
SxlValue sxl_rt_new_dict(void) { return make_dict(); }
SxlValue sxl_rt_new_set(void)   { return make_set(); }
void sxl_rt_dict_put(SxlValue d, SxlValue k, SxlValue v) { dict_set(d, k, v); }
void sxl_rt_set_add(SxlValue s, SxlValue item)           { set_add(s, item); }
SxlValue sxl_rt_new_list(void) { return make_list(); }
bool sxl_rt_scope_get(SxlScope *sc, const char *name, SxlValue *out) {
    return scope_get(sc, name, out);
}

/* v1.14.0 Phase B: build the VAL_FUNC for OP_MAKE_FUNC - wraps an IrFunc
 * with a fresh closure scope holding the captured cells (late binding:
 * the cells are shared references, not copied values). */
/* v1.14.0 Phase B: module import for the IR's OP_IMPORT - exact mirror
 * of import_module (the static lookup table lives in builtins.inc). */
SxlValue sxl_rt_import(const char *name, SxlLoc loc, bool *ok) {
    SxlLoc saved = g_err.loc;
    g_err.loc = loc;
    SxlValue v = import_module(name, NULL, ok);
    g_err.loc = saved;
    return v;
}

/* v1.14.0 Phase B: class machinery for the IR (OP_NEW_CLASS and friends).
 * Exact mirrors of the evaluator's AST_CLASS construction: fresh class
 * object, class_env chained to globals, methods added by name, and
 * inheritance as a flat copy of the base's non-overridden members. */
SxlValue sxl_rt_new_class(SxlScope *globals, const char *name) {
    SxlObject *o = obj_new(VAL_CLASS);
    /* v1.41.0: carry a synthetic class node so type()/str() report the
     * real class name on the IR path too (the evaluator's AST_CLASS
     * path always had the parsed node; calloc zeroes the rest, which is
     * exactly what the name-only readers want). */
    if (name) {
        AstNode *syn = calloc(1, sizeof(AstNode));
        syn->kind = AST_CLASS;
        syn->u.class_def.name = strdup(name);
        syn->u.class_def.name_len = strlen(name);
        o->class_node = syn;
    } else {
        o->class_node = NULL;
    }
    o->class_env = env_new(globals);
    o->class_env->locals = scope_new(NULL);
    SxlValue cv = {0}; cv.kind = VAL_CLASS; cv.u.obj = o;
    return cv;
}
void sxl_rt_class_add_method(SxlValue cls, const char *name, SxlValue method) {
    /* v1.41.0: carry the defining class on method values so super()
     * resolves for the IR-built classes too (the AST path does this at
     * class construction) */
    if (method.kind == VAL_FUNC && method.u.obj && !method.u.obj->cls) {
        method.u.obj->cls = malloc(sizeof(SxlValue));
        method.u.obj->cls[0] = value_retain(cls);
    }
    scope_set(cls.u.obj->class_env->locals, name, method);
}
/* v1.14.0 Phase B: the `in` operator with the evaluator's exact
 * semantics (list/tuple scan via value_equals, set containment, string
 * substring with the empty-needle rule, dict key lookup, range scan). */
/* v1.14.0 Phase B: slicing with the evaluator's exact index rules
 * (negative-index normalization, step-0 rejection, string/list/tuple
 * results). start/stop normalization happens here from the has_* flags,
 * mirroring eval_node's AST_SLICE branch line for line. */
SxlValue sxl_rt_slice(SxlValue obj, sxl_i64 start, sxl_i64 stop, sxl_i64 step,
                      bool has_start, bool has_stop, bool has_step,
                      SxlLoc loc, bool *ok) {
    if (getenv("SXL_SLICE_DEBUG"))
        fprintf(stderr, "[slice] obj.kind=%d start=%ld stop=%ld step=%ld hs=%d hstop=%d hstep=%d\n",
                obj.kind, (long)start, (long)stop, (long)step, has_start, has_stop, has_step);
    *ok = true;
    if (has_step && step == 0) {
        set_error(loc, "Slice step must be non-zero int");
        *ok = false;
        return make_none();
    }
    if (!has_step) step = 1;
    sxl_i64 len = 0;
    if (obj.kind == VAL_LIST || obj.kind == VAL_TUPLE) len = (sxl_i64)obj.u.obj->list_count;
    else if (obj.kind == VAL_STRING) {
        /* v1.35.0: slices index Unicode CODE POINTS like Python - len("سلام")
         * is 4 and w[::-1] reverses characters, not bytes. */
        len = (sxl_i64)sxl_str_nchars(obj.u.obj);   /* v1.38.0: memoized */
    }
    else {
        set_error(loc, "Cannot slice this value");
        *ok = false;
        return make_none();
    }
    if (step > 0) {
        if (!has_start) start = 0;
        else if (start < 0) start += len;
        if (!has_stop) stop = len;
        else if (stop < 0) stop += len;
        if (start < 0) start = 0;
        if (stop > len) stop = len;
    } else {
        if (!has_start) start = len - 1;
        else if (start < 0) start += len;
        if (!has_stop) stop = -1;
        else if (stop < 0) stop += len;
        if (start >= len) start = len - 1;
    }
    SxlValue out;
    if (obj.kind == VAL_STRING) {
        const char *s = obj.u.obj->str;
        size_t n = obj.u.obj->str_len;
        /* v1.39.0: byte slicing for ASCII AND binary strings */
        if (sxl_str_is_bytewise(obj.u.obj)) {
            /* pure-ASCII: byte offsets == code point indexes, byte fast path */
            size_t cap = 16; char *buf = malloc(cap); size_t blen = 0;
            for (sxl_i64 i = start; step > 0 ? i < stop : i > stop; i += step) {
                if (i < 0 || i >= len) break;
                if (blen + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
                buf[blen++] = s[i];
            }
            out = make_string(buf, blen);
            free(buf);
        } else {
            /* collect byte offsets of the code points once, then emit the
             * selected characters (multi-byte UTF-8 stays intact) */
            size_t *offs = malloc((size_t)len * sizeof(size_t));
            size_t cc = 0;
            for (size_t q = 0; q < n; q++)
                if (((unsigned char)s[q] & 0xC0) != 0x80) offs[cc++] = q;
            size_t cap = 16; char *buf = malloc(cap); size_t blen = 0;
            for (sxl_i64 i = start; step > 0 ? i < stop : i > stop; i += step) {
                if (i < 0 || i >= len) break;
                size_t off = offs[i];
                size_t cl = 1;
                while (off + cl < n && (((unsigned char)s[off + cl] & 0xC0) == 0x80)) cl++;
                while (blen + cl > cap) { cap *= 2; buf = realloc(buf, cap); }
                memcpy(buf + blen, s + off, cl);
                blen += cl;
            }
            out = make_string(buf, blen);
            free(buf);
            free(offs);
        }
    } else {
        out = make_list();
        for (sxl_i64 i = start; step > 0 ? i < stop : i > stop; i += step) {
            if (i < 0 || i >= len) break;
            list_push(out, obj.u.obj->list[i]);
        }
        if (obj.kind == VAL_TUPLE) out.kind = VAL_TUPLE;
    }
    return out;
}

bool sxl_rt_membership(SxlValue l, SxlValue r, SxlLoc loc, bool *ok) {
    bool found = false;
    if (r.kind == VAL_LIST || r.kind == VAL_TUPLE) {
        for (size_t i = 0; i < r.u.obj->list_count; i++) {
            bool eq; if (value_equals(l, r.u.obj->list[i], &eq) && eq) { found = true; break; }
        }
    } else if (r.kind == VAL_SET) {
        found = set_contains(r, l);
    } else if (r.kind == VAL_STRING && l.kind == VAL_STRING) {
        if (l.u.obj->str_len == 0) found = true;
        else if (l.u.obj->str_len <= r.u.obj->str_len) {
            found = !!memmem(r.u.obj->str, r.u.obj->str_len,
                             l.u.obj->str, l.u.obj->str_len);
        }
    } else if (r.kind == VAL_DICT) {
        SxlValue tmp; found = dict_get(r, l, &tmp);
    } else if (r.kind == VAL_RANGE) {
        if (l.kind == VAL_INT) {
            sxl_i64 st = r.u.obj->range_step;
            for (sxl_i64 x = r.u.obj->range_start;
                 (st > 0 ? x < r.u.obj->range_stop : x > r.u.obj->range_stop);
                 x += st) {
                if (x == l.u.i) { found = true; break; }
            }
        }
    } else {
        set_error(loc, "'in' on non-iterable");
        *ok = false;
        return false;
    }
    return found;
}

void sxl_rt_class_inherit(SxlValue derived, SxlValue base) {
    SxlScope *bs = base.u.obj->class_env->locals;
    for (size_t i = 0; i < bs->count; i++) {
        bool already = false;
        SxlScope *ds = derived.u.obj->class_env->locals;
        for (size_t j = 0; j < ds->count; j++) {
            if (strcmp(ds->names[j], bs->names[i]) == 0) { already = true; break; }
        }
        if (!already) scope_set(ds, bs->names[i], bs->vals[i]);
    }
}

SxlValue sxl_rt_make_func_value(void *callee_raw, SxlScope *globals, SxlValue *cells, int n_cells) {
    IrFunc *callee = (IrFunc *)callee_raw;
    SxlObject *o = obj_new(VAL_FUNC);
    o->ir_func = callee;
    o->func_node = NULL;
    SxlEnv *ce = env_new(globals);
    ce->locals = scope_new(NULL);
    for (int i = 0; i < n_cells && i < callee->n_caps; i++)
        scope_set(ce->locals, callee->names[callee->caps_name_idx[i]], cells[i]);
    o->closure = ce;
    SxlValue fv = {0}; fv.kind = VAL_FUNC; fv.u.obj = o;
    return fv;
}

/* v1.14.0 Phase B: call an ir_func that takes hidden capture params.
 * The captured values live in the VAL_FUNC's closure scope (created by
 * OP_MAKE_FUNC, or the evaluator's own closure env). Mirrors what
 * sxl_vm_call binds: params[0..n_params) = real args + cells. */
SxlValue sxl_rt_call_ir_captures(SxlScope *globals, SxlValue fnv,
                                 SxlValue *args, int n_args, SxlLoc loc, bool *ok) {
    IrFunc *ir = fnv.u.obj->ir_func;
    int n_tot = n_args + ir->n_caps;
    SxlValue *ext = (SxlValue *)malloc((size_t)(n_tot ? n_tot : 1) * sizeof(SxlValue));
    for (int i = 0; i < n_args; i++) ext[i] = args[i];
    for (int i = 0; i < ir->n_caps; i++) {
        const char *cname = ir->names[ir->caps_name_idx[i]];
        SxlValue cell;
        SxlEnv *cl = fnv.u.obj->closure;
        if (!cl || !scope_get(cl->locals, cname, &cell)) {
            free(ext);
            set_error(loc, "closure variable '%s' is not bound", cname);
            *ok = false;
            return make_none();
        }
        ext[n_args + i] = cell;   /* scope_get returns a borrowed value;
                                     sxl_vm_call's frame keeps it alive
                                     for the call's duration */
    }
    SxlValue r = sxl_vm_call(ir, ext, n_tot, globals, loc, ok);
    free(ext);
    return r;
}

SxlValue sxl_rt_iter_seq(SxlValue src, SxlLoc loc, bool *ok) {
    *ok = true;
    if (src.kind == VAL_DICT) {
        SxlValue out = make_list();
        for (size_t i = 0; i < src.u.obj->key_count; i++)
            list_push(out, src.u.obj->keys[i]);
        return out;
    }
    if (src.kind == VAL_LIST || src.kind == VAL_TUPLE || src.kind == VAL_SET ||
        src.kind == VAL_STRING) {
        return value_retain(src);
    }
    set_error(loc, "Cannot iterate over this value");
    *ok = false;
    return make_none();
}

/* ---- v1.13.0 Phase B: core-type builtin methods with VALUE args ----
 * Faithful ports of the evaluator's inline method branches (same order of
 * checks, same messages, same refcount discipline) so the IR's
 * OP_CALL_METHOD and the tree-walker can never disagree. The evaluator
 * keeps its AST-arg branches; this is the VM-side twin for pre-evaluated
 * values. */
static bool core_push_str(SxlValue list, const char *s, size_t n) {
    list_push(list, make_string(s, n));
    return true;
}

/* Method call entry for the IR: instance attribute callables first
 * (identical lookup + binding rules to the evaluator's method branch),
 * then the core-type builtin-method dispatch. */
SxlValue sxl_rt_method_call(SxlValue recv, const char *m, SxlValue *args, int n_args,
                            SxlScope *globals, SxlLoc loc, bool *ok) {
    if (recv.kind == VAL_INSTANCE) {
        SxlValue callee_v;
        if (sxl_rt_attr_get(recv, m, &callee_v)) {
            SxlValue r = sxl_rt_call_value(globals, callee_v, args, n_args, loc, ok);
            sxl_rt_release(callee_v);
            return r;
        }
        /* fall through to the error at the end - same message the
         * evaluator gives for missing instance methods */
    }
    /* v1.14.0: module methods (math.sqrt, json.loads, ...) - the evaluator
     * lowers obj.method(args) to an attr lookup on the module env plus a
     * dynamic call; mirror that exactly.
     * v1.15.0 fix: scope_get returns a BORROWED value - the release here
     * dropped the MODULE's own reference, so the second call to the same
     * module function used a freed builtin (heap-use-after-free; only the
     * IR/AOT path reaches this code, which is why the tree-walker hid it
     * - the OP_CALL_GNAME helper had the identical bug, fixed in v1.12.0). */
    if (recv.kind == VAL_MODULE) {
        SxlValue callee_v;
        /* v1.31.0: any callable member (builtins AND user functions from
         * filesystem-imported modules), not just C builtins */
        if (scope_get(recv.u.obj->module_env->locals, m, &callee_v) &&
            (callee_v.kind == VAL_BUILTIN || callee_v.kind == VAL_FUNC ||
             callee_v.kind == VAL_CLASS || callee_v.kind == VAL_BOUND)) {
            return sxl_rt_call_value(globals, callee_v, args, n_args, loc, ok);
        }
    }
    return sxl_rt_core_method(recv, m, args, n_args, loc, ok);
}

/* v1.14.0: a first-class value for a module-level IrFunc (the boot binds
 * these into globals so apply(factorial, 6) works exactly like the
 * evaluator's fn values). func_node is NULL; module fns never capture. */
SxlValue sxl_rt_make_ir_func_value(void *ir_callee) {
    SxlObject *o = obj_new(VAL_FUNC);
    o->ir_func = ir_callee;
    o->func_node = NULL;
    o->closure = NULL;
    SxlValue fv = {0}; fv.kind = VAL_FUNC; fv.u.obj = o;
    return fv;
}
SxlValue make_bool_exported(bool b) {
    SxlValue v = {0};
    v.kind = VAL_BOOL;
    v.u.b = b;
    return v;
}
void sxl_rt_unpack_check(SxlValue v, sxl_i64 n, SxlLoc loc, bool *ok) {
    if (v.kind != VAL_LIST && v.kind != VAL_TUPLE) {
        set_error(loc, "Cannot unpack non-iterable value");
        *ok = false;
        return;
    }
    if ((sxl_i64)v.u.obj->list_count != n) {
        set_error(loc, "Wrong number of values to unpack");
        *ok = false;
    }
}
bool sxl_rt_is_builtin_name(const char *name) {
    static const char *names[] = {
        "print", "input", "len", "range", "type", "str", "repr", "int",
        "next",
        "float", "bool", "abs", "sum", "min", "max", "sorted", "enumerate",
        "zip", "list", "dict", "tuple", "ord", "chr", "hex", "open", "exit",
        "set", "any", "all", "map", "filter", "reversed", "isinstance",
        "dir", "arena_info", NULL
    };
    for (int i = 0; names[i]; i++)
        if (strcmp(names[i], name) == 0) return true;
    return false;
}
SxlValue sxl_rt_core_method(SxlValue obj, const char *m, SxlValue *args, int n_args, SxlLoc loc, bool *ok) {
    *ok = true;
    /* v1.37.0-wip: generator.send(v) - resumes with v as the value of the
     * pending yield expression; returns the next yielded value */
    if (obj.kind == VAL_CORO && obj.u.obj->conc && obj.u.obj->conc_kind == SXL_CONC_GEN) {
        SxlGen *g = obj.u.obj->conc;
        if (strcmp(m, "send") == 0 && n_args == 1) {
            if (g->done || !g->started) {
                set_error(loc, "send(): generator is not running (use next() once first, or for-in)");
                *ok = false;
                return make_none();
            }
            value_release(g->send_val);
            g->send_val = value_retain(args[0]);
            SxlValue item = make_none();
            bool gok = true;
            if (!gen_resume(g, &item, loc, ok)) {
                if (*ok) set_error_t(loc, "StopIteration", "send(): generator is exhausted");
                *ok = false;
                return make_none();
            }
            return item;
        }
    }
    /* ---- string methods ---- */
    if (obj.kind == VAL_STRING) {
        const char *s = obj.u.obj->str; size_t sl = obj.u.obj->str_len;
        if (strcmp(m, "upper") == 0 && n_args == 0) {
            char *buf = malloc(sl + 1);
            for (size_t i = 0; i < sl; i++) buf[i] = toupper((unsigned char)s[i]);
            buf[sl] = 0;
            SxlValue out = make_string(buf, sl);
            free(buf); return out;
        }
        if (strcmp(m, "lower") == 0 && n_args == 0) {
            char *buf = malloc(sl + 1);
            for (size_t i = 0; i < sl; i++) buf[i] = tolower((unsigned char)s[i]);
            buf[sl] = 0;
            SxlValue out = make_string(buf, sl);
            free(buf); return out;
        }
        if (strcmp(m, "split") == 0) {
            SxlValue out = make_list();
            if (n_args == 0) {
                size_t i = 0;
                while (i < sl) {
                    while (i < sl && isspace((unsigned char)s[i])) i++;
                    size_t start = i;
                    while (i < sl && !isspace((unsigned char)s[i])) i++;
                    if (i > start) core_push_str(out, s + start, i - start);
                }
            } else {
                SxlValue sep = args[0];
                if (sep.kind != VAL_STRING) { sxl_rt_error(loc, "split separator must be string"); *ok = false; return make_none(); }
                const char *p = sep.u.obj->str; size_t pl = sep.u.obj->str_len;
                if (pl == 0) {
                    for (size_t i = 0; i < sl; i++) core_push_str(out, s + i, 1);
                } else {
                    size_t i = 0, start = 0;
                    while (i + pl <= sl) {
                        if (memcmp(s + i, p, pl) == 0) {
                            core_push_str(out, s + start, i - start);
                            i += pl; start = i;
                        } else i++;
                    }
                    core_push_str(out, s + start, sl - start);
                }
            }
            return out;
        }
        if (strcmp(m, "strip") == 0 && n_args == 0) {
            size_t a = 0, b = sl;
            while (a < b && isspace((unsigned char)s[a])) a++;
            while (b > a && isspace((unsigned char)s[b - 1])) b--;
            return make_string(s + a, b - a);
        }
        if (strcmp(m, "replace") == 0 && n_args == 2) {
            SxlValue a1 = args[0], b1 = args[1];
            if (a1.kind != VAL_STRING || b1.kind != VAL_STRING) { sxl_rt_error(loc, "replace args must be strings"); *ok = false; return make_none(); }
            size_t cap = sl + 16; char *buf = malloc(cap); size_t blen = 0;
            const char *p = a1.u.obj->str; size_t pl = a1.u.obj->str_len;
            const char *r = b1.u.obj->str; size_t rl = b1.u.obj->str_len;
            size_t i = 0;
            while (i < sl) {
                if (pl > 0 && i + pl <= sl && memcmp(s + i, p, pl) == 0) {
                    if (blen + rl + 1 >= cap) { cap = cap * 2 + rl; buf = realloc(buf, cap); }
                    memcpy(buf + blen, r, rl); blen += rl; i += pl;
                } else {
                    if (blen + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
                    buf[blen++] = s[i++];
                }
            }
            SxlValue out = make_string(buf, blen);
            free(buf);
            return out;
        }
        if (strcmp(m, "contains") == 0 && n_args == 1) {
            SxlValue a1 = args[0];
            if (a1.kind != VAL_STRING) { sxl_rt_error(loc, "contains expects a string"); *ok = false; return make_none(); }
            bool res = strstr(s, a1.u.obj->str) != NULL;
            return make_bool(res);
        }
        if (strcmp(m, "find") == 0 && n_args == 1) {
            SxlValue a1 = args[0];
            if (a1.kind != VAL_STRING) { sxl_rt_error(loc, "find expects a string"); *ok = false; return make_none(); }
            const char *hit = strstr(s, a1.u.obj->str);
            return make_int(hit ? (sxl_i64)(hit - s) : -1);
        }
        if (strcmp(m, "startswith") == 0 && n_args == 1) {
            SxlValue a1 = args[0];
            if (a1.kind != VAL_STRING) { sxl_rt_error(loc, "startswith expects a string"); *ok = false; return make_none(); }
            size_t pl = a1.u.obj->str_len;
            return make_bool(sl >= pl && memcmp(s, a1.u.obj->str, pl) == 0);
        }
        if (strcmp(m, "endswith") == 0 && n_args == 1) {
            SxlValue a1 = args[0];
            if (a1.kind != VAL_STRING) { sxl_rt_error(loc, "endswith expects a string"); *ok = false; return make_none(); }
            size_t pl = a1.u.obj->str_len;
            return make_bool(sl >= pl && memcmp(s + sl - pl, a1.u.obj->str, pl) == 0);
        }
        if (strcmp(m, "join") == 0 && n_args == 1) {
            SxlValue lst = args[0];
            if (lst.kind != VAL_LIST && lst.kind != VAL_TUPLE) { sxl_rt_error(loc, "string.join expects a list"); *ok = false; return make_none(); }
            size_t cap = 16, len = 0; char *buf = malloc(cap);
            for (size_t i = 0; i < lst.u.obj->list_count; i++) {
                if (i) {
                    if (len + obj.u.obj->str_len + 1 >= cap) { while (len + obj.u.obj->str_len + 1 >= cap) cap *= 2; buf = realloc(buf, cap); }
                    memcpy(buf + len, obj.u.obj->str, obj.u.obj->str_len); len += obj.u.obj->str_len;
                }
                SxlValue v = lst.u.obj->list[i];
                char *s2 = NULL; size_t l2 = 0, c2 = 0;
                sxl_value_str(v, &s2, &l2, &c2, false);
                if (len + l2 + 1 >= cap) { while (len + l2 + 1 >= cap) cap *= 2; buf = realloc(buf, cap); }
                memcpy(buf + len, s2, l2); len += l2;
                free(s2);
            }
            SxlValue out = make_string(buf, len);
            free(buf);
            return out;
        }
    }
    /* ---- v1.14.0: the remaining string methods, exact mirrors of the
     * evaluator's implementations (args are pre-evaluated values here) ---- */
    if (obj.kind == VAL_STRING) {
        const char *s = obj.u.obj->str; size_t sl = obj.u.obj->str_len;
        if (strcmp(m, "rfind") == 0 && n_args >= 1) {
            sxl_i64 result = -1;
            if (args[0].kind == VAL_STRING && args[0].u.obj->str_len <= sl) {
                if (args[0].u.obj->str_len == 0) result = (sxl_i64)sl;
                else {
                    for (sxl_i64 i = (sxl_i64)sl - (sxl_i64)args[0].u.obj->str_len; i >= 0; i--)
                        if (memcmp(s + i, args[0].u.obj->str, args[0].u.obj->str_len) == 0) { result = i; break; }
                }
            }
            return make_int(result);
        }
        if (strcmp(m, "count") == 0 && n_args == 1) {
            sxl_i64 cnt = 0;
            if (args[0].kind == VAL_STRING && args[0].u.obj->str_len <= sl) {
                if (args[0].u.obj->str_len == 0) cnt = (sxl_i64)sl + 1;
                else {
                    size_t i = 0;
                    while (i + args[0].u.obj->str_len <= sl) {
                        if (memcmp(s + i, args[0].u.obj->str, args[0].u.obj->str_len) == 0) { cnt++; i += args[0].u.obj->str_len; }
                        else i++;
                    }
                }
            }
            return make_int(cnt);
        }
        if (strcmp(m, "lstrip") == 0 && n_args == 0) {
            size_t a = 0, b = sl;
            while (a < b && isspace((unsigned char)s[a])) a++;
            return make_string(s + a, b - a);
        }
        if (strcmp(m, "rstrip") == 0 && n_args == 0) {
            size_t a = 0, b = sl;
            while (b > a && isspace((unsigned char)s[b-1])) b--;
            return make_string(s + a, b - a);
        }
        if (strcmp(m, "starts_with") == 0 && n_args == 1) {
            bool yes = false;
            if (args[0].kind == VAL_STRING && args[0].u.obj->str_len <= sl)
                yes = memcmp(s, args[0].u.obj->str, args[0].u.obj->str_len) == 0;
            return make_bool(yes);
        }
        if (strcmp(m, "ends_with") == 0 && n_args == 1) {
            bool yes = false;
            if (args[0].kind == VAL_STRING && args[0].u.obj->str_len <= sl)
                yes = memcmp(s + sl - args[0].u.obj->str_len, args[0].u.obj->str, args[0].u.obj->str_len) == 0;
            return make_bool(yes);
        }
        if (strcmp(m, "title") == 0 && n_args == 0) {
            char *buf = malloc(sl + 1);
            bool word_start = true;
            for (size_t i = 0; i < sl; i++) {
                unsigned char c = (unsigned char)s[i];
                if (isalnum(c)) { buf[i] = word_start ? toupper(c) : tolower(c); word_start = false; }
                else { buf[i] = (char)c; word_start = true; }
            }
            buf[sl] = 0;
            SxlValue out = make_string(buf, sl);
            free(buf);
            return out;
        }
        if (strcmp(m, "capitalize") == 0 && n_args == 0) {
            char *buf = malloc(sl + 1);
            for (size_t i = 0; i < sl; i++) buf[i] = (char)tolower((unsigned char)s[i]);
            if (sl > 0) buf[0] = (char)toupper((unsigned char)buf[0]);
            buf[sl] = 0;
            SxlValue out = make_string(buf, sl);
            free(buf);
            return out;
        }
        if (strcmp(m, "isdigit") == 0 && n_args == 0) {
            bool all = sl > 0;
            for (size_t i = 0; i < sl && all; i++) if (!isdigit((unsigned char)s[i])) all = false;
            return make_bool(all);
        }
        if (strcmp(m, "isalpha") == 0 && n_args == 0) {
            bool all = sl > 0;
            for (size_t i = 0; i < sl && all; i++) if (!isalpha((unsigned char)s[i])) all = false;
            return make_bool(all);
        }
        if (strcmp(m, "isalnum") == 0 && n_args == 0) {
            bool all = sl > 0;
            for (size_t i = 0; i < sl && all; i++) if (!isalnum((unsigned char)s[i])) all = false;
            return make_bool(all);
        }
        if (strcmp(m, "isspace") == 0 && n_args == 0) {
            bool all = sl > 0;
            for (size_t i = 0; i < sl && all; i++) if (!isspace((unsigned char)s[i])) all = false;
            return make_bool(all);
        }
        if (strcmp(m, "splitlines") == 0 && n_args == 0) {
            SxlValue out = make_list();
            size_t start = 0;
            for (size_t i = 0; i < sl; i++) {
                if (s[i] == 10) {   /* \n */
                    size_t end = i;
                    if (end > start && s[end-1] == 13) end--;   /* \r */
                    list_push(out, make_string(s + start, end - start));
                    start = i + 1;
                }
            }
            if (start < sl) list_push(out, make_string(s + start, sl - start));
            return out;
        }
        if (strcmp(m, "center") == 0 && n_args == 1) {
            if (args[0].kind != VAL_INT) { sxl_rt_error(loc, "string.center expects an int width"); *ok = false; return make_none(); }
            sxl_i64 width = args[0].u.i;
            if ((sxl_i64)sl >= width) return make_string(s, sl);
            sxl_i64 left = (width - (sxl_i64)sl) / 2;
            sxl_i64 right = width - (sxl_i64)sl - left;
            char *buf = malloc((size_t)width + 1);
            size_t k = 0;
            for (sxl_i64 i = 0; i < left; i++) buf[k++] = ' ';
            memcpy(buf + k, s, sl); k += sl;
            for (sxl_i64 i = 0; i < right; i++) buf[k++] = ' ';
            SxlValue out = make_string(buf, k);
            free(buf);
            return out;
        }
        if (strcmp(m, "zfill") == 0 && n_args == 1) {
            if (args[0].kind != VAL_INT) { sxl_rt_error(loc, "string.zfill expects an int width"); *ok = false; return make_none(); }
            sxl_i64 width = args[0].u.i;
            bool has_sign = (sl > 0 && (s[0] == '+' || s[0] == '-'));
            if ((sxl_i64)sl >= width) return make_string(s, sl);
            char *buf = malloc((size_t)width + 1);
            size_t k = 0;
            if (has_sign) buf[k++] = s[0];
            while (k < (size_t)width - (sl - (has_sign ? 1 : 0))) buf[k++] = '0';
            memcpy(buf + k, s + (has_sign ? 1 : 0), sl - (has_sign ? 1 : 0));
            k += sl - (has_sign ? 1 : 0);
            SxlValue out = make_string(buf, k);
            free(buf);
            return out;
        }
        if (strcmp(m, "repeat") == 0 && n_args == 1) {
            if (args[0].kind != VAL_INT) { sxl_rt_error(loc, "string.repeat expects int"); *ok = false; return make_none(); }
            sxl_i64 n = args[0].u.i < 0 ? 0 : args[0].u.i;
            size_t total = sl * (size_t)n;
            char *buf = malloc(total + 1);
            for (sxl_i64 i = 0; i < n; i++) memcpy(buf + i * sl, s, sl);
            buf[total] = 0;
            SxlValue out = make_string(buf, total);
            free(buf);
            return out;
        }
        if (strcmp(m, "format") == 0) {
            /* Exact evaluator format: {} auto-positional, {N} positional,
             * {name} not supported. Missing braces pass through. */
            size_t cap = 16, len = 0; char *buf = malloc(cap);
            size_t i = 0;
            int auto_idx = 0;
            while (i < sl) {
                if (s[i] == 123 && i + 1 < sl && s[i+1] == 125) {   /* { } */
                    if (auto_idx < n_args) {
                        char *s2 = NULL; size_t l2 = 0, c2 = 0;
                        sxl_value_str(args[auto_idx], &s2, &l2, &c2, false);
                        if (len + l2 + 1 >= cap) { while (len + l2 + 1 >= cap) cap *= 2; buf = realloc(buf, cap); }
                        memcpy(buf + len, s2, l2); len += l2;
                        free(s2);
                    }
                    auto_idx++;
                    i += 2;
                    continue;
                }
                if (s[i] == 123) {
                    size_t j = i + 1;
                    while (j < sl && s[j] != 125) j++;
                    if (j < sl) {
                        char spec[32]; size_t sp = j - i - 1;
                        if (sp >= sizeof(spec)) sp = sizeof(spec)-1;
                        memcpy(spec, s + i + 1, sp); spec[sp] = 0;
                        char *end; long idx = strtol(spec, &end, 10);
                        if (*end == 0 && idx >= 0 && idx < n_args) {
                            char *s2 = NULL; size_t l2 = 0, c2 = 0;
                            sxl_value_str(args[idx], &s2, &l2, &c2, false);
                            if (len + l2 + 1 >= cap) { while (len + l2 + 1 >= cap) cap *= 2; buf = realloc(buf, cap); }
                            memcpy(buf + len, s2, l2); len += l2;
                            free(s2);
                        }
                        i = j + 1;
                        continue;
                    }
                }
                if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
                buf[len++] = s[i++];
            }
            SxlValue out = make_string(buf, len);
            free(buf);
            return out;
        }
    }
    /* ---- list methods ---- */
    if (obj.kind == VAL_LIST || obj.kind == VAL_TUPLE) {
        if (strcmp(m, "len") == 0 && n_args == 0) return make_int((sxl_i64)obj.u.obj->list_count);
        if (obj.kind == VAL_LIST && strcmp(m, "pop") == 0 && n_args == 0) {
            if (obj.u.obj->list_count == 0) { sxl_rt_error(loc, "pop from empty list"); *ok = false; return make_none(); }
            return obj.u.obj->list[--obj.u.obj->list_count];
        }
        if (obj.kind == VAL_LIST && strcmp(m, "extend") == 0 && n_args == 1) {
            SxlValue other = args[0];
            if (other.kind != VAL_LIST && other.kind != VAL_TUPLE) { sxl_rt_error(loc, "extend expects a list"); *ok = false; return make_none(); }
            for (size_t i = 0; i < other.u.obj->list_count; i++) list_push(obj, other.u.obj->list[i]);
            return make_none();
        }
        if (strcmp(m, "index") == 0 && n_args == 1) {
            /* v1.14.0: exact evaluator message */
            for (size_t i = 0; i < obj.u.obj->list_count; i++)
                if (sxl_rt_equals(obj.u.obj->list[i], args[0])) return make_int((sxl_i64)i);
            sxl_rt_error(loc, "list.index: value not in list"); *ok = false; return make_none();
        }
        /* v1.14.0: sort/copy/insert/remove - exact mirrors of the
         * evaluator's list-method semantics */
        if (obj.kind == VAL_LIST && strcmp(m, "sort") == 0 && n_args == 0) {
            flat_kill(obj.u.obj);       /* reorder rewrite - mirror dies */
            for (size_t i = 1; i < obj.u.obj->list_count; i++) {
                SxlValue cur = obj.u.obj->list[i];
                sxl_i64 j = (sxl_i64)i - 1;
                while (j >= 0) {
                    bool cok = true;
                    int c = value_cmp(cur, obj.u.obj->list[j], &cok);
                    if (!cok) { *ok = false; return make_none(); }
                    if (c < 0) { obj.u.obj->list[j+1] = obj.u.obj->list[j]; j--; }
                    else break;
                }
                obj.u.obj->list[j+1] = cur;
            }
            return make_none();
        }
        if (obj.kind == VAL_LIST && strcmp(m, "copy") == 0 && n_args == 0) {
            SxlValue out = make_list();
            for (size_t i = 0; i < obj.u.obj->list_count; i++) list_push(out, obj.u.obj->list[i]);
            return out;
        }
        if (obj.kind == VAL_LIST && strcmp(m, "insert") == 0 && n_args == 2) {
            if (args[0].kind != VAL_INT) { sxl_rt_error(loc, "list.insert index must be int"); *ok = false; return make_none(); }
            sxl_i64 idx = args[0].u.i;
            if (idx < 0) idx += (sxl_i64)obj.u.obj->list_count;
            if (idx < 0) idx = 0;
            if (idx > (sxl_i64)obj.u.obj->list_count) idx = (sxl_i64)obj.u.obj->list_count;
            size_t pos = (size_t)idx;
            if (obj.u.obj->list_count >= obj.u.obj->list_cap) {
                obj.u.obj->list_cap = obj.u.obj->list_cap ? obj.u.obj->list_cap * 2 : 8;
                obj_grow_list(obj.u.obj, obj.u.obj->list_cap);
            }
            memmove(obj.u.obj->list + pos + 1, obj.u.obj->list + pos,
                    (obj.u.obj->list_count - pos) * sizeof(SxlValue));
            obj.u.obj->list[pos] = value_retain(args[1]);
            obj.u.obj->list_count++;
            return make_none();
        }
        if (obj.kind == VAL_LIST && strcmp(m, "remove") == 0 && n_args == 1) {
            for (size_t i = 0; i < obj.u.obj->list_count; i++) {
                if (sxl_rt_equals(obj.u.obj->list[i], args[0])) {
                    value_release(obj.u.obj->list[i]);
                    memmove(obj.u.obj->list + i, obj.u.obj->list + i + 1,
                            (obj.u.obj->list_count - i - 1) * sizeof(SxlValue));
                    obj.u.obj->list_count--;
                    return make_none();
                }
            }
            sxl_rt_error(loc, "list.remove: value not in list"); *ok = false; return make_none();
        }
        if (strcmp(m, "count") == 0 && n_args == 1) {
            sxl_i64 c = 0;
            for (size_t i = 0; i < obj.u.obj->list_count; i++)
                if (sxl_rt_equals(obj.u.obj->list[i], args[0])) c++;
            return make_int(c);
        }
        if (strcmp(m, "contains") == 0 && n_args == 1) {
            for (size_t i = 0; i < obj.u.obj->list_count; i++)
                if (sxl_rt_equals(obj.u.obj->list[i], args[0])) return make_bool(true);
            return make_bool(false);
        }
        if (obj.kind == VAL_LIST && strcmp(m, "reverse") == 0 && n_args == 0) {
            for (size_t i = 0, j = obj.u.obj->list_count; i + 1 < j; i++, j--) {
                SxlValue t = obj.u.obj->list[i];
                obj.u.obj->list[i] = obj.u.obj->list[j - 1];
                obj.u.obj->list[j - 1] = t;
            }
            return make_none();
        }
    }
    /* ---- dict methods ----
     * v1.14.0 fix: dicts store keys[]/vals[] as separate arrays
     * (SxlObject.keys / .vals, counted by key_count / val_count); the
     * v1.13.0 draft read list[] pairs and would have returned garbage. */
    if (obj.kind == VAL_DICT) {
        if (strcmp(m, "keys") == 0 && n_args == 0) {
            SxlValue out = make_list();
            for (size_t i = 0; i < obj.u.obj->key_count; i++) list_push(out, obj.u.obj->keys[i]);
            return out;
        }
        if (strcmp(m, "values") == 0 && n_args == 0) {
            SxlValue out = make_list();
            for (size_t i = 0; i < obj.u.obj->val_count; i++) list_push(out, obj.u.obj->vals[i]);
            return out;
        }
        if (strcmp(m, "update") == 0 && n_args == 1 && args[0].kind == VAL_DICT) {
            /* v1.14.0: exact evaluator semantics - copy pairs in order */
            for (size_t i = 0; i < args[0].u.obj->key_count; i++)
                dict_set(obj, args[0].u.obj->keys[i], args[0].u.obj->vals[i]);
            return make_none();
        }
        if (strcmp(m, "pop") == 0 && (n_args == 1 || n_args == 2) && args[0].kind == VAL_STRING) {
            /* v1.14.0: exact evaluator pop - rebuild without the key */
            const char *kstr = args[0].u.obj->str; size_t kstrlen = args[0].u.obj->str_len;
            bool had = false;
            SxlValue prev = make_none();
            SxlValue newd = make_dict();
            for (size_t i = 0; i < obj.u.obj->key_count; i++) {
                bool match = (obj.u.obj->keys[i].kind == VAL_STRING &&
                              obj.u.obj->keys[i].u.obj->str_len == kstrlen &&
                              memcmp(obj.u.obj->keys[i].u.obj->str, kstr, kstrlen) == 0);
                if (!match) dict_set(newd, obj.u.obj->keys[i], obj.u.obj->vals[i]);
                else { had = true; prev = obj.u.obj->vals[i]; }
            }
            if (!had) {
                if (n_args == 2) return args[1];
                sxl_rt_error(loc, "dict.pop: key not found"); *ok = false; return make_none();
            }
            obj_evacuate(obj.u.obj);
            obj_evacuate(newd.u.obj);
            for (size_t i = 0; i < obj.u.obj->key_count; i++) value_release(obj.u.obj->keys[i]);
            for (size_t i = 0; i < obj.u.obj->val_count; i++) value_release(obj.u.obj->vals[i]);
            free(obj.u.obj->keys); free(obj.u.obj->vals);
            obj.u.obj->keys = newd.u.obj->keys; obj.u.obj->key_count = newd.u.obj->key_count; obj.u.obj->key_cap = newd.u.obj->key_cap;
            obj.u.obj->vals = newd.u.obj->vals; obj.u.obj->val_count = newd.u.obj->val_count; obj.u.obj->val_cap = newd.u.obj->val_cap;
            newd.u.obj->keys = NULL; newd.u.obj->vals = NULL;
            newd.u.obj->key_count = newd.u.obj->val_count = 0;
            dict_index_free(obj.u.obj); dict_index_free(newd.u.obj);
            return prev;
        }
        if (strcmp(m, "items") == 0 && n_args == 0) {
            /* v1.14.0: exact evaluator semantics - list of (key, value)
             * tuples in insertion order */
            SxlValue out = make_list();
            for (size_t i = 0; i < obj.u.obj->key_count; i++) {
                SxlValue pair = make_list();
                pair.kind = VAL_TUPLE;
                list_push(pair, obj.u.obj->keys[i]);
                list_push(pair, obj.u.obj->vals[i]);
                list_push(out, pair);
            }
            return out;
        }
        if (strcmp(m, "get") == 0 && (n_args == 1 || n_args == 2)) {
            SxlValue out;
            if (dict_get(obj, args[0], &out)) return out;
            if (n_args == 2) return args[1];
            return make_none();
        }
        if (strcmp(m, "clear") == 0 && n_args == 0) {
            for (size_t i = 0; i < obj.u.obj->key_count; i++) {
                value_release(obj.u.obj->keys[i]);
                value_release(obj.u.obj->vals[i]);
            }
            obj.u.obj->key_count = obj.u.obj->val_count = 0;
            dict_index_free(obj.u.obj);
            return make_none();
        }
    }
    /* ---- v1.15.0 Phase B2: set methods through the VM/JIT bridge ----
     * The tree-walker's set dispatch (above) covered add/remove/discard/
     * clear/copy/contains/union/intersection/difference/
     * symmetric_difference/issubset/issuperset, but sxl_rt_core_method -
     * the only method table the IR (VM/JIT/AOT) path uses - was missing
     * every one of them, so `s.add(v)` raised "unsupported method 'add'"
     * even though plain `for x in s:` iteration worked. Exact mirrors of
     * the evaluator's implementations (insertion-ordered element storage,
     * same error messages). obj is borrowed here, like every other branch. */
    if (obj.kind == VAL_SET) {
        if (strcmp(m, "add") == 0 && n_args == 1) {
            set_add(obj, args[0]);
            return make_none();
        }
        if ((strcmp(m, "remove") == 0 || strcmp(m, "discard") == 0) && n_args == 1) {
            bool found = false;
            for (size_t i = 0; i < obj.u.obj->list_count; i++) {
                bool eq;
                if (value_equals(obj.u.obj->list[i], args[0], &eq) && eq) {
                    value_release(obj.u.obj->list[i]);
                    memmove(obj.u.obj->list + i, obj.u.obj->list + i + 1,
                            (obj.u.obj->list_count - i - 1) * sizeof(SxlValue));
                    obj.u.obj->list_count--;
                    found = true;
                    break;
                }
            }
            if (!found && strcmp(m, "remove") == 0) {
                sxl_rt_error(loc, "set.remove: element not in set");
                *ok = false; return make_none();
            }
            return make_none();
        }
        if (strcmp(m, "clear") == 0 && n_args == 0) {
            for (size_t i = 0; i < obj.u.obj->list_count; i++)
                value_release(obj.u.obj->list[i]);
            obj.u.obj->list_count = 0;
            return make_none();
        }
        if (strcmp(m, "copy") == 0 && n_args == 0) {
            SxlValue out = make_set();
            for (size_t i = 0; i < obj.u.obj->list_count; i++)
                set_add(out, obj.u.obj->list[i]);
            return out;
        }
        if (strcmp(m, "contains") == 0 && n_args == 1) {
            return make_bool(set_contains(obj, args[0]));
        }
        if (strcmp(m, "union") == 0 && n_args == 1) {
            SxlValue other = args[0];
            if (other.kind != VAL_SET && other.kind != VAL_LIST && other.kind != VAL_TUPLE) {
                sxl_rt_error(loc, "set.union expects a set or list");
                *ok = false; return make_none();
            }
            SxlValue out = make_set();
            for (size_t i = 0; i < obj.u.obj->list_count; i++) set_add(out, obj.u.obj->list[i]);
            for (size_t i = 0; i < other.u.obj->list_count; i++) set_add(out, other.u.obj->list[i]);
            return out;
        }
        if ((strcmp(m, "intersection") == 0 || strcmp(m, "difference") == 0) && n_args == 1) {
            SxlValue other = args[0];
            bool inter = (strcmp(m, "intersection") == 0);
            SxlValue out = make_set();
            for (size_t i = 0; i < obj.u.obj->list_count; i++) {
                SxlValue el = obj.u.obj->list[i];
                bool in_other = false;
                if (other.kind == VAL_SET) in_other = set_contains(other, el);
                else if (other.kind == VAL_LIST || other.kind == VAL_TUPLE) {
                    for (size_t j = 0; j < other.u.obj->list_count; j++) {
                        bool eq; if (value_equals(el, other.u.obj->list[j], &eq) && eq) { in_other = true; break; }
                    }
                }
                if (in_other == inter) set_add(out, el);
            }
            return out;
        }
        if (strcmp(m, "symmetric_difference") == 0 && n_args == 1) {
            SxlValue other = args[0];
            if (other.kind != VAL_SET) {
                sxl_rt_error(loc, "set.symmetric_difference expects a set");
                *ok = false; return make_none();
            }
            SxlValue out = make_set();
            for (size_t i = 0; i < obj.u.obj->list_count; i++)
                if (!set_contains(other, obj.u.obj->list[i])) set_add(out, obj.u.obj->list[i]);
            for (size_t i = 0; i < other.u.obj->list_count; i++)
                if (!set_contains(obj, other.u.obj->list[i])) set_add(out, other.u.obj->list[i]);
            return out;
        }
        if ((strcmp(m, "issubset") == 0 || strcmp(m, "issuperset") == 0) && n_args == 1) {
            SxlValue other = args[0];
            if (other.kind != VAL_SET) {
                sxl_rt_error(loc, "set.%s expects a set", m);
                *ok = false; return make_none();
            }
            bool result = true;
            if (strcmp(m, "issubset") == 0) {
                for (size_t i = 0; i < obj.u.obj->list_count && result; i++)
                    if (!set_contains(other, obj.u.obj->list[i])) result = false;
            } else {
                for (size_t i = 0; i < other.u.obj->list_count && result; i++)
                    if (!set_contains(obj, other.u.obj->list[i])) result = false;
            }
            return make_bool(result);
        }
    }
    /* v1.28.0: threading objects */
    if (obj.kind == VAL_THREAD || obj.kind == VAL_LOCK) {
        return sxl_conc_core_method(obj, m, args, n_args, loc, ok);
    }
    sxl_rt_error(loc, "unsupported method '%s'", m);
    *ok = false;
    return make_none();
}

/* Dynamic call with pre-evaluated positional arguments: builtins, user
 * functions, class instantiation, bound methods. This is the VM's fallback
 * for anything it cannot lower - semantics mirror the tree-walker. */
SxlValue sxl_rt_call_value(SxlScope *globals, SxlValue fn,
                           SxlValue *args, int n_args, SxlLoc loc, bool *ok) {
    *ok = true;
    if (fn.kind == VAL_BUILTIN) {
        static SxlEnv *benv;
        if (!benv) {
            benv = env_new(g_rt_globals);
            benv->locals = g_rt_globals;
        }
        bool bok = true;
        SxlValue r = fn.u.obj->builtin(benv, args, n_args, NULL, 0, &bok);
        if (!bok) *ok = false;
        return r;
    }
    if (fn.kind == VAL_FUNC) {
        /* v1.28.0: async def callee -> coroutine object (shared VM fallback
         * path; async functions never lower to IR so they always land here
         * when called dynamically) */
        if (fn.u.obj->func_node && fn.u.obj->func_node->u.func.is_async) {
            return sxl_conc_coro_from_call(fn, make_none(), false, args, n_args,
                                           NULL, 0, NULL, globals, loc, ok);
        }
        /* v1.31.0: enforce declared generic annotations on this fallback
         * path too (env = NULL; enum-tag annotations degrade to unchecked) */
        if (fn.u.obj->func_node && fn.u.obj->func_node->u.func.type_param_count > 0) {
            bool gok;
            sxl_generics_check(fn.u.obj->func_node, args, n_args, NULL, loc, &gok);
            if (!gok) { *ok = false; return make_none(); }
        }
        /* v1.14.0: closure with hidden capture params - MAKE_FUNC objects
         * carry func_node == NULL, so this must run before any func_node
         * dereference. Cells come from the object's closure scope. */
        if (fn.u.obj->ir_func && ((IrFunc *)fn.u.obj->ir_func)->n_caps > 0) {
            return sxl_rt_call_ir_captures(globals, fn, args, n_args, loc, ok);
        }
        /* IR-compiled callee: run it on the VM (default args re-routed
         * through the tree-walker below). */
        if (fn.u.obj->ir_func) {
            AstNode *fnode2 = fn.u.obj->func_node;
            if (!fnode2) {
                /* v1.14.0: MAKE_FUNC object without captures (its unbound
                 * reads resolved to globals) - a pure register call; the
                 * AST path is impossible without a func_node. */
                IrFunc *ir0 = (IrFunc *)fn.u.obj->ir_func;
                if (n_args == ir0->n_params) {
                    SxlValue vr = sxl_vm_call(ir0, args, n_args, globals, loc, ok);
                    if (!sxl_deopt_requested()) return vr;
                    sxl_deopt_clear();
                    *ok = true;
                } else {
                set_error(loc, "function called with wrong argument count");
                *ok = false;
                return make_none();
                }
            }
            bool has_defaults = false;
            for (size_t i = 0; i < fnode2->u.func.param_count; i++)
                if (fnode2->u.func.defaults[i]) has_defaults = true;
            if (!has_defaults && n_args == (int)fnode2->u.func.param_count) {
                SxlValue vr = sxl_vm_call(fn.u.obj->ir_func, args, n_args, globals, loc, ok);
                if (!sxl_deopt_requested()) return vr;
                sxl_deopt_clear();
                *ok = true;
            }
            /* v1.14.0: fewer args than params with literal defaults - the
             * VM fills them (exact evaluator callenv semantics) */
            if (has_defaults && n_args <= (int)fnode2->u.func.param_count &&
                ((IrFunc *)fn.u.obj->ir_func)->param_has_default) {
                return sxl_vm_call(fn.u.obj->ir_func, args, n_args, globals, loc, ok);
            }
        }
        AstNode *fnode = fn.u.obj->func_node;
        SxlEnv *callenv = env_new(globals);
        callenv->locals = scope_new(fn.u.obj->closure ? fn.u.obj->closure->locals : NULL);
        /* v1.41.0: inject __class__ like the evaluator's bound/ctor paths
         * so super() resolves inside methods called through the VM/JIT
         * fallback (imported-module classes hit this constantly) */
        if (fn.u.obj->cls && fn.u.obj->cls[0].kind == VAL_CLASS)
            scope_set(callenv->locals, "__class__", value_retain(fn.u.obj->cls[0]));
        for (size_t i = 0; i < fnode->u.func.param_count; i++) {
            const char *pname = fnode->u.func.params[i];
            if ((int)i < n_args) {
                scope_set(callenv->locals, pname, args[i]);
            } else if (fnode->u.func.defaults[i]) {
                bool defok;
                SxlValue dv = eval_node(fnode->u.func.defaults[i],
                                        fn.u.obj->closure ? fn.u.obj->closure : callenv, &defok);
                if (!defok) *ok = false;
                scope_set(callenv->locals, pname, dv);
                value_release(dv);
            } else {
                sxl_rt_error(loc, "Missing argument '%s' to function", pname);
                *ok = false;
                env_free(callenv);
                return make_none();
            }
        }
        if (*ok) {
            bool bkok;
            sxl_rt_arena_enter();
            Flow fl = eval_block(fnode->u.func.body, callenv, &bkok);
            sxl_rt_arena_leave();
            if (!bkok) *ok = false;
            SxlValue result;
            if (fl.kind == FLOW_RETURN) {
                result = value_retain(fl.value);
            } else {
                result = make_none();
            }
            env_free(callenv);
            return result;
        }
        env_free(callenv);
        return make_none();
    }
    if (fn.kind == VAL_CLASS) {
        /* instantiation (positional args into __init__) */
        SxlObject *o = obj_new(VAL_INSTANCE);
        o->cls = malloc(sizeof(SxlValue));
        o->cls[0] = value_retain(fn);
        o->attrs = env_new(globals);
        o->attrs->locals = scope_new(NULL);
        SxlValue inst = {0};
        inst.kind = VAL_INSTANCE;
        inst.u.obj = o;
        SxlValue init;
        /* v1.29.0: enum constructor - positional field binding, no __init__ */
        SxlValue efv;
        if (scope_get(fn.u.obj->class_env->locals, "__enum_fields__", &efv)) {
            size_t nfields = efv.u.obj->list_count;
            if (n_args != (int)nfields) {
                SxlValue tagv;
                scope_get(fn.u.obj->class_env->locals, "__enum_tag__", &tagv);
                sxl_rt_error(loc, "enum constructor '%s' expects %zu argument(s), got %d",
                             tagv.u.obj->str, nfields, n_args);
                *ok = false;
                return inst;
            }
            for (size_t i = 0; i < nfields; i++) {
                scope_set(o->attrs->locals, efv.u.obj->list[i].u.obj->str, args[i]);
            }
            return inst;
        }
        if (scope_get(fn.u.obj->class_env->locals, "__init__", &init)) {
            /* v1.41.0: scope_get returns a BORROWED value - the trailing
             * value_release used to over-release it, so the second
             * instantiation of a class could read freed memory (ASan:
             * heap-use-after-free in the __init__ recursion). Retain to
             * balance the release below. */
            init = value_retain(init);
            /* v1.14.0: IR-compiled __init__ runs on the VM with self as
             * param 0 (identical binding to the tree-walker's callenv) */
            if (init.kind == VAL_FUNC && init.u.obj->ir_func) {
                IrFunc *ir_init = (IrFunc *)init.u.obj->ir_func;
                int n_tot = n_args + 1;
                SxlValue *ext = (SxlValue *)malloc((size_t)n_tot * sizeof(SxlValue));
                ext[0] = inst;
                for (int i = 0; i < n_args; i++) ext[i + 1] = args[i];
                bool iok = true;
                sxl_vm_call(ir_init, ext, n_tot, globals, loc, &iok);
                free(ext);
                if (!iok) *ok = false;
                return inst;
            }
            if (init.kind == VAL_FUNC) {
                bool iok = true;
                SxlValue self_arg[64];
                int na = n_args < 63 ? n_args : 63;
                self_arg[0] = inst;
                for (int i = 0; i < na; i++) self_arg[i + 1] = args[i];
                SxlValue r = sxl_rt_call_value(globals, init, self_arg, na + 1, loc, &iok);
                value_release(r);
                if (!iok) *ok = false;
            }
            value_release(init);
        }
        return inst;
    }
    if (fn.kind == VAL_BOUND) {
        /* method value: receiver + function */
        SxlValue merged[64];
        int na = n_args < 63 ? n_args : 63;
        merged[0] = fn.u.obj->receiver;
        for (int i = 0; i < na; i++) merged[i + 1] = args[i];
        return sxl_rt_call_value(globals, fn.u.obj->method, merged, na + 1, loc, ok);
    }
    sxl_rt_error(loc, "Value is not callable");
    *ok = false;
    return make_none();
}

SxlBuiltinFn sxl_rt_builtin_lookup(const char *name) {
    SxlValue v;
    if (!g_rt_globals) return NULL;
    if (!scope_get(g_rt_globals, name, &v)) return NULL;
    if (v.kind != VAL_BUILTIN) return NULL;
    return v.u.obj->builtin;
}


/* ---- v1.12.0 AOT boot support ----
 * The boot loader (compiler/core/aot_boot.c) needs the same runtime
 * setup the tree-walking evaluator gives a program: a globals scope with
 * the builtins registered, plus access to the pending runtime error. */
SxlScope *sxl_rt_globals_init(void) {
    SxlScope *globals = scope_new(NULL);
    register_builtins(globals);
    g_rt_globals = globals;
    return globals;
}

/* ---------- v1.31.0: filesystem module imports (SXP foundation) ----------
 *
 * After the builtin module table misses, `import X` resolves from the
 * filesystem, walking up from the cwd like node_modules:
 *   ./sxl_modules/X.sx
 *   ./sxl_modules/X/__init__.sx
 * Imported modules evaluate in their own globals (builtins registered,
 * __name__ = module name) and are cached per process run. */

typedef struct FsModuleCache {
    char *name;
    SxlValue module;        /* owned */
    SxlParseResult pr;      /* owns the AST arena the module's functions
                             * point into - must outlive them */
    struct FsModuleCache *next;
} FsModuleCache;
static FsModuleCache *g_fs_modules = NULL;

static char *fs_read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = 0;
    if (len) *len = rd;
    return buf;
}

static bool fs_module_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static SxlValue fs_import_module(const char *name, SxlEnv *env, bool *ok) {
    *ok = true;
    /* cached? */
    for (FsModuleCache *c = g_fs_modules; c; c = c->next)
        if (strcmp(c->name, name) == 0) return value_retain(c->module);

    /* resolve the file by walking up from the cwd */
    char path[1024];
    char cwd[900];
    if (!getcwd(cwd, sizeof(cwd))) { *ok = false; return make_none(); }
    const char *p = cwd;
    SxlValue out = make_none();
    bool found = false;
    for (int up = 0; up < 8 && !found; up++) {
        snprintf(path, sizeof(path), "%s/sxl_modules/%s.sx", p, name);
        if (fs_module_exists(path)) { found = true; break; }
        snprintf(path, sizeof(path), "%s/sxl_modules/%s/__init__.sx", p, name);
        if (fs_module_exists(path)) { found = true; break; }
        /* walk one directory up */
        char *slash = strrchr(p, '/');
        if (!slash || slash == p) break;
        *slash = 0;
    }
    if (!found) {
        set_error(g_err.loc, "No module named '%s' (builtin table and sxl_modules)", name);
        *ok = false;
        return make_none();
    }

    size_t len = 0;
    char *src = fs_read_file(path, &len);
    if (!src) { set_error(g_err.loc, "cannot read module file '%s'", path); *ok = false; return make_none(); }

    SxlLexResult lex = sxl_lex(src, path);
    if (lex.error) {
        set_error(g_err.loc, "syntax error in module '%s': %s", name, lex.error);
        sxl_lex_free(&lex);
        *ok = false;
        return make_none();
    }
    SxlParseResult pr = sxl_parse(lex.tokens.items, lex.tokens.count, path);
    sxl_lex_free(&lex);
    free(src);   /* safe now: the parser copied identifier text into its arena */
    if (pr.error.message) {
        set_error(g_err.loc, "parse error in module '%s': %s", name, pr.error.message);
        sxl_parse_free(&pr);
        *ok = false;
        return make_none();
    }

    /* module globals: fresh scope + builtins + __name__ */
    SxlScope *mglobals = scope_new(NULL);
    register_builtins(mglobals);
    scope_set(mglobals, "__name__", make_string_c(name));
    SxlEnv *menv = env_new(mglobals);
    menv->locals = mglobals;

    bool mok = true;
    /* fs-imported modules evaluate purely on the tree-walker: their
     * IrFuncs are built outside the VM's registry lifetime, which the
     * __top__ VM's dynamic calls cannot reach reliably */
    int vm_saved = sxl_vm_enabled;
    sxl_vm_enabled = 0;
    Flow fl = eval_block(pr.program, menv, &mok);
    sxl_vm_enabled = vm_saved;
    (void)fl;
    if (!mok) {
        char *msg = NULL;
        SxlLoc eloc;
        if (sxl_error_take(&eloc, &msg)) {
            set_error(g_err.loc, "error loading module '%s': %s", name, msg ? msg : "?");
            free(msg);
        } else {
            set_error(g_err.loc, "error loading module '%s'", name);
        }
        sxl_parse_free(&pr);
        env_free(menv);
        scope_release(mglobals);
        *ok = false;
        return make_none();
    }
    /* keep BOTH the globals scope and the AST arena alive: the module's
     * function values point into the arena and share the scope chain */
    scope_retain(mglobals);
    env_free(menv);   /* releases its reference; ours keeps the scope alive */
    /* wrap as VAL_MODULE whose module_env owns the globals scope */
    SxlValue v = {0};
    v.kind = VAL_MODULE;
    SxlObject *o = obj_new(VAL_MODULE);
    o->module_env = env_new(NULL);
    o->module_env->locals = mglobals;
    o->module_env->globals = mglobals;
    v.u.obj = o;
    scope_retain(mglobals);   /* module_env owns it now */

    /* cache: the module value AND its parse result (the AST arena the
     * module's function values point into lives as long as they do) */
    FsModuleCache *c = malloc(sizeof(FsModuleCache));
    c->name = strdup(name);
    c->module = value_retain(v);
    c->pr = pr;
    c->next = g_fs_modules;
    g_fs_modules = c;

    return v;
}

bool sxl_error_take(SxlLoc *loc, char **msg) {
    if (!g_err.set) return false;
    if (loc) *loc = g_err.loc;
    if (msg) *msg = g_err.msg;   /* ownership moves to the caller */
    g_err.set = false;
    g_err.msg = NULL;
    return true;
}

/* ================= v1.28.0: concurrency machinery =================
 *
 * Everything below runs only on the evaluator path: async functions bail
 * IR lowering, so the VM and JIT never see them (sync code keeps its full
 * native speed). Threads share the process globals under a GIL that the
 * interpreter holds while running and releases at blocking points, so
 * the evaluator/VM/JIT stay single-threaded-safe (same model as CPython).
 *
 * The arena is force-disabled when threads or coroutines exist: a fiber
 * can suspend inside a scratch-arena scope, which a single process-wide
 * arena cannot represent. */

static void sxl_conc_disable_arena(void) {
    if (sxl_arena_enabled) {
        sxl_arena_enabled = 0;
        fprintf(stderr, "[sxl] note: --arena disabled for this run "
                        "(incompatible with threading/asyncio)\n");
    }
}

/* ---- coro record helpers ---- */

static SxlCoro *coro_rec_new(int native) {
    SxlCoro *c = calloc(1, sizeof(SxlCoro));
    if (!c) return NULL;
    c->status = CORO_READY;
    c->native = native;
    c->bound_self.kind = VAL_NONE;
    c->result.kind = VAL_NONE;
    c->resume_val.kind = VAL_NONE;
    return c;
}

static void coro_waiters_push(SxlCoro *c, SxlCoro *w) {
    if (c->n_waiters == c->waiters_cap) {
        c->waiters_cap = c->waiters_cap ? c->waiters_cap * 2 : 4;
        c->waiters = realloc(c->waiters, sizeof(SxlCoro *) * c->waiters_cap);
    }
    c->waiters[c->n_waiters++] = w;
}

/* free the coro record's contents (not the fiber - see release_object) */
static void coro_rec_free(SxlCoro *c) {
    value_release(c->fn);
    value_release(c->bound_self);
    for (int i = 0; i < c->n_args; i++) value_release(c->args[i]);
    free(c->args);
    for (int i = 0; i < c->n_kw; i++) { free(c->kwnames[i]); value_release(c->kwvals[i]); }
    free(c->kwnames); free(c->kwvals);
    if (c->globals) scope_release(c->globals);
    value_release(c->result);
    value_release(c->resume_val);
    free(c->error_msg);
    free(c->resume_err);
    if (c->children) {
        for (int i = 0; i < c->n_children; i++) value_release(c->children[i]);
        free(c->children);
    }
    free(c->waiters);
    free(c);
}

/* ============ v1.37.0-wip: generators (fiber-driven) ============
 * Calling a function whose body contains `yield` returns a lazy generator
 * value instead of running the body. Each resume enters the body's fiber
 * (ucontext, shared with the coroutine runtime); `yield expr` stores the
 * value and switches back to the driver fiber. The C recursion inside the
 * fiber is preserved across switches, so loops/call state genuinely
 * suspend. For-in drives it through IterState (lazy, Python-like). */
static bool node_has_yield(AstNode *n);
static bool stmts_have_yield(AstBlock *b);

static void gen_entry(void *arg) {
    SxlGen *g = arg;
    bool ok = true;
    sxl_rt_arena_enter();
    Flow fl = eval_block(g->fnode->u.func.body, g->callenv, &ok);
    sxl_rt_arena_leave();
    (void)fl;
    g->done = true;
    if (!ok) {
        if (!sxl_error_take(&g_err.loc, &g->error_msg))
            g->error_msg = strdup("generator failed");
        g->failed = true;
        g_err.set = false;
        free(g_err.msg);
        g_err.msg = NULL;
    }
    sxl_fiber_switch(g_gen_driver);
    /* not reached */
}

static bool gen_resume(SxlGen *g, SxlValue *out, SxlLoc loc, bool *ok) {
    *ok = true;
    if (g->done) return false;
    if (g->failed) {
        set_error(loc, "%s", g->error_msg ? g->error_msg : "generator failed");
        *ok = false;
        return false;
    }
    if (!g->started) {
        g->started = true;
        g->fiber = sxl_fiber_new(SXL_CORO_STACK_BYTES, gen_entry, g);
        if (!g->fiber) {
            set_error(loc, "cannot allocate generator stack");
            *ok = false;
            return false;
        }
    }
    SxlGen *prev = g_cur_gen;
    sxl_fiber *prevdrv = g_gen_driver;
    g_cur_gen = g;
    g_gen_driver = sxl_fiber_current();
    if (!g_gen_driver) g_gen_driver = sxl_fiber_root();
    sxl_fiber_switch(g->fiber);
    g_cur_gen = prev;
    g_gen_driver = prevdrv;
    if (g->failed) {
        set_error(loc, "%s", g->error_msg ? g->error_msg : "generator failed");
        *ok = false;
        return false;
    }
    if (g->done) return false;   /* body finished */
    *out = value_retain(g->current);
    return true;
}

static SxlValue make_gen_value(AstNode *fnode, SxlEnv *callenv) {
    SxlGen *g = calloc(1, sizeof(SxlGen));
    g->fnode = fnode;
    g->callenv = callenv;
    g->current = make_none();
    g->send_val = make_none();
    SxlValue v = {0};
    v.kind = VAL_CORO;
    SxlObject *o = obj_new(VAL_CORO);
    o->conc = g;
    o->conc_kind = SXL_CONC_GEN;
    v.u.obj = o;
    return v;
}

/* scan a node tree for `yield` (nested defs own their own yields) */
static bool node_has_yield(AstNode *n) {
    if (!n) return false;
    if (n->kind == AST_YIELD) return true;
    if (n->kind == AST_FUNC || n->kind == AST_LAMBDA) return false;
    switch (n->kind) {
        case AST_BINOP: return node_has_yield(n->u.binop.lhs) || node_has_yield(n->u.binop.rhs);
        case AST_LOGICAL: return node_has_yield(n->u.logical.lhs) || node_has_yield(n->u.logical.rhs);
        /* v1.41.0: AST_UNARY has its own union member {op, operand} -
         * reading u.await_expr.expr here returned the opcode enum as a
         * pointer (segfault on any `not x` in a def, exposed by ui_kit) */
        case AST_UNARY: return node_has_yield(n->u.unary.operand);
        case AST_AWAIT: case AST_YIELD: return node_has_yield(n->u.await_expr.expr);
        case AST_CALL: {
            if (node_has_yield(n->u.call.callee)) return true;
            for (size_t i = 0; i < n->u.call.arg_count; i++)
                if (node_has_yield(n->u.call.args[i])) return true;
            return false;
        }
        case AST_ASSIGN: return node_has_yield(n->u.assign.value);
        case AST_AUGASSIGN: return node_has_yield(n->u.augassign.value);
        case AST_EXPR_STMT: {
            /* the wrapper holds the expression in u.block.body->items[0] */
            AstBlock *bb = n->u.block.body;
            return bb && bb->count > 0 && node_has_yield(bb->items[0]);
        }
        case AST_FOR: {
            if (node_has_yield(n->u.for_stmt.iterable)) return true;
            if (stmts_have_yield(n->u.for_stmt.body)) return true;
            return stmts_have_yield(n->u.for_stmt.else_branch);
        }
        case AST_WHILE: {
            if (node_has_yield(n->u.while_stmt.cond)) return true;
            return stmts_have_yield(n->u.while_stmt.body);
        }
        case AST_IF: {
            /* v1.37.0-wip: if/elif chains live in clauses[] (each clause is
             * an AST_IF carrying u.ternary.cond + u.ternary.then_branch) */
            for (size_t ci = 0; ci < n->u.if_stmt.clause_count; ci++) {
                AstNode *cl = n->u.if_stmt.clauses[ci];
                if (!cl) continue;
                if (cl->u.ternary.cond && node_has_yield(cl->u.ternary.cond)) return true;
                if (cl->u.ternary.then_branch &&
                    stmts_have_yield((AstBlock *)cl->u.ternary.then_branch)) return true;
            }
            return stmts_have_yield(n->u.if_stmt.else_branch);
        }
        default: return false;
    }
}

/* v1.37.0-wip: does this subtree contain a big integer literal? (nested
 * defs excluded) - used by the module guard so a def whose IR bails on a
 * big literal still gets called from the evaluator path */
static bool node_has_biglit(AstNode *n);
static bool stmts_have_biglit(AstBlock *b);

static bool node_has_biglit(AstNode *n) {
    if (!n) return false;
    if (n->kind == AST_INT && n->u.integer.is_big) return true;
    if (n->kind == AST_FUNC || n->kind == AST_LAMBDA) return false;
    switch (n->kind) {
        case AST_BINOP: return node_has_biglit(n->u.binop.lhs) || node_has_biglit(n->u.binop.rhs);
        case AST_LOGICAL: return node_has_biglit(n->u.logical.lhs) || node_has_biglit(n->u.logical.rhs);
        case AST_UNARY: return node_has_biglit(n->u.unary.operand);
        case AST_AWAIT: case AST_YIELD: return node_has_biglit(n->u.await_expr.expr);
        case AST_CALL: {
            if (node_has_biglit(n->u.call.callee)) return true;
            for (size_t i = 0; i < n->u.call.arg_count; i++)
                if (node_has_biglit(n->u.call.args[i])) return true;
            return false;
        }
        case AST_ASSIGN: return node_has_biglit(n->u.assign.value);
        case AST_AUGASSIGN: return node_has_biglit(n->u.augassign.value);
        case AST_EXPR_STMT: {
            AstBlock *bb = n->u.block.body;
            return bb && bb->count > 0 && node_has_biglit(bb->items[0]);
        }
        case AST_FOR: {
            if (node_has_biglit(n->u.for_stmt.iterable)) return true;
            return stmts_have_biglit(n->u.for_stmt.body);
        }
        case AST_WHILE: {
            if (node_has_biglit(n->u.while_stmt.cond)) return true;
            return stmts_have_biglit(n->u.while_stmt.body);
        }
        case AST_IF: {
            for (size_t ci = 0; ci < n->u.if_stmt.clause_count; ci++) {
                AstNode *cl = n->u.if_stmt.clauses[ci];
                if (!cl) continue;
                if (cl->u.ternary.cond && node_has_biglit(cl->u.ternary.cond)) return true;
                if (cl->u.ternary.then_branch &&
                    stmts_have_biglit((AstBlock *)cl->u.ternary.then_branch)) return true;
            }
            return stmts_have_biglit(n->u.if_stmt.else_branch);
        }
        default: return false;
    }
}

static bool stmts_have_biglit(AstBlock *b) {
    if (!b) return false;
    for (size_t i = 0; i < b->count; i++)
        if (node_has_biglit(b->items[i])) return true;
    return false;
}

static bool stmts_have_yield(AstBlock *b) {
    if (!b) return false;
    for (size_t i = 0; i < b->count; i++)
        if (node_has_yield(b->items[i])) return true;
    return false;
}

static SxlValue make_coro_value(SxlCoro *c) {
    SxlValue v = {0};
    v.kind = VAL_CORO;
    SxlObject *o = obj_new(VAL_CORO);
    o->conc = c;
    o->conc_kind = SXL_CONC_CORO;
    v.u.obj = o;
    return v;
}

/* ---- scheduler state ---- */

static int g_loop_active = 0;
static sxl_fiber *g_sched = NULL;
static SxlCoro *g_cur_coro = NULL;
static SxlCoro **g_ready = NULL; static int g_ready_n = 0, g_ready_cap = 0;
static SxlValue *g_registry = NULL; static int g_reg_n = 0, g_reg_cap = 0;

static void sched_queue_push(SxlCoro *c) {
    if (g_ready_n == g_ready_cap) {
        g_ready_cap = g_ready_cap ? g_ready_cap * 2 : 16;
        g_ready = realloc(g_ready, sizeof(SxlCoro *) * g_ready_cap);
    }
    g_ready[g_ready_n++] = c;
    c->queued = 1;
}

static SxlCoro *sched_queue_pop(void) {
    if (g_ready_n == 0) return NULL;
    SxlCoro *c = g_ready[0];
    memmove(g_ready, g_ready + 1, sizeof(SxlCoro *) * (size_t)(g_ready_n - 1));
    g_ready_n--;
    c->queued = 0;
    return c;
}

/* The registry owns one reference to every coro value that participates
 * in the active loop, so a queued/running/suspended coro cannot be freed
 * while the scheduler can still reach it. */
static void sched_register_value(SxlValue v) {
    if (v.kind != VAL_CORO || !v.u.obj->conc) return;
    SxlCoro *c = v.u.obj->conc;
    if (c->in_registry) return;
    if (g_reg_n == g_reg_cap) {
        g_reg_cap = g_reg_cap ? g_reg_cap * 2 : 16;
        g_registry = realloc(g_registry, sizeof(SxlValue) * (size_t)g_reg_cap);
    }
    g_registry[g_reg_n++] = value_retain(v);
    c->in_registry = 1;
}

/* wrap a coro into a value and register it with the active loop */
static SxlValue coro_register_value(SxlCoro *c) {
    SxlValue v = make_coro_value(c);
    if (g_loop_active) sched_register_value(v);
    return v;
}

/* ---- notify waiters when a coro reaches a terminal state ---- */

static void coro_finalize(SxlCoro *c);   /* fwd (gather completion) */

static void coro_notify_waiters(SxlCoro *c) {
    for (int i = 0; i < c->n_waiters; i++) {
        SxlCoro *w = c->waiters[i];
        if (w->native == CORO_GATHER) {
            coro_finalize(w);   /* may complete now that a child finished */
            continue;
        }
        /* user coro: hand over the result / error as the resume payload */
        free(w->resume_err); w->resume_err = NULL;
        value_release(w->resume_val); w->resume_val = make_none();
        if (c->status == CORO_DONE) {
            w->resume_val = value_retain(c->result);
        } else {
            w->resume_err = c->error_msg ? strdup(c->error_msg) : strdup("error");
            w->resume_loc = c->error_loc;
            c->error_consumed = 1;   /* delivered to the waiter */
        }
        w->status = CORO_READY;
        sched_queue_push(w);
    }
    c->n_waiters = 0;
}

/* gather completion: fires when all children reached a terminal state */
static void coro_finalize(SxlCoro *g) {
    if (g->native != CORO_GATHER) return;
    if (g->status != CORO_READY && g->status != CORO_WAITING) return;
    for (int i = 0; i < g->n_children; i++) {
        SxlCoro *ch = g->children[i].u.obj->conc;
        if (ch->status != CORO_DONE && ch->status != CORO_FAILED) return;   /* still running */
    }
    /* all children terminal: build the results list (argument order);
     * their individual errors/results are consumed through this gather */
    for (int i = 0; i < g->n_children; i++) {
        SxlCoro *ch = g->children[i].u.obj->conc;
        ch->error_consumed = 1;
    }
    SxlValue list = make_list();
    for (int i = 0; i < g->n_children; i++) {
        SxlCoro *ch = g->children[i].u.obj->conc;
        if (ch->status == CORO_FAILED) {
            value_release(list);
            g->status = CORO_FAILED;
            g->error_consumed = 1;   /* consumed by the awaiting parent */
            g->error_msg = ch->error_msg ? strdup(ch->error_msg) : strdup("error");
            g->error_loc = ch->error_loc;
            coro_notify_waiters(g);
            return;
        }
        list_push(list, ch->result);
    }
    g->status = CORO_DONE;
    value_release(g->result);
    g->result = list;
    coro_notify_waiters(g);
}

/* ---- coroutine fiber body ---- */

/* Run the async function body with pre-evaluated arguments (the values
 * path of eval_call's VAL_FUNC branch: self, positional, kwargs, defaults). */
static SxlValue coro_run_body(SxlCoro *c, bool *ok) {
    *ok = true;
    AstNode *fnode = c->fn.u.obj->func_node;
    SxlEnv *callenv = env_new(c->globals);
    callenv->locals = scope_new(c->fn.u.obj->closure ? c->fn.u.obj->closure->locals : NULL);
    size_t param_start = 0;
    if (c->bound_self.kind != VAL_NONE) {
        if (fnode->u.func.param_count > 0) {
            scope_set(callenv->locals, fnode->u.func.params[0], c->bound_self);
            param_start = 1;
        }
    }
    for (size_t i = param_start; i < fnode->u.func.param_count && *ok; i++) {
        const char *pname = fnode->u.func.params[i];
        int idx = (int)i - (int)param_start;
        if (idx >= 0 && idx < c->n_args) {
            scope_set(callenv->locals, pname, c->args[idx]);
        } else if (fnode->u.func.defaults[i]) {
            bool defok;
            SxlValue dv = eval_node(fnode->u.func.defaults[i],
                                    c->fn.u.obj->closure ? c->fn.u.obj->closure : callenv, &defok);
            if (!defok) *ok = false;
            scope_set(callenv->locals, pname, dv);
            value_release(dv);
        } else {
            bool found_kw = false;
            for (int k = 0; k < c->n_kw; k++) {
                if (strcmp(c->kwnames[k], pname) == 0) {
                    scope_set(callenv->locals, pname, c->kwvals[k]);
                    found_kw = true;
                    break;
                }
            }
            if (!found_kw) {
                set_error(c->error_loc, "Missing argument '%s' to async function", pname);
                *ok = false;
            }
        }
    }
    SxlValue result = make_none();
    if (*ok) {
        sxl_rt_arena_enter();
        Flow fl = eval_block(fnode->u.func.body, callenv, ok);
        sxl_rt_arena_leave();
        if (fl.kind == FLOW_RETURN) {
            value_release(result);
            result = fl.value;
            value_retain(result);
        }
    }
    env_free(callenv);
    return result;
}

static void coro_entry(void *arg) {
    SxlCoro *c = arg;
    g_cur_coro = c;
    c->status = CORO_RUNNING;
    bool ok = true;
    if (c->native == CORO_USER) {
        SxlValue r = coro_run_body(c, &ok);
        if (ok) {
            c->status = CORO_DONE;
            value_release(c->result);
            c->result = r;
        } else {
            value_release(r);
            c->status = CORO_FAILED;
            if (!sxl_error_take(&c->error_loc, &c->error_msg))
                c->error_msg = strdup("async function failed");
        }
    }
    g_cur_coro = NULL;
    c->fiber_zombie = 1;
    /* publish the result/error to anyone suspended on this coro */
    coro_notify_waiters(c);
    if (g_sched) sxl_fiber_switch(g_sched);
    /* not reached */
}

/* run every READY coroutine until the queue drains */
static void sched_run_ready(void) {
    while (g_ready_n > 0) {
        SxlCoro *c = sched_queue_pop();
        if (c->status != CORO_READY && c->status != CORO_WAITING) continue;
        if (c->native != CORO_USER) continue;   /* native awaitables never run bodies */
        if (c->status == CORO_READY && !c->fiber) {
            c->fiber = sxl_fiber_new(SXL_CORO_STACK_BYTES, coro_entry, c);
            if (!c->fiber) {
                c->status = CORO_FAILED;
                c->error_msg = strdup("cannot allocate coroutine stack");
                coro_notify_waiters(c);
                continue;
            }
        }
        /* g_cur_coro is a process-wide global but fibers run one at a
         * time: (re)bind it to the coro we are about to (re)enter, so a
         * resumed fiber sees ITSELF (coro_entry only runs on first start) */
        g_cur_coro = c;
        sxl_fiber_switch(c->fiber);
        if (c->fiber_zombie) {
            sxl_fiber_destroy(c->fiber);
            c->fiber = NULL;
        }
        g_cur_coro = NULL;   /* scheduler context: no coroutine is running */
    }
}

/* ---- await machinery ---- */

/* Evaluate an awaited value inside a coroutine fiber. May switch away to
 * the scheduler and back. */
static SxlValue sxl_conc_await_value(SxlValue x, SxlLoc loc, bool *ok) {
    *ok = true;
    if (x.kind != VAL_CORO || !x.u.obj->conc || x.u.obj->conc_kind != SXL_CONC_CORO) {
        set_error(loc, "await expects a coroutine (async def call, asyncio.sleep or asyncio.gather)");
        *ok = false;
        return make_none();
    }
    SxlCoro *self = g_cur_coro;
    SxlCoro *child = x.u.obj->conc;
    if (child == self) {
        set_error(loc, "cannot await a coroutine inside itself");
        *ok = false;
        return make_none();
    }
    if (child->status == CORO_DONE) return value_retain(child->result);
    if (child->status == CORO_FAILED) {
        child->error_consumed = 1;
        set_error(loc, "%s", child->error_msg ? child->error_msg : "coroutine failed");
        *ok = false;
        return make_none();
    }
    if (!g_loop_active || !g_sched) {
        set_error(loc, "await outside asyncio.run");
        *ok = false;
        return make_none();
    }

    /* activate the child */
    sched_register_value(x);
    if (child->native == CORO_SLEEP && child->status == CORO_READY) {
        double dur = child->wake_at;   /* stored duration until the await */
        child->wake_at = sxl_conc_now() + dur;
        child->status = dur > 0 ? CORO_SLEEPING : CORO_DONE;
        if (child->status == CORO_DONE) child->result = make_none();
    }
    if (child->native == CORO_GATHER && child->status == CORO_READY) {
        /* the gather parks itself on every non-terminal child: each child
         * completion re-enters coro_finalize(child->waiter gather) */
        child->status = CORO_WAITING;
        for (int i = 0; i < child->n_children; i++) {
            SxlCoro *ch = child->children[i].u.obj->conc;
            sched_register_value(child->children[i]);
            if (ch->status == CORO_READY && !ch->queued) sched_queue_push(ch);
            if (ch->status != CORO_DONE && ch->status != CORO_FAILED)
                coro_waiters_push(ch, child);
        }
    }
    /* only USER coros have fibers and get queued; native awaitables
     * (sleep deadline / gather completion) are driven by the scheduler */
    if (child->native == CORO_USER && child->status == CORO_READY && !child->queued)
        sched_queue_push(child);

    /* sleep(0): plain yield - suspend once so the loop can run the other
     * coros, then resume with none */
    if (child->native == CORO_SLEEP && child->status == CORO_DONE) {
        self->status = CORO_READY;
        sched_queue_push(self);
        sxl_fiber_switch(g_sched);
        return make_none();
    }

    coro_waiters_push(child, self);
    self->status = CORO_WAITING;
    self->await_target = child;
    self->error_loc = loc;
    sxl_fiber_switch(g_sched);   /* suspend; resumed when the child completes */
    /* resumed */
    self->await_target = NULL;
    if (self->resume_err) {
        set_error(loc, "%s", self->resume_err);
        free(self->resume_err); self->resume_err = NULL;
        *ok = false;
        value_release(self->resume_val); self->resume_val = make_none();
        return make_none();
    }
    SxlValue r = self->resume_val;
    self->resume_val = make_none();
    return r;
}

/* ---- coroutine creation from a call site ---- */

static SxlValue sxl_conc_coro_from_call(SxlValue fn, SxlValue bound_self, bool has_self,
                                        SxlValue *argvals, int n_args,
                                        AstNode **kwargs, int n_kwargs,
                                        SxlEnv *env, SxlScope *globals, SxlLoc loc, bool *ok) {
    *ok = true;
    SxlCoro *c = coro_rec_new(CORO_USER);
    if (!c) { set_error(loc, "out of memory"); *ok = false; return make_none(); }
    c->fn = value_retain(fn);
    if (has_self) c->bound_self = value_retain(bound_self);
    c->error_loc = loc;
    c->n_args = n_args;
    if (n_args > 0) {
        c->args = malloc(sizeof(SxlValue) * (size_t)n_args);
        for (int i = 0; i < n_args; i++) c->args[i] = value_retain(argvals[i]);
    }
    c->n_kw = n_kwargs;
    if (n_kwargs > 0) {
        c->kwnames = malloc(sizeof(char *) * (size_t)n_kwargs);
        c->kwvals = malloc(sizeof(SxlValue) * (size_t)n_kwargs);
        for (int i = 0; i < n_kwargs; i++) {
            c->kwnames[i] = strdup(kwargs[i]->u.kwarg.key);
            SxlValue kv = eval_node(kwargs[i]->u.kwarg.value, env, ok);
            if (!*ok) { value_release(kv); kv = make_none(); }
            c->kwvals[i] = value_retain(kv);
            value_release(kv);
        }
    }
    c->globals = globals;
    scope_retain(c->globals);
    if (!g_loop_active) {
        /* Called outside asyncio.run: plain Python semantics - calling an
         * async function produces a coroutine object that does nothing
         * until awaited. Awaiting it outside a loop is an error, reported
         * from the await site. */
        return make_coro_value(c);
    }
    return coro_register_value(c);
}

/* ---- asyncio module builtins ---- */

static SxlValue bi_asyncio_run(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)kw; (void)nkw;
    SxlLoc loc = g_err.loc;
    if (n != 1 || args[0].kind != VAL_CORO) {
        set_error(loc, "asyncio.run() expects one coroutine (call an async function)");
        *ok = false;
        return make_none();
    }
    return sxl_conc_asyncio_run(env, args, n, loc, ok);
}

static SxlValue sxl_conc_asyncio_run(SxlEnv *env, SxlValue *args, int n, SxlLoc loc, bool *ok) {
    (void)env; (void)n;
    *ok = true;
    if (g_loop_active) {
        set_error(loc, "asyncio.run() cannot be nested");
        *ok = false;
        return make_none();
    }
    if (!sxl_fiber_root()) {
        set_error(loc, "asyncio.run() failed to initialize fibers");
        *ok = false;
        return make_none();
    }
    sxl_conc_disable_arena();
    SxlCoro *main = args[0].u.obj->conc;

    g_loop_active = 1;
    g_sched = sxl_fiber_root();
    sched_register_value(args[0]);
    sched_queue_push(main);

    for (;;) {
        sched_run_ready();
        double now = sxl_conc_now();
        double earliest = -1.0;
        int sleeping = 0, busy = 0;
        for (int i = 0; i < g_reg_n; i++) {
            SxlCoro *c = g_registry[i].u.obj->conc;
            if (c->status == CORO_SLEEPING) {
                sleeping = 1;
                if (earliest < 0 || c->wake_at < earliest) earliest = c->wake_at;
            } else if (c->status == CORO_RUNNING || c->status == CORO_WAITING ||
                       (c->status == CORO_READY && c->queued)) {
                busy = 1;
            }
        }
        if (!sleeping && !busy) break;
        if (sleeping) {
            double wait = earliest > now ? earliest - now : 0.005;
            sxl_gil_release();
            sxl_conc_sleep(wait);
            sxl_gil_acquire();
            now = sxl_conc_now();
            for (int i = 0; i < g_reg_n; i++) {
                SxlCoro *c = g_registry[i].u.obj->conc;
                if (c->status == CORO_SLEEPING && c->wake_at <= now) {
                    c->status = CORO_DONE;
                    value_release(c->result);
                    c->result = make_none();
                    coro_notify_waiters(c);
                }
            }
        } else {
            /* Busy but nothing runnable and nothing sleeping: some coros
             * wait on coros that will never run (created but never awaited)
             * or on an await cycle. Fail the stalled ones deterministically. */
            int progress = 0;
            for (int i = 0; i < g_reg_n; i++) {
                SxlCoro *c = g_registry[i].u.obj->conc;
                if (c->status != CORO_WAITING || c->native != CORO_USER) continue;
                SxlCoro *t = c->await_target;
                if (t && t->status == CORO_READY && !t->queued) {
                    /* created but never awaited: fail it, which resumes
                     * its waiter with the error (fail-fast at the await) */
                    if (!t->abandoned_warned) {
                        fprintf(stderr, "[sxl] warning: coroutine was never awaited\n");
                        t->abandoned_warned = 1;
                    }
                    t->status = CORO_FAILED;
                    t->error_consumed = 1;
                    t->error_msg = strdup("coroutine was never awaited");
                    t->error_loc = c->error_loc;
                    coro_notify_waiters(t);
                    progress = 1;
                }
            }
            if (!progress) {
                /* genuine await cycle: fail every remaining waiter */
                for (int i = 0; i < g_reg_n; i++) {
                    SxlCoro *c = g_registry[i].u.obj->conc;
                    if (c->status == CORO_WAITING && c->native == CORO_USER) {
                        c->status = CORO_FAILED;
                        c->error_consumed = 1;
                        c->error_msg = strdup("event loop stalled: await cycle detected");
                        c->error_loc = c->error_loc.line ? c->error_loc : loc;
                        coro_notify_waiters(c);
                    }
                }
            }
        }
    }

    /* unhandled task failures: coros that failed and were never awaited */
    for (int i = 0; i < g_reg_n; i++) {
        SxlCoro *c = g_registry[i].u.obj->conc;
        if (c->status == CORO_FAILED && !c->error_consumed && c->native == CORO_USER) {
            set_error(loc, "unhandled task error: %s",
                      c->error_msg ? c->error_msg : "coroutine failed");
            *ok = false;
            break;
        }
    }

    SxlValue result = make_none();
    if (*ok) {
        if (main->status == CORO_DONE) {
            value_release(result);
            result = value_retain(main->result);
        } else if (main->status == CORO_FAILED) {
            main->error_consumed = 1;
            set_error(loc, "%s", main->error_msg ? main->error_msg : "coroutine failed");
            *ok = false;
        }
    }

    /* tear the loop down: registry references released, zombie fibers freed */
    for (int i = 0; i < g_reg_n; i++) {
        SxlCoro *c = g_registry[i].u.obj->conc;
        if (c->fiber && c->fiber_zombie) { sxl_fiber_destroy(c->fiber); c->fiber = NULL; }
        c->in_registry = 0;
        value_release(g_registry[i]);
    }
    g_reg_n = 0;
    g_ready_n = 0;
    g_loop_active = 0;
    g_sched = NULL;
    return result;
}

static SxlValue bi_asyncio_sleep(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    SxlLoc loc = g_err.loc;
    if (n < 1 || (args[0].kind != VAL_INT && args[0].kind != VAL_FLOAT)) {
        set_error(loc, "asyncio.sleep() expects a number of seconds");
        *ok = false;
        return make_none();
    }
    double s = args[0].kind == VAL_FLOAT ? args[0].u.f : (double)args[0].u.i;
    if (s < 0) s = 0;
    SxlCoro *c = coro_rec_new(CORO_SLEEP);
    if (!c) { set_error(loc, "out of memory"); *ok = false; return make_none(); }
    c->wake_at = s;   /* duration for now; the await makes it a deadline */
    return coro_register_value(c);
}

static SxlValue bi_asyncio_gather(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    SxlLoc loc = g_err.loc;
    for (int i = 0; i < n; i++) {
        if (args[i].kind != VAL_CORO) {
            set_error(loc, "asyncio.gather() expects coroutines");
            *ok = false;
            return make_none();
        }
    }
    SxlCoro *g = coro_rec_new(CORO_GATHER);
    if (!g) { set_error(loc, "out of memory"); *ok = false; return make_none(); }
    g->n_children = n;
    if (n > 0) {
        g->children = malloc(sizeof(SxlValue) * (size_t)n);
        for (int i = 0; i < n; i++) g->children[i] = value_retain(args[i]);
    }
    return coro_register_value(g);
}

/* fire-and-forget: schedule a coroutine now */
static SxlValue bi_asyncio_spawn(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    SxlLoc loc = g_err.loc;
    if (n != 1 || args[0].kind != VAL_CORO) {
        set_error(loc, "asyncio.spawn() expects one coroutine");
        *ok = false;
        return make_none();
    }
    if (!g_loop_active) {
        set_error(loc, "asyncio.spawn() is only valid inside asyncio.run()");
        *ok = false;
        return make_none();
    }
    SxlCoro *c = args[0].u.obj->conc;
    sched_register_value(args[0]);
    if (c->status == CORO_READY && !c->queued && !c->fiber) {
        sched_queue_push(c);
    }
    return value_retain(args[0]);
}

/* ---- OS threads (threading module) ---- */

static SxlThreadRec **g_threads = NULL;
static int g_threads_n = 0, g_threads_cap = 0;

static int sxl_conc_thread_count(void) {
    int live = 0;
    for (int i = 0; i < g_threads_n; i++) {
        if (!g_threads[i]) continue;
        sxl_smutex_lock(g_threads[i]->mu);
        live += !g_threads[i]->done;
        sxl_smutex_unlock(g_threads[i]->mu);
    }
    return live;
}

static void threads_registry_add(SxlThreadRec *t) {
    if (g_threads_n == g_threads_cap) {
        g_threads_cap = g_threads_cap ? g_threads_cap * 2 : 8;
        g_threads = realloc(g_threads, sizeof(SxlThreadRec *) * (size_t)g_threads_cap);
    }
    g_threads[g_threads_n++] = t;
}

static void thread_rec_free(SxlThreadRec *t) {
    value_release(t->fn);
    for (int i = 0; i < t->n_args; i++) value_release(t->args[i]);
    free(t->args);
    if (t->globals) scope_release(t->globals);
    value_release(t->result);
    free(t->error_msg);
    if (t->mu) sxl_smutex_free(t->mu);
    if (t->cv) sxl_scond_free(t->cv);
    if (t->os) free(t->os);
    free(t);
}

static void thread_trampoline(void *arg) {
    SxlThreadRec *t = arg;
    sxl_gil_acquire();
    bool ok = true;
    SxlValue r = sxl_rt_call_value(t->globals, t->fn, t->args, t->n_args, t->error_loc, &ok);
    if (ok) {
        t->result = r;
    } else {
        value_release(r);
        t->failed = 1;
        if (!sxl_error_take(&t->error_loc, &t->error_msg))
            t->error_msg = strdup("thread failed");
    }
    /* drop the spawn-time references */
    value_release(t->fn); t->fn.kind = VAL_NONE;
    for (int i = 0; i < t->n_args; i++) value_release(t->args[i]);
    free(t->args); t->args = NULL; t->n_args = 0;
    /* exit protocol: everything the main thread may read is published
     * under mu; after this block the trampoline never touches t again */
    sxl_smutex_lock(t->mu);
    t->done = 1;
    t->exited = 1;
    sxl_scond_broadcast(t->cv);
    sxl_smutex_unlock(t->mu);
    sxl_gil_release();
}

static SxlValue sxl_conc_thread_spawn(SxlEnv *env, SxlValue *args, int n, SxlLoc loc, bool *ok) {
    *ok = true;
    if (n < 1 || args[0].kind != VAL_FUNC) {
        set_error(loc, "threading.spawn() expects a function to run");
        *ok = false;
        return make_none();
    }
    sxl_conc_disable_arena();
    /* turn the GIL on and hold it (once): this thread keeps running
     * interpreter code, workers acquire it whenever we release at a
     * blocking point */
    sxl_gil_activate();
    sxl_gil_hold();

    SxlThreadRec *t = calloc(1, sizeof(SxlThreadRec));
    if (!t) { set_error(loc, "out of memory"); *ok = false; return make_none(); }
    t->obj_alive = 1;
    t->mu = sxl_smutex_new();
    t->cv = sxl_scond_new();
    t->fn.kind = VAL_NONE;
    t->result.kind = VAL_NONE;
    t->error_loc = loc;
    if (!t->mu || !t->cv) { thread_rec_free(t); set_error(loc, "out of memory"); *ok = false; return make_none(); }
    t->fn = value_retain(args[0]);
    t->n_args = n - 1;
    if (t->n_args > 0) {
        t->args = malloc(sizeof(SxlValue) * (size_t)t->n_args);
        for (int i = 0; i < t->n_args; i++) t->args[i] = value_retain(args[i + 1]);
    }
    t->globals = env->globals;
    scope_retain(t->globals);
    threads_registry_add(t);
    t->os = sxl_sthread_spawn(thread_trampoline, t);
    if (!t->os) {
        /* roll the registry entry back by neutralizing it */
        g_threads_n--;
        thread_rec_free(t);
        set_error(loc, "threading.spawn(): cannot start OS thread");
        *ok = false;
        return make_none();
    }
    SxlValue v = {0};
    v.kind = VAL_THREAD;
    SxlObject *o = obj_new(VAL_THREAD);
    o->conc = t;
    o->conc_kind = SXL_CONC_THREAD;
    v.u.obj = o;
    return v;
}

/* join with an optional timeout (seconds; wait forever when has_timeout=0).
 * Returns 1 when the thread finished. Releases the GIL while waiting. */
static int thread_join_impl(SxlThreadRec *t, double timeout, int has_timeout) {
    double deadline = has_timeout ? sxl_conc_now() + timeout : 0.0;
    if (!has_timeout && sxl_sthread_is_current(t->os)) return 0;  /* self-join guard */
    for (;;) {
        sxl_smutex_lock(t->mu);
        if (t->done) { sxl_smutex_unlock(t->mu); return 1; }
        sxl_smutex_unlock(t->mu);
        if (has_timeout && sxl_conc_now() >= deadline) return 0;
        sxl_gil_release();
        sxl_conc_sleep(0.004);
        sxl_gil_acquire();
    }
}

/* join every live thread before the globals scope dies (program exit) */
void sxl_conc_threads_wait_all(void) {
    for (int i = 0; i < g_threads_n; i++) {
        SxlThreadRec *t = g_threads[i];
        if (!t) continue;
        sxl_smutex_lock(t->mu);
        int done = t->done;
        int mine = !t->obj_alive;   /* value owner gone: we must reap */
        sxl_smutex_unlock(t->mu);
        if (!done) thread_join_impl(t, 0, 0);
        if (mine) {
            thread_rec_free(t);
            g_threads[i] = NULL;
        }
        /* obj_alive records stay alive: their value's release (during
         * env_free, right after this) frees them */
    }
    g_threads_n = 0;
    /* this thread may still hold the GIL (join/sleep re-acquire on the
     * way out) - drop it before switching the GIL off, no worker exists */
    sxl_gil_release();
    sxl_gil_deactivate();
}

/* ---- SxlObject.conc cleanup (called from obj_free_contents) ---- */

void sxl_conc_release_object(void *conc, int kind) {
    if (!conc) return;
    if (kind == SXL_CONC_GEN) {
        SxlGen *g = conc;
        if (g->fiber) sxl_fiber_destroy(g->fiber);
        value_release(g->current);
        value_release(g->send_val);
        if (g->callenv) env_free(g->callenv);
        free(g->error_msg);
        free(g);
        return;
    }
    if (kind == SXL_CONC_LOCK) {
        SxlLockRec *l = conc;
        sxl_smutex_free(l->mu);
        free(l);
        return;
    }
    if (kind == SXL_CONC_CORO) {
        SxlCoro *c = conc;
        if (c->fiber && c->fiber_zombie) {
            sxl_fiber_destroy(c->fiber);
            c->fiber = NULL;
        }
        coro_rec_free(c);
        return;
    }
    if (kind == SXL_CONC_THREAD) {
        SxlThreadRec *t = conc;
        sxl_smutex_lock(t->mu);
        int exited = t->exited;
        t->obj_alive = 0;
        if (!exited) t->detached = 1;   /* trampoline publishes state under
                                           mu; wait_all reaps it at exit */
        sxl_smutex_unlock(t->mu);
        if (exited) thread_rec_free(t);   /* else wait_all reaps it */
        return;
    }
}

/* ---- threading.Lock ---- */

static SxlValue sxl_conc_make_lock(SxlLoc loc) {
    SxlLockRec *l = calloc(1, sizeof(SxlLockRec));
    if (!l) { set_error(loc, "out of memory"); return make_none(); }
    l->mu = sxl_smutex_new();
    if (!l->mu) { free(l); set_error(loc, "out of memory"); return make_none(); }
    SxlValue v = {0};
    v.kind = VAL_LOCK;
    SxlObject *o = obj_new(VAL_LOCK);
    o->conc = l;
    o->conc_kind = SXL_CONC_LOCK;
    v.u.obj = o;
    return v;
}

/* Shared method dispatch for VAL_THREAD / VAL_LOCK values (called from
 * both the evaluator's inline method dispatch and sxl_rt_core_method). */
static SxlValue sxl_conc_core_method(SxlValue obj, const char *m, SxlValue *args,
                                     int n_args, SxlLoc loc, bool *ok) {
    *ok = true;
    if (obj.kind == VAL_THREAD) {
        SxlThreadRec *t = obj.u.obj->conc;
        if (strcmp(m, "join") == 0) {
            if (sxl_sthread_is_current(t->os)) {
                set_error(loc, "thread.join(): a thread cannot join itself");
                *ok = false;
                return make_none();
            }
            if (n_args == 0) {
                thread_join_impl(t, 0, 0);
                return make_none();
            }
            if (n_args == 1 && (args[0].kind == VAL_INT || args[0].kind == VAL_FLOAT)) {
                double timeout = args[0].kind == VAL_FLOAT ? args[0].u.f : (double)args[0].u.i;
                int finished = thread_join_impl(t, timeout, 1);
                return make_bool(finished ? true : false);
            }
            set_error(loc, "thread.join() expects an optional timeout in seconds");
            *ok = false;
            return make_none();
        }
        if (strcmp(m, "result") == 0) {
            if (!thread_join_impl(t, 0, 0)) {
                set_error(loc, "thread.result(): thread did not finish");
                *ok = false;
                return make_none();
            }
            if (t->failed) {
                set_error(loc, "thread failed: %s", t->error_msg ? t->error_msg : "error");
                *ok = false;
                return make_none();
            }
            return value_retain(t->result);
        }
        if (strcmp(m, "is_alive") == 0) {
            sxl_smutex_lock(t->mu);
            int alive = !t->done;
            sxl_smutex_unlock(t->mu);
            return make_bool(alive ? true : false);
        }
    }
    if (obj.kind == VAL_LOCK) {
        SxlLockRec *l = obj.u.obj->conc;
        if (strcmp(m, "acquire") == 0) {
            if (n_args == 0) {
                sxl_gil_release();
                sxl_smutex_lock(l->mu);
                sxl_gil_acquire();
                return make_bool(true);
            }
            if (n_args == 1 && (args[0].kind == VAL_INT || args[0].kind == VAL_BOOL ||
                                args[0].kind == VAL_FLOAT)) {
                int blocking = args[0].kind == VAL_BOOL ? args[0].u.b : (args[0].kind == VAL_FLOAT ? args[0].u.f != 0.0 : args[0].u.i != 0);
                if (blocking) {
                    sxl_gil_release();
                    sxl_smutex_lock(l->mu);
                    sxl_gil_acquire();
                    return make_bool(true);
                }
                sxl_gil_release();
                int got = sxl_smutex_trylock(l->mu);
                sxl_gil_acquire();
                return make_bool(got ? true : false);
            }
            set_error(loc, "lock.acquire() expects an optional blocking flag");
            *ok = false;
            return make_none();
        }
        if (strcmp(m, "release") == 0) {
            sxl_smutex_unlock(l->mu);
            return make_none();
        }
        if (strcmp(m, "locked") == 0) {
            sxl_gil_release();
            int got = sxl_smutex_trylock(l->mu);
            if (got) sxl_smutex_unlock(l->mu);
            sxl_gil_acquire();
            return make_bool(!got);
        }
    }
    set_error(loc, "unsupported method '%s'", m);
    *ok = false;
    return make_none();
}

/* ---------- v1.31.0: generic annotation enforcement ----------
 *
 * Functions declaring type parameters - `def first[T](xs: List[T]) -> T` -
 * get their annotations ENFORCED at call boundaries on the evaluator:
 *  - `T` binds to the type-name of the first checked value and every
 *    later use must conform to that binding;
 *  - `List[T]` / `Set[T]` / `Tuple[T, ...]` check every element;
 *  - `Dict[K, V]` checks keys and values separately;
 *  - `any` accepts anything; concrete names (int, float, string, bool)
 *    check the value kind; enum constructor names check the tag;
 *  - unknown annotation names are accepted unchecked (documented).
 * Functions with type parameters bail IR so enforcement is consistent. */

static const char *sxl_val_kind_name(SxlValue v) {
    /* same vocabulary as type() minus the class/table lookups: bindings
     * compare plain kind names */
    switch (v.kind) {
        case VAL_NONE:    return "None";
        case VAL_BOOL:    return "bool";
        case VAL_INT:     return "int";
        case VAL_FLOAT:   return "float";
        case VAL_STRING:  return "string";
        case VAL_LIST:    return "list";
        case VAL_TUPLE:   return "tuple";
        case VAL_DICT:    return "dict";
        case VAL_SET:     return "set";
        case VAL_RANGE:   return "range";
        case VAL_BIG:     return "int";   /* Python: 2**100 is still an int */
        case VAL_INSTANCE: {
            if (v.u.obj->cls) {
                SxlValue tag;
                if (scope_get(v.u.obj->cls->u.obj->class_env->locals, "__enum_tag__", &tag))
                    return tag.u.obj->str;
            }
            return "instance";
        }
        default: return "instance";
    }
}

/* find a type-param binding index, or -1 */
static int sxl_tp_index(char **tpnames, int ntp, const char *name) {
    for (int i = 0; i < ntp; i++)
        if (strcmp(tpnames[i], name) == 0) return i;
    return -1;
}

static bool sxl_anno_matches(AstNode *anno, SxlValue v, SxlEnv *env,
                             AstNode *fnode, char **tpnames, int ntp,
                             char **tpbound, SxlLoc loc, bool *ok) {
    *ok = true;
    if (!anno) return true;
    if (anno->kind == AST_NAME) {
        const char *nm = anno->u.name.name;
        if (strcmp(nm, "any") == 0 || strcmp(nm, "object") == 0) return true;
        if (strcmp(nm, "int") == 0)  return v.kind == VAL_INT || v.kind == VAL_BOOL;
        if (strcmp(nm, "float") == 0) return v.kind == VAL_FLOAT || v.kind == VAL_INT;
        if (strcmp(nm, "string") == 0 || strcmp(nm, "str") == 0) return v.kind == VAL_STRING;
        if (strcmp(nm, "bool") == 0) return v.kind == VAL_BOOL;
        if (strcmp(nm, "list") == 0) return v.kind == VAL_LIST || v.kind == VAL_TUPLE;
        if (strcmp(nm, "dict") == 0) return v.kind == VAL_DICT;
        if (strcmp(nm, "set") == 0)  return v.kind == VAL_SET;
        int ti = sxl_tp_index(tpnames, ntp, nm);
        if (ti >= 0) {
            const char *kn = sxl_val_kind_name(v);
            if (!tpbound[ti]) {
                tpbound[ti] = strdup(kn);
                return true;
            }
            return strcmp(tpbound[ti], kn) == 0;
        }
        /* enum constructor name in scope: tag check (env may be NULL on
         * the dynamic-call fallback path) */
        SxlValue cv;
        if (env && env_get(env, nm, &cv) && cv.kind == VAL_CLASS) {
            SxlValue tag;
            if (scope_get(cv.u.obj->class_env->locals, "__enum_tag__", &tag)) {
                return value_is_enum_tagged(v) && v.u.obj->cls->u.obj == cv.u.obj;
            }
        }
        return true;   /* unknown annotation names are accepted unchecked */
    }
    if (anno->kind == AST_INDEX && anno->u.index.obj->kind == AST_NAME) {
        const char *ctr = anno->u.index.obj->u.name.name;
        AstNode *el = anno->u.index.index;
        if (strcmp(ctr, "List") == 0 || strcmp(ctr, "list") == 0) {
            if (v.kind != VAL_LIST && v.kind != VAL_TUPLE) return false;
            for (size_t i = 0; i < v.u.obj->list_count; i++) {
                bool eok;
                if (!sxl_anno_matches(el, v.u.obj->list[i], env, fnode, tpnames, ntp,
                                      tpbound, loc, &eok)) {
                    set_error(loc, "generic check: element %zu violates the %s element annotation",
                              i + 1, ctr);
                    *ok = false;
                    return false;
                }
                if (!eok) {
                    set_error(loc, "generic check: element %zu violates the %s element annotation",
                              i + 1, ctr);
                    *ok = false;
                    return false;
                }
                if (!eok) return false;
            }
            return true;
        }
        if (strcmp(ctr, "Set") == 0 || strcmp(ctr, "set") == 0) {
            if (v.kind != VAL_SET) return false;
            for (size_t i = 0; i < v.u.obj->list_count; i++) {
                bool eok;
                if (!sxl_anno_matches(el, v.u.obj->list[i], env, fnode, tpnames, ntp,
                                      tpbound, loc, &eok)) return false;
                if (!eok) return false;
            }
            return true;
        }
        if (strcmp(ctr, "Dict") == 0 || strcmp(ctr, "dict") == 0) {
            if (v.kind != VAL_DICT) return false;
            /* Dict[K, V] parses the bracket as AST_TUPLE (parser.c), or a
             * single AST_NAME for Dict[T] (same T for keys and values) */
            if (el->kind != AST_TUPLE && el->kind != AST_LIST) {
                for (size_t i = 0; i < v.u.obj->key_count; i++) {
                    bool eok;
                    if (!sxl_anno_matches(el, v.u.obj->keys[i], env, fnode,
                                          tpnames, ntp, tpbound, loc, &eok)) return false;
                    if (!eok) return false;
                    if (!sxl_anno_matches(el, v.u.obj->vals[i], env, fnode,
                                          tpnames, ntp, tpbound, loc, &eok)) return false;
                    if (!eok) return false;
                }
                return true;
            }
            for (size_t i = 0; i < v.u.obj->key_count; i++) {
                bool eok;
                if (!sxl_anno_matches(el->u.list.items[0], v.u.obj->keys[i], env,
                                      fnode, tpnames, ntp, tpbound, loc, &eok)) return false;
                if (!eok) return false;
                if (el->u.list.count > 1 &&
                    !sxl_anno_matches(el->u.list.items[1], v.u.obj->vals[i], env,
                                      fnode, tpnames, ntp, tpbound, loc, &eok)) return false;
                if (!eok) return false;
            }
            return true;
        }
        if (strcmp(ctr, "Tuple") == 0 || strcmp(ctr, "tuple") == 0) {
            if (v.kind != VAL_LIST && v.kind != VAL_TUPLE) return false;
            if ((el->kind == AST_TUPLE || el->kind == AST_LIST)) {
                if (el->u.list.count != v.u.obj->list_count) return false;
                for (size_t i = 0; i < el->u.list.count; i++) {
                    bool eok;
                    if (!sxl_anno_matches(el->u.list.items[i], v.u.obj->list[i], env,
                                          fnode, tpnames, ntp, tpbound, loc, &eok)) return false;
                    if (!eok) return false;
                }
                return true;
            }
            return true;
        }
        return true;
    }
    return true;   /* unmodelled annotation shapes: accepted */
}

static bool sxl_generics_check(AstNode *fnode, SxlValue *argvals, int n_args,
                               SxlEnv *env, SxlLoc loc, bool *ok) {
    *ok = true;
    if (!fnode || fnode->u.func.type_param_count == 0) return true;
    int ntp = (int)fnode->u.func.type_param_count;
    char **tpbound = calloc((size_t)ntp, sizeof(char *));
    if (!tpbound) { set_error(loc, "out of memory"); *ok = false; return false; }
    bool all = true;
    for (size_t i = 0; i < fnode->u.func.param_count && all; i++) {
        int idx = (int)i;
        if (idx >= n_args) break;
        AstNode *anno = fnode->u.func.param_types ? fnode->u.func.param_types[i] : NULL;
        if (!anno) continue;
        bool aok;
        if (!sxl_anno_matches(anno, argvals[idx], env, fnode,
                              fnode->u.func.type_params, ntp, tpbound, loc, &aok) || !aok) {
            const char *pn = fnode->u.func.params[i];
            set_error(loc, "generic check failed for parameter '%s' (annotation violated)",
                      pn);
            *ok = false;
            all = false;
        }
    }
    /* stash bindings for the return check: encode into a static slot? no -
     * keep it simple: the return check re-binds from the result itself */
    for (int i = 0; i < ntp; i++) free(tpbound[i]);
    free(tpbound);
    return all;
}

static bool sxl_generics_ret(AstNode *fnode, SxlValue result, SxlEnv *env,
                             SxlLoc loc, bool *ok) {
    *ok = true;
    if (!fnode || fnode->u.func.type_param_count == 0) return true;
    if (!fnode->u.func.return_type) return true;
    int ntp = (int)fnode->u.func.type_param_count;
    char **tpbound = calloc((size_t)ntp, sizeof(char *));
    if (!tpbound) return true;
    bool aok;
    sxl_anno_matches(fnode->u.func.return_type, result, env, fnode,
                     fnode->u.func.type_params, ntp, tpbound, loc, &aok);
    for (int i = 0; i < ntp; i++) free(tpbound[i]);
    free(tpbound);
    if (!aok) {
        set_error(loc, "generic check failed for return value (annotation violated)");
        *ok = false;
        return false;
    }
    return true;
}
