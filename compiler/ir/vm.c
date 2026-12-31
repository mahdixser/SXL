/*
 * SXL - register bytecode VM (Phase 1).
 *
 * Executes IrFunc bodies directly - no AST walking in the hot path. Each
 * activation owns three register files: unboxed i64, unboxed f64, and boxed
 * SxlValue (for dynamic data). Locals resolved to slots at IR-build time,
 * so there is no name lookup at runtime on the typed path.
 *
 * Calls: user functions recurse into sxl_vm_call (C call stack), builtins
 * are called through pointers captured at build time, and anything dynamic
 * falls back to sxl_rt_call_value in eval.c. Frame teardown releases every
 * OBJ register, so the VM is memory-exact on the typed path.
 *
 * Phase 3 completion (v1.9.0): the per-instruction switch was extracted
 * into vm_step() so the interpreter loop and the JIT share ONE semantics
 * implementation. sxl_jit_step() is the JIT's per-op escape hatch: it runs
 * a single instruction against the JIT'd function's live frame and returns
 * the next pc, so JIT'd code can contain any IR op while the hot numeric
 * spans still run natively.
 */
#include "ir.h"
#include "../jit/jit.h"
#include "../semantic/rt_bridge.h"
#include "../semantic/eval.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

int sxl_vm_enabled = 1;
int sxl_ir_stats   = 0;
int sxl_ir_dump_flag = 0;
int sxl_jit_enabled = 1;   /* v1.11.0: ON by default (Phase 3 + container
                            * ops fully native, byte-identical agreement
                            * enforced in make test); --no-jit opts out. */

/* Per-program JIT context. Lazily created on first use; reset between
 * program runs alongside the VM registry. */
static SxlJitCtx *g_jit_ctx = NULL;

/* ---- v1.47.0-wip: cached environment flags ----
 * getenv() is a linear scan of the whole environ block; frame_free ran
 * it on EVERY frame teardown and the OP_LT_I trace on every int compare
 * (fib lost to that alone). The six flags are read once per process;
 * getenv is never called again afterwards. The program never setenv()s,
 * so the atomics only publish the one-time init. */
static int g_env_cached = 0;
static int g_ef_ff, g_ef_vmsp, g_ef_td, g_ef_notier, g_ef_osr, g_ef_vmtrace;
static void env_flags_init(void) {
    g_ef_ff      = getenv("SXL_FF") != NULL;
    g_ef_vmsp    = getenv("SXL_VMSP") != NULL;
    g_ef_td      = getenv("SXL_TD") != NULL;
    g_ef_notier  = getenv("SXL_NO_TIER") != NULL;
    g_ef_osr     = getenv("SXL_OSR") != NULL;
    g_ef_vmtrace = getenv("SXL_VMTRACE") != NULL;
    __atomic_store_n(&g_env_cached, 1, __ATOMIC_RELEASE);
}
static inline void env_flags_once(void) {
    if (__atomic_load_n(&g_env_cached, __ATOMIC_ACQUIRE) == 0) env_flags_init();
}

/* ---- function registry (per program run) ---- */
/* The registry is shared with the Phase-2 inliner (opt.c). */
IrFunc **g_ir_registry = NULL;
int      g_ir_registry_n = 0;
static int g_ir_registry_cap;
#define g_funcs      g_ir_registry
#define g_fn_count   g_ir_registry_n
#define g_fn_cap     g_ir_registry_cap

void sxl_vm_registry_reset(void) {
    g_fn_count = 0;
    /* Free the JIT ctx so its mmap'd exec memory is released; a fresh one
     * is created on the next registry_add if --jit is still on. */
    if (g_jit_ctx) { sxl_jit_ctx_free(g_jit_ctx); g_jit_ctx = NULL; }
}
static const char *ir_opname(int op) {
    static const char *n[] = {
        "LDC_I", "LDC_F", "LDC_OBJ", "MOV", "BOX", "UNBOX", "BOX_RELEASE", "ADD_I", "SUB_I", "MUL_I", "DIV_I", "FLOORDIV_I", "MOD_I", "POW_I", "AND_I", "OR_I", "XOR_I", "SHL_I", "SHR_I", "NEG_I", "BITNOT_I", "ADD_F", "SUB_F", "MUL_F", "DIV_F", "FLOORDIV_F", "MOD_F", "POW_F", "NEG_F", "I2F", "F2I", "EQ_I", "NE_I", "LT_I", "GT_I", "LE_I", "GE_I", "EQ_F", "NE_F", "LT_F", "GT_F", "LE_F", "GE_F", "CMP_OBJ", "JMP", "JMPIF", "JMPIFNOT", "BIN_DYN", "UN_DYN", "TRUTHY", "CALL_METHOD", "CALL_USER", "CALL_BUILTIN", "CALL_GNAME", "CALL_DYN", "CALL_METHOD_2", "APPEND", "INDEX_DYN", "SET_INDEX_DYN", "RET", "GET_GLOBAL", "SET_GLOBAL", "GET_LIST_I", "GET_LIST_F", "GET_LIST_O", "SET_LIST_I", "SET_LIST_F", "SET_LIST_O", "GET_STRCHAR", "LEN", "BUILD_LIST", "PRINT", "GET_ATTR", "SET_ATTR", "GET_ATTR_2", "SET_ATTR_2", "ITER_SEQ", "BUILD_DICT", "BUILD_SET", "BUILD_DICT_2", "BUILD_SET_2", "SET_ADDV", "NEW_CELL", "CELL_GET", "CELL_SET", "MAKE_FUNC", "NEW_CELL_2", "CELL_GET_2", "CELL_SET_2", "MAKE_FUNC_2", "NEW_CLASS", "ADD_METHOD", "INHERIT", "NEW_CLASS_2", "ADD_METHOD_2", "INHERIT_2", "IN_OP", "BUILD_TUPLE", "IMPORT", "UNPACKCHK", "SLICE", "TRY_PUSH", "TRY_PUSH_2", "TRY_POP", "LIST_HDR", "GET_LIST_IC"
    };
    return (op >= 0 && op < (int)(sizeof(n)/sizeof(n[0]))) ? n[op] : "OP?";
}
int sxl_vm_registry_add(IrFunc *fn) {   /* v1.14.0: returns the registry index */
    if (getenv("SXL_IRDUMP")) {
        fprintf(stderr, "== IR fn[%d] %s n_code=%d ==\n", g_fn_count,
                fn->name ? fn->name : "?", fn->n_code);
        for (s32 q = 0; q < fn->n_code; q++)
            fprintf(stderr, "  %3d %-14s k=%d a=%d b=%d c=%d imm=%lld\n", q,
                    ir_opname(fn->code[q].op), fn->code[q].k, fn->code[q].a,
                    fn->code[q].b, fn->code[q].c, (long long)fn->code[q].imm);
    }
    if (g_fn_count >= g_fn_cap) {
        g_fn_cap = g_fn_cap ? g_fn_cap * 2 : 16;
        g_funcs = realloc(g_funcs, g_fn_cap * sizeof(IrFunc *));
    }
    g_funcs[g_fn_count] = fn;
    int idx = g_fn_count++;
    sxl_vm_registry_patch(fn, idx);
    if (sxl_ir_dump_flag) sxl_ir_dump(fn);
    /* Phase 3 (v1.8.0): JIT-compile the function if the user opted in with
     * --jit. Since v1.9.0 the JIT handles the full IR - ops it does not
     * lower natively become per-op calls into sxl_jit_step - so only
     * internal size limits make a function fall back entirely.
     *
     * v1.13.0 Phase D note: a tiered variant (interpret first, promote
     * after N calls / N loop back-edges) was built and verified here, then
     * REVERTED: without on-stack replacement a once-called function with a
     * hot loop (sum(n): 50M iterations inside one call) stays interpreted
     * for the whole loop - 6.4x slower on benchmarks/loop_sum. The ~10ms
     * startup win on script-shaped workloads does not justify that.
     * On-stack replacement is recorded as the follow-up that would make
     * tiering safe; fn->hot_calls and the back-edge counter below are the
     * plumbing it will need. */
    /* v1.24.0-wip: lazy tiering - registration no longer compiles. A
     * function compiles when its call+back-edge heat crosses
     * SXL_JIT_HOT_CALLS (the promotion check in sxl_vm_call, or the OSR
     * trigger in the interpreter loop).
     * v1.38.0: EAGER COMPILATION IS THE DEFAULT. Scripts execute __top__
     * exactly once, so call-count tier-up never fired for them and every
     * heavy loop ran on the interpreter (~10ns/op). Compiling at
     * registration costs microseconds per function and the produced
     * native code is the same machine code the AOT ships byte-for-byte
     * identical on the parity matrix. SXL_NO_EAGER_JIT=1 (or --no-jit)
     * restores the interpreter-only behavior; a function the JIT cannot
     * compile stays on the interpreter, so this is always safe. */
    if (sxl_jit_enabled && !getenv("SXL_NO_EAGER_JIT")) {
        if (!g_jit_ctx) g_jit_ctx = sxl_jit_ctx_new();
        sxl_jit_compile(g_jit_ctx, fn);
    }
    return idx;
}
int sxl_vm_registry_last(void) { return g_fn_count - 1; }   /* v1.14.0 */



IrFunc *sxl_vm_registry_lookup(const char *name) {
    for (int i = 0; i < g_fn_count; i++)
        if (strcmp(g_funcs[i]->name, name) == 0) return g_funcs[i];
    return NULL;
}

int sxl_vm_registry_index(const char *name) {
    for (int i = 0; i < g_fn_count; i++)
        if (strcmp(g_funcs[i]->name, name) == 0) return i;
    return -1;
}

/* When a function is compiled, rewrite every earlier CALL_GNAME that
 * targets it into a direct OP_CALL_USER (no per-call name lookup). */
void sxl_vm_registry_patch(IrFunc *added, int idx) {
    for (int i = 0; i < g_fn_count; i++) {
        IrFunc *fn = g_funcs[i];
        if (fn == added) continue;
        for (s32 pc = 0; pc < fn->n_code; pc++) {
            IrInstr *in = &fn->code[pc];
            if (in->op == OP_CALL_GNAME &&
                strcmp(fn->names[in->b], added->name) == 0) {
                in->op = OP_CALL_USER;
                in->b = idx;
            }
        }
    }
}

/* ---- stats ---- */
static int g_stat_vm_calls, g_stat_dyn_calls;
int g_stat_jit_helper_ops = 0;   /* sxl_jit_step invocations (JIT fallback) */

void sxl_vm_stats_reset(void) { g_stat_vm_calls = 0; g_stat_dyn_calls = 0; g_stat_jit_helper_ops = 0; }
void sxl_ir_dump(IrFunc *fn) {
    fprintf(stderr, "=== %s (%d params, regs i%d f%d o%d) ===\n",
            fn->name, fn->n_params, fn->n_i64, fn->n_f64, fn->n_obj);
    static const char *names[] = {
        "LDC_I", "LDC_F", "LDC_OBJ", "MOV", "BOX", "UNBOX", "BOX_RELEASE", "ADD_I", "SUB_I", "MUL_I", "DIV_I", "FLOORDIV_I", "MOD_I", "POW_I", "AND_I", "OR_I", "XOR_I", "SHL_I", "SHR_I", "NEG_I", "BITNOT_I", "ADD_F", "SUB_F", "MUL_F", "DIV_F", "FLOORDIV_F", "MOD_F", "POW_F", "NEG_F", "I2F", "F2I", "EQ_I", "NE_I", "LT_I", "GT_I", "LE_I", "GE_I", "EQ_F", "NE_F", "LT_F", "GT_F", "LE_F", "GE_F", "CMP_OBJ", "JMP", "JMPIF", "JMPIFNOT", "BIN_DYN", "UN_DYN", "TRUTHY", "CALL_METHOD", "CALL_USER", "CALL_BUILTIN", "CALL_GNAME", "CALL_DYN", "CALL_METHOD_2", "APPEND", "INDEX_DYN", "SET_INDEX_DYN", "RET", "GET_GLOBAL", "SET_GLOBAL", "GET_LIST_I", "GET_LIST_F", "GET_LIST_O", "SET_LIST_I", "SET_LIST_F", "SET_LIST_O", "GET_STRCHAR", "LEN", "BUILD_LIST", "PRINT", "GET_ATTR", "SET_ATTR", "GET_ATTR_2", "SET_ATTR_2", "ITER_SEQ", "BUILD_DICT", "BUILD_SET", "BUILD_DICT_2", "BUILD_SET_2", "SET_ADDV", "NEW_CELL", "CELL_GET", "CELL_SET", "MAKE_FUNC", "NEW_CELL_2", "CELL_GET_2", "CELL_SET_2", "MAKE_FUNC_2", "NEW_CLASS", "ADD_METHOD", "INHERIT", "NEW_CLASS_2", "ADD_METHOD_2", "INHERIT_2", "IN_OP", "BUILD_TUPLE", "IMPORT", "UNPACKCHK", "SLICE", "TRY_PUSH", "TRY_PUSH_2", "TRY_POP", "LIST_HDR", "GET_LIST_IC"
    };
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        IrInstr *in = &fn->code[pc];
        const char *nm = (in->op < sizeof(names)/sizeof(*names)) ? names[in->op] : "?";
        fprintf(stderr, "  %3d: %-8s(%d) k=%d a=%d b=%d c=%d imm=%lld\n",
                pc, nm, in->op, in->k, in->a, in->b, in->c, (long long)in->imm);
    }
}

void sxl_vm_stats_report(void) {
    fprintf(stderr, "[ir] functions compiled: %d\n", g_fn_count);
    fprintf(stderr, "[ir] vm calls: %d, dynamic calls: %d\n",
            g_stat_vm_calls, g_stat_dyn_calls);
    if (sxl_jit_enabled && g_jit_ctx) {
        SxlJitStats js;
        sxl_jit_stats(g_jit_ctx, &js);
        fprintf(stderr, "[jit] compiled: %d, fell back: %d, code: %zu bytes, helper ops: %d\n",
                js.compiled, js.fell_back, js.code_bytes, g_stat_jit_helper_ops);
    }
}

/* ---- frame ----
 * Register files come from a free-list pool: each activation grabs one
 * block (recursion pulls fresh blocks up to max depth, sibling calls reuse
 * released ones), so steady-state calls cost zero mallocs. */
typedef SxlVmFrame VmFrame;

typedef struct FrameBlock {
    struct FrameBlock *next;
    size_t             size;
} FrameBlock;
static FrameBlock *g_pool;

static char *frame_acquire(size_t n) {
    FrameBlock **pp = &g_pool;
    for (FrameBlock *b = g_pool; b; pp = &b->next, b = b->next) {
        if (b->size >= n) {
            *pp = b->next;
            return (char *)b + sizeof(FrameBlock);
        }
    }
    FrameBlock *b = malloc(sizeof(FrameBlock) + n + 32);
    b->size = n + 32;
    b->next = NULL;
    return (char *)b + sizeof(FrameBlock);   /* data starts past the header */
}
static void frame_recycle(char *data) {
    FrameBlock *b = (FrameBlock *)(data - sizeof(FrameBlock));
    b->next = g_pool;
    g_pool = b;
}

static inline void frame_set_obj(VmFrame *f, s32 i, SxlValue v /*owned*/) {
    sxl_rt_release(f->ro[i]);
    f->ro[i] = v;
}
static inline void frame_load_obj(VmFrame *f, s32 i, SxlValue v /*borrowed*/) {
    frame_set_obj(f, i, sxl_rt_retain(v));
}
static inline void frame_free(VmFrame *f, IrFunc *fn, char *base) {
    env_flags_once();
    if (g_ef_ff) {
        for (s32 i = 0; i < fn->n_obj; i++)
            fprintf(stderr, "[ff] %s ro[%d]=%p kind=%d\n", fn->name ? fn->name : "?", i,
                    (void*)(f->ro[i].kind == VAL_BIG || f->ro[i].kind == VAL_STRING || f->ro[i].kind == VAL_LIST ? f->ro[i].u.obj : NULL),
                    (int)f->ro[i].kind);
        fflush(stderr);
    }
    for (s32 i = 0; i < fn->n_obj; i++) sxl_rt_release(f->ro[i]);
    if (f->ri_promoted) {   /* v1.40.0: release promoted bigints */
        for (s32 i = 0; i < fn->n_i64; i++)
            if (f->ri_promoted[i].kind == VAL_BIG) sxl_rt_release(f->ri_promoted[i]);
        free(f->ri_promoted);
        f->ri_promoted = NULL;
    }
    frame_recycle(base);
}

static SxlValue box_i(s64 v);
static SxlValue box_f(f64 v);
/* ---- v1.40.0: in-place bigint promotion ----
 * A typed i64 register can hold an exact bigint after an overflow. The
 * value travels in ri_promoted[r] (kind VAL_BIG); every consumer checks
 * it, so execution CONTINUES at the next instruction and no side effect
 * ever repeats. PRM(r) = register r is promoted. */
#define PRM(f, r) ((f)->ri_promoted && (f)->ri_promoted[r].kind == VAL_BIG)

static void vm_prom_clear(VmFrame *f, s32 r) {
    if (f->ri_promoted && f->ri_promoted[r].kind == VAL_BIG) {
        sxl_rt_release(f->ri_promoted[r]);
        f->ri_promoted[r].kind = VAL_NONE;
    }
}

static void vm_prom_set(VmFrame *f, s32 n_i64, s32 r, SxlValue v) {
    if (!f->ri_promoted)
        f->ri_promoted = calloc((size_t)(n_i64 > 0 ? n_i64 : 1), sizeof(SxlValue));
    vm_prom_clear(f, r);
    f->ri_promoted[r] = v;   /* owns the reference */
}

/* Exact evaluation of one integer op with possible promoted operands.
 * Returns 1 and leaves the result in the right register file; 0 = error
 * raised. in->c == -1 means unary negate, -2 means bitwise-not. */
int sxl_vm_iop_exact(SxlVmFrame *f, IrInstr *in, int opkind,
                     SxlLoc loc, bool *ok) {
    SxlValue A, B;
    if (PRM(f, in->b)) A = f->ri_promoted[in->b];
    else A = box_i(f->ri[in->b]);
    if (in->c == -1) {          /* -x  ==  x * -1 */
        B = box_i((s64)-1);
        opkind = BIN_MUL;
    } else if (in->c == -2) {   /* ~x  ==  -(x + 1) */
        bool lok1 = true;
        SxlValue one = box_i((s64)1);
        SxlValue t = sxl_rt_arith_exact(BIN_ADD, A, one, loc, &lok1);
        if (!lok1) { *ok = false; return 0; }
        SxlValue m1 = box_i((s64)-1);
        A = sxl_rt_arith_exact(BIN_MUL, t, m1, loc, &lok1);
        B = box_i((s64)0);
        opkind = BIN_ADD;
        if (!lok1) { *ok = false; return 0; }
    } else if (PRM(f, in->c)) {
        B = f->ri_promoted[in->c];
    } else {
        B = box_i(f->ri[in->c]);
    }
    bool lok = true;
    SxlValue r = sxl_rt_arith_exact(opkind, A, B, loc, &lok);
    if (!lok) { *ok = false; return 0; }
    if (r.kind == VAL_BIG) {
        vm_prom_set(f, f->n_i64, in->a, r);
    } else if (r.kind == VAL_INT) {
        vm_prom_clear(f, in->a);
        f->ri[in->a] = r.u.i;
    } else {                    /* VAL_FLOAT (e.g. DIV) */
        vm_prom_clear(f, in->a);
        f->rf[in->a] = r.u.f;
    }
    return 1;
}

/* ---- boxing helpers ---- */
static SxlValue box_i(s64 v)   { SxlValue x = {0}; x.kind = VAL_INT;   x.u.i = v; return x; }
static SxlValue box_f(f64 v)   { SxlValue x = {0}; x.kind = VAL_FLOAT; x.u.f = v; return x; }

static bool unbox_i(SxlValue v, s64 *out) {
    if (v.kind == VAL_INT)  { *out = v.u.i; return true; }
    if (v.kind == VAL_BOOL) { *out = (s64)v.u.b; return true; }
    return false;
}
static bool unbox_f(SxlValue v, f64 *out) {
    if (v.kind == VAL_FLOAT) { *out = v.u.f; return true; }
    if (v.kind == VAL_INT)   { *out = (f64)v.u.i; return true; }
    if (v.kind == VAL_BOOL)  { *out = (f64)v.u.b; return true; }
    return false;
}


/* v1.34.0: UTF-8 string helpers - len()/indexing count CODE POINTS like
 * Python, not bytes (fast path: pure-ASCII strings keep O(1)/byte math). */
static size_t sxl_u8char_count(const char *s, size_t n) {
    size_t cnt = 0;
    for (size_t i = 0; i < n; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) cnt++;
    return cnt;
}
static size_t sxl_u8char_off(const char *s, size_t n, size_t idx) {
    size_t cnt = 0;
    for (size_t i = 0; i < n; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) { if (cnt == idx) return i; cnt++; }
    }
    return n;
}

/* ---- builtin env for direct builtin calls ---- */
static SxlEnv *g_benv;
static SxlEnv *builtin_env(SxlScope *globals) {
    if (!g_benv) {
        g_benv = calloc(1, sizeof(SxlEnv));
        g_benv->locals = globals;   /* borrowed; builtins rarely use it */
    }
    return g_benv;
}

/* Exported for the JIT's OP_CALL_BUILTIN helper (v1.11.0). */
SxlEnv *sxl_vm_builtin_env(SxlScope *globals) {
    return builtin_env(globals);
}

/* ---- one-instruction interpreter ----
 * Executes exactly the instruction at pc. Returns the next pc (>= 0),
 * SXL_VM_DONE when the instruction returned from the function (*result
 * holds the boxed return value), or -1 on error (*ok was set false and the
 * error reported). This is the single source of IR execution semantics;
 * both the interpreter loop below and the JIT's sxl_jit_step use it. */
#define SXL_VM_DONE (-2)

static unsigned long long g_opstats[256];
static int g_opstats_on = -1;
static void opstats_dump(void) {
    static const char *names[] = {
        "LDC_I","LDC_F","LDC_OBJ","MOV","BOX","UNBOX","BOX_RELEASE","?7",
        "ADD_I","SUB_I","MUL_I","DIV_I","FLOORDIV_I","MOD_I","POW_I","AND_I",
        "OR_I","XOR_I","SHL_I","SHR_I","NEG_I","BITNOT_I","?22","?23",
        "ADD_F","SUB_F","MUL_F","DIV_F","FLOORDIV_F","MOD_F","POW_F","NEG_F",
        "I2F","F2I","?34","?35","EQ_I","NE_I","LT_I","GT_I",
        "LE_I","GE_I","EQ_F","NE_F","LT_F","GT_F","LE_F","GE_F",
        "CMP_OBJ","?49","JMP","JMPIF","JMPIFNOT","?53","?54","?55",
        "BIN_DYN","UN_DYN","TRUTHY","?59","?60","?61","?62","?63",
        "CALL_USER","CALL_BUILTIN","CALL_GNAME","CALL_DYN","CALL_METHOD","?69","APPEND","?71",
        "?72","?73","INDEX_DYN","SET_INDEX_DYN","?76","?77","?78","?79",
        "GET_LIST_I","GET_LIST_F","GET_LIST_O","SET_LIST_I","SET_LIST_F","SET_LIST_O","GET_STRCHAR","LEN",
        "BUILD_LIST","PRINT","?90","?91","GET_ATTR","SET_ATTR","?94","?95",
        "ITER_SEQ","?97","BUILD_DICT","BUILD_SET","SET_ADDV","?101","?102","?103",
        "NEW_CELL","CELL_GET","CELL_SET","MAKE_FUNC","?108","?109","?110","?111",
        "NEW_CLASS","ADD_METHOD","INHERIT","IN_OP","BUILD_TUPLE","IMPORT","UNPACKCHK","SLICE",
        "TRY_PUSH","TRY_POP","LIST_HDR","GET_LIST_IC","?124","?125","?126","?127",
    };
    unsigned long long total = 0;
    for (int i = 0; i < 256; i++) total += g_opstats[i];
    fprintf(stderr, "== opcode mix, total %llu ==\n", (unsigned long long)total);
    for (int i = 0; i < (int)(sizeof(names)/sizeof(names[0])); i++) {
        if (g_opstats[i]) {
            const char *nm = (i < 128 && names[i]) ? names[i] : "?";
            fprintf(stderr, "%-14s %12llu  %5.1f%%\n", nm, (unsigned long long)g_opstats[i],
                    100.0 * g_opstats[i] / (double)(total ? total : 1));
        }
    }
}
static int vm_step(VmFrame *f, IrFunc *fn, int pc, SxlScope *globals,
                   SxlEnv *benv, SxlValue **argbuf, int *argbuf_cap,
                   SxlLoc loc, bool *ok, SxlValue *result) {
    IrInstr *in = &fn->code[pc];
    if (g_opstats_on < 0) {
        g_opstats_on = getenv("SXL_OPSTATS") ? 1 : 0;
        if (g_opstats_on) atexit(opstats_dump);
    }
    if (g_opstats_on) {
        g_opstats[in->op & 255]++;
        { static int trace_n = 0;
          if (trace_n < 12 && in->op != 7 && in->op != 33 && in->op != 44 && in->op != 46) {
            fprintf(stderr, "step[%d] pc=%d op=%d %s\n", trace_n++, pc, in->op, ir_opname(in->op)); } }
    }

    #define ARGV(base, cnt) ((*argbuf_cap < (cnt) ? (*argbuf_cap = (cnt), \
        *argbuf = realloc(*argbuf, *argbuf_cap * sizeof(SxlValue))) : *argbuf, \
        (memcpy(*argbuf, &f->ro[base], (cnt) * sizeof(SxlValue)), *argbuf)))

    switch (in->op) {

    /* ---- constants & moves ---- */
    case OP_LDC_I:   f->ri[in->a] = in->imm; return pc + 1;
    case OP_LDC_F:   f->rf[in->a] = in->fimm; return pc + 1;
    case OP_LDC_OBJ: frame_load_obj(f, in->a, fn->consts[in->b]); return pc + 1;
    case OP_MOV:
        if (in->k == RK_OBJ) frame_set_obj(f, in->a, sxl_rt_retain(f->ro[in->b]));
        else if (in->k == RK_F64) f->rf[in->a] = f->rf[in->b];
        else if (PRM(f, in->b)) {   /* v1.40.0: promote-aware move */
            SxlValue v = f->ri_promoted[in->b];
            vm_prom_set(f, fn->n_i64, in->a, sxl_rt_retain(v));
        }
        else { f->ri[in->a] = f->ri[in->b]; vm_prom_clear(f, in->a); }
        return pc + 1;
    case OP_BOX: case OP_BOX_RELEASE: {
        SxlValue b;
        if (in->k == RK_F64) b = box_f(f->rf[in->b]);
        else if (in->k == RK_I64) {
            if (PRM(f, in->b))   /* v1.40.0: box the promoted bigint */
                b = sxl_rt_retain(f->ri_promoted[in->b]);
            /* v1.19.0: imm=1 marks a bool-sourced box (comparison/unary-not
             * fed into print/str/literal-element formatting) - the
             * evaluator's reference value is the REAL bool ("True"/"False");
             * boxing VAL_INT printed 1/0. Precedent: OP_IN_OP (v1.14). */
            else b = in->imm == 1 ? make_bool_exported(f->ri[in->b] != 0)
                             : box_i(f->ri[in->b]);
        }
        else b = sxl_rt_retain(f->ro[in->b]);
        frame_set_obj(f, in->a, b);
        return pc + 1; }
    case OP_UNBOX:
        if (in->k == RK_F64) { if (!unbox_f(f->ro[in->b], &f->rf[in->a])) {
            sxl_rt_error(loc, "type error: expected number, line %d", in->line);
            *ok = false; return -1; } }
        else {
            /* v1.40.0: a bigint source promotes the destination register
             * instead of raising - exact values flow into typed slots */
            if (f->ro[in->b].kind == VAL_BIG) {
                vm_prom_set(f, fn->n_i64, in->a, sxl_rt_retain(f->ro[in->b]));
                return pc + 1;
            }
            if (!unbox_i(f->ro[in->b], &f->ri[in->a])) {
            sxl_rt_error(loc, "type error: expected integer, line %d", in->line);
            *ok = false; return -1; }
            vm_prom_clear(f, in->a);
        }
        return pc + 1;

    /* ---- integer arithmetic ----
     * v1.40.0: silent wrap is gone. On overflow (or a promoted operand)
     * the op is re-computed EXACTLY via bigint arithmetic and the result
     * lands in the register it belongs to; execution continues at pc+1.
     * No call is re-executed - side effects happen exactly once. */
    #define IOP(expr) do { f->ri[in->a] = (expr); vm_prom_clear(f, in->a); return pc + 1; } while (0)
    #define IOPX(opk) do { if (!sxl_vm_iop_exact(f, in, (opk), loc, ok)) return -1; return pc + 1; } while (0)
    #define IOPP(opk) do { if (PRM(f, in->b) || PRM(f, in->c)) IOPX(opk); } while (0)
    case OP_ADD_I: {
        IOPP(BIN_ADD);
        s64 r;
        if (__builtin_add_overflow(f->ri[in->b], f->ri[in->c], &r)) IOPX(BIN_ADD);
        IOP(r);
    }
    case OP_SUB_I: {
        IOPP(BIN_SUB);
        s64 r;
        if (__builtin_sub_overflow(f->ri[in->b], f->ri[in->c], &r)) IOPX(BIN_SUB);
        IOP(r);
    }
    case OP_MUL_I: {
        IOPP(BIN_MUL);
        s64 r;
        if (__builtin_mul_overflow(f->ri[in->b], f->ri[in->c], &r)) IOPX(BIN_MUL);
        IOP(r);
    }
    case OP_DIV_I:
        if (f->ri[in->c] == 0 && !PRM(f, in->b)) { sxl_rt_error(loc, "Division by zero, line %d", in->line); *ok = false; return -1; }
        if (PRM(f, in->b) || PRM(f, in->c)) {   /* v1.40.0: exact, may raise on 0 */
            SxlValue A = PRM(f, in->b) ? f->ri_promoted[in->b] : box_i(f->ri[in->b]);
            SxlValue B = PRM(f, in->c) ? f->ri_promoted[in->c] : box_i(f->ri[in->c]);
            bool lok = true;
            SxlValue r = sxl_rt_arith_exact(BIN_DIV, A, B, loc, &lok);
            if (!lok) { *ok = false; return -1; }
            f->rf[in->a] = r.u.f;
            return pc + 1;
        }
        f->rf[in->a] = (f64)f->ri[in->b] / (f64)f->ri[in->c]; return pc + 1;
    case OP_FLOORDIV_I:
        IOPP(BIN_FLOORDIV);
        if (f->ri[in->c] == 0) { sxl_rt_error(loc, "Integer division by zero, line %d", in->line); *ok = false; return -1; }
        if (f->ri[in->c] == -1 && f->ri[in->b] == INT64_MIN) IOPX(BIN_FLOORDIV);   /* v1.39.0: exact 2**63 */
        IOP(f->ri[in->b] / f->ri[in->c]);
    case OP_MOD_I: {
        IOPP(BIN_MOD);
        s64 y = f->ri[in->c];
        if (y == 0) { sxl_rt_error(loc, "Modulo by zero, line %d", in->line); *ok = false; return -1; }
        if (y == -1) IOP((s64)0);   /* C idiv would SIGFPE */
        s64 r = f->ri[in->b] % y;
        if (r != 0 && ((r < 0) != (y < 0))) r += y;
        IOP(r); }
    case OP_POW_I: {
        /* v1.34.0: exact integer pow with overflow detection - double pow()
         * rounded 2**100 silently. v1.40.0: overflow promotes in place. */
        IOPP(BIN_POW);
        s64 base = f->ri[in->b], ey = f->ri[in->c];
        if (ey < 0) { f->rf[in->a] = pow((double)base, (double)ey); return pc + 1; }
        if (ey > 64) IOPX(BIN_POW);
        unsigned long long acc = 1, b = (unsigned long long)(base < 0 ? -(unsigned long long)base : (unsigned long long)base);
        bool neg = (base < 0) && (ey % 2 == 1);
        for (s64 k = 0; k < ey; k++) {
            unsigned long long ov = 0;
            if (__builtin_mul_overflow(acc, b, &ov)) IOPX(BIN_POW);
            acc = ov;
        }
        if (acc > 0x7fffffffffffffffULL && !(neg && acc == 0x8000000000000000ULL)) IOPX(BIN_POW);
        IOP(neg ? -(s64)acc : (s64)acc);
    }
    case OP_AND_I: IOPP(BIN_AND); IOP(f->ri[in->b] & f->ri[in->c]);
    case OP_OR_I:  IOPP(BIN_OR);  IOP(f->ri[in->b] | f->ri[in->c]);
    case OP_XOR_I: IOPP(BIN_XOR); IOP(f->ri[in->b] ^ f->ri[in->c]);
    case OP_SHL_I: {
        IOPP(BIN_SHL);
        s64 y = f->ri[in->c];
        if (y < 0) { sxl_rt_error(loc, "Negative shift count, line %d", in->line); *ok = false; return -1; }
        s64 r;
        if (y >= 64 || __builtin_mul_overflow(f->ri[in->b], (s64)1 << y, &r)) IOPX(BIN_SHL);
        IOP(r);
    }
    case OP_SHR_I: {
        IOPP(BIN_SHR);
        s64 y = f->ri[in->c];
        if (y < 0) { sxl_rt_error(loc, "Negative shift count, line %d", in->line); *ok = false; return -1; }
        if (y >= 64) IOP(f->ri[in->b] < 0 ? (s64)-1 : (s64)0);
        IOP(f->ri[in->b] >> y);
    }
    case OP_NEG_I: {
        if (PRM(f, in->b) || f->ri[in->b] == INT64_MIN) {
            IrInstr u = *in; u.c = -1;                       /* c == -1: negate */
            if (!sxl_vm_iop_exact(f, &u, BIN_MUL, loc, ok)) return -1;
            return pc + 1;
        }
        IOP(-f->ri[in->b]);
    }
    case OP_BITNOT_I:
        if (PRM(f, in->b)) {
            IrInstr u = *in; u.c = -2;                       /* c == -2: ~x = -(x+1) */
            if (!sxl_vm_iop_exact(f, &u, BIN_ADD, loc, ok)) return -1;
            return pc + 1;
        }
        IOP(~f->ri[in->b]);

    /* ---- float arithmetic ---- */
    #define FOP(expr) do { f->rf[in->a] = (expr); return pc + 1; } while (0)
    case OP_ADD_F: FOP(f->rf[in->b] + f->rf[in->c]);
    case OP_SUB_F: FOP(f->rf[in->b] - f->rf[in->c]);
    case OP_MUL_F: FOP(f->rf[in->b] * f->rf[in->c]);
    case OP_DIV_F:
        if (f->rf[in->c] == 0.0) { sxl_rt_error(loc, "Division by zero, line %d", in->line); *ok = false; return -1; }
        FOP(f->rf[in->b] / f->rf[in->c]);
    case OP_FLOORDIV_F: FOP(floor(f->rf[in->b] / f->rf[in->c]));
    case OP_MOD_F: {
        f64 y = f->rf[in->c];
        if (y == 0.0) { sxl_rt_error(loc, "Modulo by zero, line %d", in->line); *ok = false; return -1; }
        f64 r = fmod(f->rf[in->b], y);
        if (r != 0 && ((r < 0) != (y < 0))) r += y;
        FOP(r); }
    case OP_POW_F: FOP(pow(f->rf[in->b], f->rf[in->c]));
    case OP_NEG_F: FOP(-f->rf[in->b]);

    /* ---- conversions ---- */
    case OP_I2F:
        if (PRM(f, in->b)) f->rf[in->a] = sxl_big_to_f64(f->ri_promoted[in->b]);   /* v1.40.0 */
        else f->rf[in->a] = (f64)f->ri[in->b];
        return pc + 1;
    case OP_F2I: f->ri[in->a] = (s64)f->rf[in->b]; return pc + 1;

    /* ---- comparisons ---- */
    #define CIOP(expr) do { f->ri[in->a] = (expr); vm_prom_clear(f, in->a); return pc + 1; } while (0)
    #define CIOPP(cmpop) do { \
        if (PRM(f, in->b) || PRM(f, in->c)) { \
            SxlValue A = PRM(f, in->b) ? f->ri_promoted[in->b] : box_i(f->ri[in->b]); \
            SxlValue B = PRM(f, in->c) ? f->ri_promoted[in->c] : box_i(f->ri[in->c]); \
            int cr = sxl_big_cmp(A, B); \
            f->ri[in->a] = (cr cmpop 0); vm_prom_clear(f, in->a); return pc + 1; \
        } \
    } while (0)
    case OP_EQ_I: CIOPP(==); CIOP(f->ri[in->b] == f->ri[in->c]);
    case OP_NE_I: CIOPP(!=); CIOP(f->ri[in->b] != f->ri[in->c]);
    case OP_LT_I: CIOPP(<); env_flags_once(); if (g_ef_vmtrace) fprintf(stderr, "[vm] pc=%d LT ri[%d]=%lld < ri[%d]=%lld\n", pc, in->b, (long long)f->ri[in->b], in->c, (long long)f->ri[in->c]); CIOP(f->ri[in->b] <  f->ri[in->c]);
    case OP_GT_I: CIOPP(>); CIOP(f->ri[in->b] >  f->ri[in->c]);
    case OP_LE_I: CIOPP(<=); CIOP(f->ri[in->b] <= f->ri[in->c]);
    case OP_GE_I: CIOPP(>=); CIOP(f->ri[in->b] >= f->ri[in->c]);
    case OP_EQ_F: CIOP(f->rf[in->b] == f->rf[in->c]);
    case OP_NE_F: CIOP(f->rf[in->b] != f->rf[in->c]);
    case OP_LT_F: CIOP(f->rf[in->b] <  f->rf[in->c]);
    case OP_GT_F: CIOP(f->rf[in->b] >  f->rf[in->c]);
    case OP_LE_F: CIOP(f->rf[in->b] <= f->rf[in->c]);
    case OP_GE_F: CIOP(f->rf[in->b] >= f->rf[in->c]);
    case OP_CMP_OBJ: {
        /* a(I64) = compare(ro[b] op ro[c]); imm = CmpOpKind */
        s64 r = 0;
        switch (in->imm) {
            case 0: r = sxl_rt_equals(f->ro[in->b], f->ro[in->c]); break;               /* == */
            case 1: r = !sxl_rt_equals(f->ro[in->b], f->ro[in->c]); break;              /* != */
            case 2: case 3: case 4: case 5: {                                          /* < > <= >= */
                bool cok = true;
                int cv = sxl_rt_cmp(f->ro[in->b], f->ro[in->c], &cok);
                if (!cok) { *ok = false; return -1; }
                r = in->imm == 2 ? cv <  0
                  : in->imm == 3 ? cv >  0
                  : in->imm == 4 ? cv <= 0
                  :                cv >= 0;
                break; }
            case 8: r = f->ro[in->b].u.obj == f->ro[in->c].u.obj; break;                 /* is */
            case 9: r = f->ro[in->b].u.obj != f->ro[in->c].u.obj; break;                 /* is not */
            default:
                sxl_rt_error(loc, "unsupported comparison, line %d", in->line);
                *ok = false; return -1;
        }
        f->ri[in->a] = r; return pc + 1; }

    /* ---- control flow ---- */
    /* v1.13.0 Phase D: backward jumps are loop back-edges. A function
     * whose LOOP is hot must promote even if it is called only once
     * (sum(n) runs 50M iterations inside one call), so each back-edge
     * adds SXL_JIT_BACKEDGE_WEIGHT to the same hot counter the promotion
     * threshold reads - with weight 8, six iterations cross 48. */
    case OP_JMP:
        if (in->imm <= pc) fn->hot_calls += SXL_JIT_BACKEDGE_WEIGHT;
        return (int)in->imm;
    case OP_JMPIF:
        if (PRM(f, in->a) || f->ri[in->a]) {   /* v1.40.0: bigint is truthy */
            if (in->imm <= pc) fn->hot_calls += SXL_JIT_BACKEDGE_WEIGHT;
            return (int)in->imm;
        }
        return pc + 1;
    case OP_JMPIFNOT:
        if (!PRM(f, in->a) && !f->ri[in->a]) {
            if (in->imm <= pc) fn->hot_calls += SXL_JIT_BACKEDGE_WEIGHT;
            return (int)in->imm;
        }
        return pc + 1;

    /* ---- dynamic arithmetic ---- */
    case OP_BIN_DYN: {
        SxlValue l = f->ro[in->b], r = f->ro[in->c];
        bool aok = true;
        SxlValue out = sxl_rt_arith((int)in->imm, l, r, loc, &aok);
        if (!aok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, out);
        return pc + 1; }
    case OP_UN_DYN: {
        bool aok = true;
        SxlValue out = sxl_rt_unary((int)in->imm, f->ro[in->b], loc, &aok);
        if (!aok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, out);
        return pc + 1; }
    case OP_TRUTHY: {
        bool t = sxl_rt_truthy(f->ro[in->b]);
        f->ri[in->a] = t ? 1 : 0;
        return pc + 1; }

    /* ---- calls: a=dst, b=selector, c=argc, d=argbase ---- */
    case OP_CALL_USER: {
        IrFunc *callee = (in->b >= 0 && in->b < g_fn_count) ? g_funcs[in->b] : NULL;
        if (!callee) { sxl_rt_error(loc, "call to unknown function, line %d", in->line); *ok = false; return -1; }
        g_stat_vm_calls++;
        bool cok = true;
        SxlValue r = sxl_vm_call(callee, &f->ro[in->imm], in->c, globals, loc, &cok);
        if (!cok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, r);
        return pc + 1; }
    case OP_CALL_BUILTIN: {
        bool cok = true;
        int cnt = in->c;
        SxlValue *av = ARGV((s32)in->imm, cnt);
        SxlValue r = fn->builtins[in->b].fn(benv, av, cnt, NULL, 0, &cok);
        if (!cok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, r);
        return pc + 1; }
    case OP_CALL_GNAME: {
        const char *nm = fn->names[in->b];
        IrFunc *callee = sxl_vm_registry_lookup(nm);
        bool cok = true;
        SxlValue r;
        if (callee) {
            g_stat_vm_calls++;
            r = sxl_vm_call(callee, &f->ro[in->imm], in->c, globals, loc, &cok);
        } else {
            g_stat_dyn_calls++;
            SxlValue callee_v;
            if (!sxl_rt_global_get(globals, nm, &callee_v)) {
                sxl_rt_error_t(loc, "NameError", "Undefined variable: %s, line %d", nm, in->line);
                *ok = false; return -1;
            }
            callee_v = sxl_rt_retain(callee_v);   /* scope_get is borrowed; the
                                                     release below must pair with
                                                     OUR own ref (fixed in v1.12.0:
                                                     this released the scope's ref
                                                     and freed builtins) */
            int cnt = in->c;
            SxlValue *av = ARGV((s32)in->imm, cnt);
            r = sxl_rt_call_value(globals, callee_v, av, cnt, loc, &cok);
            sxl_rt_release(callee_v);
        }
        if (!cok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, r);
        return pc + 1; }
    case OP_CALL_DYN: {
        g_stat_dyn_calls++;
        bool cok = true;
        int cnt = in->c;
        SxlValue *av = ARGV((s32)in->imm, cnt);
        SxlValue r = sxl_rt_call_value(globals, f->ro[in->b], av, cnt, loc, &cok);
        if (!cok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, r);
        return pc + 1; }
    case OP_APPEND:
        sxl_rt_list_push(f->ro[in->a], f->ro[in->b]);
        return pc + 1;

    /* ---- returns ---- */
    case OP_RET:
        if (in->k == IR_RET_NONE) { result->kind = VAL_NONE; }
        else if (in->k == RK_F64) *result = box_f(f->rf[in->a]);
        else if (in->k == RK_I64) {
            if (PRM(f, in->a)) {   /* v1.40.0: bigint return */
                *result = f->ri_promoted[in->a];
                sxl_rt_retain(*result);
            } else *result = box_i(f->ri[in->a]);
        }
        /* OBJ return: ownership transfer (Phase 4 native refcounting).
         * The frame's own reference becomes the result - the register is
         * cleared to NONE so frame_free's release becomes a no-op. Saves
         * one retain+release pair per object return; the refcount is
         * unchanged, only its ownership moves from the frame to the
         * caller. */
        else { *result = f->ro[in->a]; f->ro[in->a].kind = VAL_NONE; }
        return SXL_VM_DONE;

    /* ---- globals ---- */
    case OP_GET_GLOBAL: {
        SxlValue v;
        if (!sxl_rt_global_get(globals, fn->names[in->b], &v)) {
            sxl_rt_error(loc, "Undefined variable: %s, line %d", fn->names[in->b], in->line);
            *ok = false; return -1;
        }
        frame_set_obj(f, in->a, sxl_rt_retain(v));
        return pc + 1; }
    case OP_SET_GLOBAL:
        sxl_rt_global_set(globals, fn->names[in->b], f->ro[in->a]);
        return pc + 1;

    /* ---- v1.13.0 Phase B: attributes (exact evaluator semantics; the
     * logic lives in eval.c where the object/scope internals are visible) ---- */
    case OP_GET_ATTR: {
        SxlValue out;
        if (!sxl_rt_attr_get(f->ro[in->b], fn->names[in->c], &out)) {
            sxl_rt_error(loc, "Object has no attribute '%s'", fn->names[in->c]);
            *ok = false; return -1;
        }
        frame_set_obj(f, in->a, out);
        return pc + 1; }
    case OP_SET_ATTR: {
        if (!sxl_rt_attr_set(f->ro[in->a], fn->names[in->b], f->ro[in->c])) {
            sxl_rt_error(loc, "Attribute assignment on non-instance");
            *ok = false; return -1;
        }
        return pc + 1; }
    case OP_ITER_SEQ: {
        SxlValue out = sxl_rt_iter_seq(f->ro[in->b], loc, ok);
        if (!*ok) return -1;
        frame_set_obj(f, in->a, out);
        return pc + 1; }
    case OP_BUILD_DICT: {
        SxlValue d = sxl_rt_new_dict();
        for (s32 i = 0; i < in->c; i++)
            sxl_rt_dict_put(d, f->ro[in->b + 2 * i], f->ro[in->b + 2 * i + 1]);
        frame_set_obj(f, in->a, d);
        return pc + 1; }
    case OP_BUILD_SET: {
        SxlValue s = sxl_rt_new_set();
        for (s32 i = 0; i < in->c; i++)
            sxl_rt_set_add(s, f->ro[in->b + i]);
        frame_set_obj(f, in->a, s);
        return pc + 1; }
    case OP_BUILD_TUPLE: {
        SxlValue out = sxl_rt_new_list();
        for (s32 i = 0; i < in->c; i++)
            sxl_rt_list_push(out, f->ro[in->b + i]);
        out.kind = VAL_TUPLE;
        frame_set_obj(f, in->a, out);
        return pc + 1; }
    case OP_SET_ADDV:
        sxl_rt_set_add(f->ro[in->a], f->ro[in->b]);
        return pc + 1;

    /* ---- v1.14.0 Phase B: closures (cells = 1-element LIST values) ---- */
    case OP_NEW_CELL: {
        SxlValue cell = sxl_rt_new_list();
        sxl_rt_list_push(cell, f->ro[in->b]);
        frame_set_obj(f, in->a, cell);
        return pc + 1; }
    case OP_CELL_GET:
        frame_set_obj(f, in->a, sxl_rt_retain(f->ro[in->b].u.obj->list[0]));
        return pc + 1;
    case OP_CELL_SET: {
        SxlObject *cell = f->ro[in->a].u.obj;
        sxl_rt_release(cell->list[0]);
        cell->list[0] = sxl_rt_retain(f->ro[in->b]);
        return pc + 1; }
    case OP_MAKE_FUNC: {
        SxlValue fv = sxl_rt_make_func_value(g_ir_registry[in->b], globals,
                                             &f->ro[in->imm], in->c);
        frame_set_obj(f, in->a, fv);
        return pc + 1; }
    case OP_NEW_CLASS: {
        SxlValue cv = sxl_rt_new_class(globals, fn->names[in->b]);
        frame_set_obj(f, in->a, cv);
        return pc + 1; }
    case OP_ADD_METHOD:
        sxl_rt_class_add_method(f->ro[in->a], fn->names[in->b], f->ro[in->c]);
        return pc + 1;
    case OP_INHERIT:
        sxl_rt_class_inherit(f->ro[in->a], f->ro[in->b]);
        return pc + 1;
    case OP_UNPACKCHK:
        sxl_rt_unpack_check(f->ro[in->b], (sxl_i64)in->a, loc, ok);
        if (!*ok) return -1;
        return pc + 1;
    case OP_IMPORT: {
        bool iok = true;
        SxlValue mv = sxl_rt_import(fn->names[in->b], loc, &iok);
        if (!iok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, mv);
        return pc + 1; }
    case OP_IN_OP: {
        /* v1.14.0: the result is a REAL bool (VAL_BOOL) - boxing the I64
         * flag made print(x in y) print 1 instead of True */
        bool mok = true;
        bool found = sxl_rt_membership(f->ro[in->b], f->ro[in->c], loc, &mok);
        if (!mok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, make_bool_exported(in->imm ? !found : found));
        return pc + 1; }
    case OP_SLICE: {
        int base = in->c;
        bool hs = in->imm & 1, hstop = in->imm & 2, hstep = in->imm & 4;
        /* read the window sequentially - argument evaluation order between
         * the k++ side effects is unspecified in C */
        sxl_i64 sv0 = hs ? f->ri[base] : 0;
        sxl_i64 sv1 = hstop ? f->ri[base + (hs ? 1 : 0)] : 0;
        sxl_i64 sv2 = hstep ? f->ri[base + (hs ? 1 : 0) + (hstop ? 1 : 0)] : 1;
        SxlValue out = sxl_rt_slice(f->ro[in->b], sv0, sv1, sv2,
                                    hs, hstop, hstep, loc, ok);
        if (!*ok) return -1;
        frame_set_obj(f, in->a, out);
        return pc + 1; }
    case OP_CALL_METHOD: {
        /* v1.13.0 Phase B: recv.name(args) - imm packs (name_idx << 20) | argbase */
        const char *m = fn->names[in->imm >> 20];
        int argbase = (int)(in->imm & 0xFFFFF);
        int cnt = in->c;
        SxlValue r = sxl_rt_method_call(f->ro[in->b], m, &f->ro[argbase], cnt, globals, loc, ok);
        if (!*ok) return -1;
        frame_set_obj(f, in->a, r);
        return pc + 1; }

    /* ---- typed list access ---- */
    case OP_GET_LIST_I: case OP_GET_LIST_F: case OP_GET_LIST_O: {
        SxlObject *o = f->ro[in->b].u.obj;
        s64 idx = f->ri[in->c];
        if (f->ro[in->b].kind != VAL_LIST && f->ro[in->b].kind != VAL_TUPLE) {
            sxl_rt_error(loc, "not a list, line %d", in->line); *ok = false; return -1;
        }
        if (idx < 0) idx += (s64)o->list_count;
        if (idx < 0 || (size_t)idx >= o->list_count) {
            sxl_rt_error(loc, "List index out of range: %lld, line %d", (long long)idx, in->line);
            *ok = false; return -1;
        }
        /* v1.19.0-wip Phase D: flat mirror fast path - every element is
         * an int/bool and flat[idx] IS the payload (no kind check, no
         * 16B-stride load). The boxed path below stays for killed or
         * never-mirrored lists. */
        if (in->op == OP_GET_LIST_I && o->flat) { f->ri[in->a] = o->flat[idx]; return pc + 1; }
        SxlValue el = o->list[idx];
        if (in->op == OP_GET_LIST_I) { s64 v; if (!unbox_i(el, &v)) { sxl_rt_error(loc, "list element is not an integer, line %d", in->line); *ok = false; return -1; } f->ri[in->a] = v; }
        else if (in->op == OP_GET_LIST_F) { f64 v; if (!unbox_f(el, &v)) { sxl_rt_error(loc, "list element is not a number, line %d", in->line); *ok = false; return -1; } f->rf[in->a] = v; }
        else frame_set_obj(f, in->a, sxl_rt_retain(el));
        return pc + 1; }
    /* v1.23.0-wip Phase D: hoisted typed-list read chain */
    case OP_LIST_HDR: {
        SxlValue *cv = &f->ro[in->b];
        if (cv->kind != VAL_LIST && cv->kind != VAL_TUPLE) {
            sxl_rt_error(loc, "not a list, line %d", in->line); *ok = false; return -1;
        }
        SxlObject *o = cv->u.obj;
        f->ri[in->a] = (s64)o->list_count;
        f->ri[in->c] = (s64)(intptr_t)o->flat;
        return pc + 1; }
    case OP_GET_LIST_IC: {
        s64 *flat = (s64 *)(intptr_t)f->ri[(s32)(in->imm >> 32)];
        s64 cnt = f->ri[(s32)(in->imm & 0xffffffffLL)];
        s64 idx = f->ri[in->c];
        if (PRM(f, in->c)) {   /* v1.40.0: bigint index is out of range */
            sxl_rt_error(loc, "List index out of range, line %d", in->line);
            *ok = false; return -1;
        }
        if (!flat) {
            /* null-flat fallback through the container - identical
             * semantics to OP_GET_LIST_I's boxed path */
            SxlObject *o = f->ro[in->b].u.obj;
            if (idx < 0) idx += (s64)o->list_count;
            if (idx < 0 || (size_t)idx >= o->list_count) {
                sxl_rt_error(loc, "List index out of range: %lld, line %d", (long long)idx, in->line);
                *ok = false; return -1;
            }
            s64 v; SxlValue el = o->list[idx];
            if (!unbox_i(el, &v)) { sxl_rt_error(loc, "list element is not an integer, line %d", in->line); *ok = false; return -1; }
            f->ri[in->a] = v;
            return pc + 1;
        }
        if (idx < 0) idx += cnt;
        if (idx < 0 || idx >= cnt) {
            sxl_rt_error(loc, "List index out of range: %lld, line %d", (long long)idx, in->line);
            *ok = false; return -1;
        }
        f->ri[in->a] = flat[idx];
        return pc + 1; }
    case OP_SET_LIST_I: case OP_SET_LIST_F: case OP_SET_LIST_O: {
        SxlObject *o = f->ro[in->a].u.obj;
        s64 idx = f->ri[in->b];
        if (idx < 0) idx += (s64)o->list_count;
        if (idx < 0 || (size_t)idx >= o->list_count) {
            sxl_rt_error(loc, "List index out of range: %lld, line %d", (long long)idx, in->line);
            *ok = false; return -1;
        }
        SxlValue nv;
        if (in->op == OP_SET_LIST_I) nv = box_i(f->ri[in->c]);
        else if (in->op == OP_SET_LIST_F) nv = box_f(f->rf[in->c]);
        else nv = sxl_rt_retain(f->ro[in->c]);
        sxl_rt_list_set(f->ro[in->a], idx, nv);
        if (in->op != OP_SET_LIST_O) { /* boxed temp already owned by list_set */ }
        else sxl_rt_release(nv);
        return pc + 1; }
    case OP_GET_STRCHAR: {
        SxlObject *o = f->ro[in->b].u.obj;
        s64 idx = f->ri[in->c];
        s64 nchars = (s64)sxl_u8char_count(o->str, o->str_len);
        if (idx < 0) idx += nchars;
        if (idx < 0 || idx >= nchars) {
            sxl_rt_error(loc, "String index out of range, line %d", in->line);
            *ok = false; return -1;
        }
        size_t off = sxl_u8char_off(o->str, o->str_len, (size_t)idx);
        size_t clen = 1;
        while (off + clen < o->str_len && (((unsigned char)o->str[off + clen] & 0xC0) == 0x80)) clen++;
        char buf[8] = {0};
        memcpy(buf, o->str + off, clen < 8 ? clen : 8);
        frame_set_obj(f, in->a, sxl_rt_make_string(buf, (sxl_u32)clen));
        return pc + 1; }
    case OP_LEN: {
        SxlValue v = f->ro[in->b];
        s64 n = 0;
        if (v.kind == VAL_STRING) n = (s64)sxl_u8char_count(v.u.obj->str, v.u.obj->str_len);
        else if (v.kind == VAL_LIST || v.kind == VAL_TUPLE || v.kind == VAL_SET) n = (s64)v.u.obj->list_count;
        else if (v.kind == VAL_DICT) n = (s64)v.u.obj->key_count;
        else { sxl_rt_error(loc, "len() of unsupported value, line %d", in->line); *ok = false; return -1; }
        f->ri[in->a] = n; return pc + 1; }
    case OP_INDEX_DYN: {
        bool aok = true;
        SxlValue out = sxl_rt_index(f->ro[in->b], f->ro[in->c], loc, &aok);
        if (!aok) { *ok = false; return -1; }
        frame_set_obj(f, in->a, out);
        return pc + 1; }
    case OP_SET_INDEX_DYN: {
        bool aok = true;
        sxl_rt_set_index(f->ro[in->a], f->ro[in->b], f->ro[in->c], loc, &aok);
        if (!aok) { *ok = false; return -1; }
        return pc + 1; }
    case OP_BUILD_LIST: {
        SxlValue lst = sxl_rt_make_list();
        for (s32 i = 0; i < in->c; i++) sxl_rt_list_push(lst, f->ro[in->b + i]);
        frame_set_obj(f, in->a, lst);
        return pc + 1; }
    case OP_PRINT: {
        char *out = NULL; size_t l = 0, c = 0;
        sxl_value_str(f->ro[in->a], &out, &l, &c, false);
        sxl_outbuf_write(out, l);
        sxl_outbuf_write("\n", 1);
        free(out);
        return pc + 1; }

    /* v1.15.0 Phase B3: try/except unwinding (interpreter only) */
    case OP_TRY_PUSH:
        if (f->try_n >= (s32)(sizeof(f->try_stack) / sizeof(f->try_stack[0]))) {
            sxl_rt_error(loc, "try blocks nested too deeply, line %d", in->line);
            *ok = false; return -1;
        }
        f->try_stack[f->try_n++] = (s32)in->imm;
        return pc + 1;
    case OP_TRY_POP:
        if (f->try_n > 0) f->try_n--;
        return pc + 1;

    default:
        sxl_rt_error(loc, "internal: unknown opcode %d", in->op);
        *ok = false;
        return -1;
    }
    #undef ARGV
    #undef IOP
    #undef FOP
    #undef CIOP
}

/* ---- the interpreter loop ---- */
#ifdef __GNUC__
/* v1.11.0: the interpreter loop below calls vm_step once per instruction;
 * flattening inlines the whole switch into sxl_vm_call so the hot
 * dispatch runs as one function instead of a C call per op (~1.3x on
 * call/loop-heavy workloads). The JIT's per-op fallback still calls the
 * standalone vm_step, whose semantics are unchanged. */
__attribute__((flatten))
#endif
#ifdef __SANITIZE_ADDRESS__
/* v1.12.0: the AOT boot enters user code through this function; ASan's
 * stack instrumentation around the (hand-encoded) JIT call sites corrupts
 * its frame setup when the generated code recurses back into it. The
 * frame machinery is exercised by hand-written C only, so running it
 * uninstrumented under ASan keeps the sweep meaningful for everything
 * else (payload parse, registry rebuild, relocation, value runtime). */
__attribute__((no_sanitize("address")))
#endif
/* v1.16.0 FIX: the IR builder assigns param slots PER KIND in discovery
 * order (the i-th typed param -> ri[i], the i-th obj param -> ro[i]);
 * locals take the later indices. Binding args by PARAM ORDER instead
 * silently corrupted every function whose typed param follows an obj
 * param (def m1(m: list, k: i64): k landed in ri[1] while the body read
 * ri[0]). */
static s32 param_slot_of(IrFunc *fn, s32 p, IrRegKind k) {
    s32 c = 0;
    for (s32 q = 0; q < p; q++) if (fn->param_kinds[q] == k) c++;
    return c;
}

/* v1.37.0: recursion depth guard wrapper - each VM user call recurses in
 * C (sxl_vm_call -> vm_exec -> OP_CALL_USER -> sxl_vm_call), so unbounded
 * SXL recursion exhausts the machine stack. Same limit as the tree
 * walker: a proper RecursionError instead of a segfault. */
static SxlValue sxl_vm_call_impl(IrFunc *fn, SxlValue *args, int n_args,
                                 SxlScope *globals, SxlLoc loc, bool *ok);
SxlValue sxl_vm_call(IrFunc *fn, SxlValue *args, int n_args,
                     SxlScope *globals, SxlLoc loc, bool *ok) {
    static __thread int s_vm_depth = 0;
    if (s_vm_depth >= 1500) {
        sxl_rt_error_t(loc, "RecursionError", "maximum recursion depth exceeded (%d)", 1500);
        *ok = false;
        SxlValue none;
        none.kind = VAL_NONE;
        return none;
    }
    s_vm_depth++;
    sxl_outbuf_enter();   /* v1.39.0: VM/JIT output is buffered; a deopted
                           * call's partial output is discarded and the
                           * tree-walker re-emits it */
    SxlValue r = sxl_vm_call_impl(fn, args, n_args, globals, loc, ok);
    s_vm_depth--;
    sxl_outbuf_exit();
    return r;
}

static SxlValue sxl_vm_call_impl(IrFunc *fn, SxlValue *args, int n_args,
                                 SxlScope *globals, SxlLoc loc, bool *ok) {
    /* Phase 4 (v1.10.0): with --arena, every VM call gets a scratch-arena
     * scope; list/dict backing arrays built during the call are reclaimed
     * in one shot at leave (escaping objects are evacuated to the heap). */
    sxl_rt_arena_enter();
    env_flags_once();
    if (g_ef_vmsp)
        fprintf(stderr, "[vmsp] %s entry rbp=%p\n", fn->name, __builtin_frame_address(0));
    size_t need = (size_t)(fn->n_i64 ? fn->n_i64 : 1) * sizeof(s64)
                + (size_t)(fn->n_f64 ? fn->n_f64 : 1) * sizeof(f64)
                + (size_t)(fn->n_obj  ? fn->n_obj  : 1) * sizeof(SxlValue);
    char *base = frame_acquire(need);
    VmFrame f;
    f.loc = &loc;
    f.ok  = ok;
    f.ri_promoted = NULL;   /* v1.40.0: lazily allocated on first promote */
    f.resume_pc = -1;
    f.n_i64 = fn->n_i64;
    f.n_promoted = 0;
    f.globals = globals;   /* v1.15.0 Phase C: call sites load it from here */
    f.ri = (s64 *)base;
    f.rf = (f64 *)(base + (size_t)(fn->n_i64 ? fn->n_i64 : 1) * sizeof(s64));
    f.ro = (SxlValue *)(base + (size_t)(fn->n_i64 ? fn->n_i64 : 1) * sizeof(s64)
                              + (size_t)(fn->n_f64 ? fn->n_f64 : 1) * sizeof(f64));
    for (s32 i = 0; i < fn->n_i64; i++) f.ri[i] = 0;
    for (s32 i = 0; i < fn->n_f64; i++) f.rf[i] = 0;
    for (s32 i = 0; i < fn->n_obj;  i++) { f.ro[i].kind = VAL_NONE; }
    for (s32 i = 0; i < fn->n_const_i; i++) f.ri[fn->const_i_regs[i]] = fn->const_i_vals[i];

    /* v1.14.0: default parameters - missing trailing REAL params take
     * the declared defaults (capture cells are always caller-supplied);
     * a missing param WITHOUT a default errors exactly like the
     * evaluator's missing-argument path */
    {
        s32 n_real = fn->n_params - (fn->n_caps > 0 ? fn->n_caps : 0);
        for (s32 p = n_args; p < n_real; p++) {
            if (!fn->param_has_default || !fn->param_has_default[p]) {
                sxl_rt_error(loc, "missing argument %d in call to %s", p + 1, fn->name ? fn->name : "?");
                *ok = false;
                frame_free(&f, fn, base); sxl_rt_arena_leave();
                return box_i(0);
            }
            switch (fn->param_kinds[p]) {
                case RK_I64: { s64 dv; if (!unbox_i(fn->param_defaults[p], &dv)) {
                    sxl_rt_error(loc, "bad integer default for argument %d", p + 1);
                    *ok = false; frame_free(&f, fn, base); sxl_rt_arena_leave(); return box_i(0); }
                    f.ri[param_slot_of(fn, p, RK_I64)] = dv; break; }
                case RK_F64: { f64 dv; if (!unbox_f(fn->param_defaults[p], &dv)) {
                    sxl_rt_error(loc, "bad numeric default for argument %d", p + 1);
                    *ok = false; frame_free(&f, fn, base); sxl_rt_arena_leave(); return box_f(0); }
                    f.rf[param_slot_of(fn, p, RK_F64)] = dv; break; }
                default: f.ro[param_slot_of(fn, p, RK_OBJ)] = sxl_rt_retain(fn->param_defaults[p]); break;
            }
        }
    }

    /* bind parameters (unboxed when their kind is static) */
    for (s32 p = 0; p < fn->n_params && p < n_args; p++) {
        SxlValue av = args[p];
        switch (fn->param_kinds[p]) {
            case RK_I64: { s64 v; if (!unbox_i(av, &v)) {
                sxl_rt_error(loc, "expected integer argument %d", p + 1);
                *ok = false; frame_free(&f, fn, base); sxl_rt_arena_leave(); return box_i(0); }
                f.ri[param_slot_of(fn, p, RK_I64)] = v; break; }
            case RK_F64: { f64 v; if (!unbox_f(av, &v)) {
                sxl_rt_error(loc, "expected numeric argument %d", p + 1);
                *ok = false; frame_free(&f, fn, base); sxl_rt_arena_leave(); return box_f(0); }
                f.rf[param_slot_of(fn, p, RK_F64)] = v; break; }
            case RK_OBJ: f.ro[param_slot_of(fn, p, RK_OBJ)] = sxl_rt_retain(av); break;
        }
    }

    /* Phase 3 (v1.8.0): if the JIT compiled this function, jump straight
     * into the native code. The JIT'd entry takes the frame, globals, a
     * pointer to loc and the ok ptr; it runs the whole body and returns a
     * boxed result. On return we just release the frame and hand the
     * result back. (v1.9.0: loc is passed by pointer - SxlLoc is a 16-byte
     * struct and passing it by value would eat a second argument register,
     * which the v1.8.0 prologue misaccounted for.) */
    /* v1.24.0-wip: call-count promotion for lazily-tiered functions */
    env_flags_once();
    if (!fn->jit_entry && sxl_jit_enabled && !g_ef_notier) {
        fn->hot_calls++;
        if (fn->hot_calls >= SXL_JIT_HOT_CALLS) {
            if (!g_jit_ctx) g_jit_ctx = sxl_jit_ctx_new();
            sxl_jit_compile(g_jit_ctx, fn);
        }
    }
    SxlValue result = {0}; result.kind = VAL_NONE;
    SxlEnv *benv = builtin_env(globals);
    SxlValue *argbuf = NULL; int argbuf_cap = 0;

    if (fn->jit_entry) {
        SxlJitEntry je = (SxlJitEntry)fn->jit_entry;
        SxlValue r = je(&f, globals, &loc, ok);
        /* v1.40.0: an overflowed native op promoted its register in place
         * and set f.resume_pc - continue THIS activation on the
         * interpreter from that pc. Nothing re-executes; side effects
         * that already ran stay done exactly once. */
        if (f.resume_pc >= 0 && *ok) {
            /* fall through to the interpreter loop below */
        } else {
        /* Release OBJ registers the JIT didn't manage by hand. Every OBJ
         * op the JIT lowers natively mirrors the interpreter's
         * retain/release exactly (via sxl_jit_* helpers), so teardown is
         * the same as the interpreter's: release params, then the rest. */
        env_flags_once();
        if (g_ef_td && (!fn->param_kinds || fn->n_params < 0 || fn->n_params > 64))
            fprintf(stderr, "[td-bad] fn=%p name=%s n_params=%d pk=%p\n",
                    (void*)fn, fn->name ? fn->name : "?", fn->n_params, (void*)fn->param_kinds);
        for (s32 p = 0; p < fn->n_params; p++)
            if (fn->param_kinds[p] == RK_OBJ)
                sxl_rt_release(f.ro[param_slot_of(fn, p, RK_OBJ)]);
        for (s32 i = fn->n_params; i < fn->n_obj; i++) sxl_rt_release(f.ro[i]);
        /* v1.40.0: release any promoted bigints, then recycle the frame */
        if (f.ri_promoted) {
            for (s32 i = 0; i < fn->n_i64; i++)
                if (f.ri_promoted[i].kind == VAL_BIG) sxl_rt_release(f.ri_promoted[i]);
            free(f.ri_promoted);
            f.ri_promoted = NULL;
        }
        frame_recycle(base);
        sxl_rt_arena_leave();
        return r;
        }
    }

    int pc = (f.resume_pc >= 0) ? f.resume_pc : 0;   /* v1.40.0: in-place resume */
    f.resume_pc = -1;
    f.try_n = 0;
    int prev_pc = -1;
    while (pc >= 0 && pc < fn->n_code) {
        prev_pc = pc;
        pc = vm_step(&f, fn, pc, globals, benv, &argbuf, &argbuf_cap,
                     loc, ok, &result);
        if (pc == SXL_VM_DONE) break;
        if (pc < 0) {
            /* v1.15.0 Phase B3: try/except unwinding (unchanged) */
            /* v1.15.0 Phase B3: try/except unwinding. An op failed
             * (*ok false, error pending); when this activation has an
             * active handler, clear the error exactly like the
             * evaluator's handler path and continue at the handler pc.
             * State mutated before the failure stays mutated - the
             * tree-walker behaves the same (its env persists). */
            if (!*ok && f.try_n > 0) {
                s32 hpc = f.try_stack[--f.try_n];
                SxlLoc eloc; char *emsg = NULL;
                if (sxl_error_take(&eloc, &emsg)) free(emsg);
                *ok = true;
                pc = hpc;
                continue;
            }
            break;
        }
        /* v1.24.0-wip OSR: a backward step pumps the tiering heat
         * (vm_step adds the back-edge weight); at the threshold replace
         * the rest of this activation with the native code, entering at
         * the loop header. The header is a JOIN, so the join-unassign
         * discipline guarantees the entered code reloads every value it
         * needs from the frame - and the frame's ri/rf/ro ARE the
         * interpreter's live register files, so the current state carries
         * over untouched. try/except functions never compile, so they
         * keep interpreting (their handler stack is interpreter-owned). */
        /* v1.34.0: OSR is now OPT-IN (SXL_OSR=1). The mid-loop native handoff
         * desynced the compiled code's register model from the interpreter's
         * live frame on several shapes - nested loops that append to a fresh
         * inner list froze the outer loop after two iterations (the
         * range-bound register went stale at the OSR entry), silently
         * returning short lists (matmul, b1). Call-count promotion (whole
         * function native at SXL_JIT_HOT_CALLS) stays on - that path uses
         * the normal entry and is verified by the suite and the matrix.
         * OSR re-enters only after the entry-state discipline is rebuilt. */
        env_flags_once();
        if (pc < prev_pc && pc >= 0 && sxl_jit_enabled &&
            g_ef_osr && fn->hot_calls >= SXL_JIT_HOT_CALLS) {
            if (!fn->jit_entry) {
                if (!g_jit_ctx) g_jit_ctx = sxl_jit_ctx_new();
                sxl_jit_compile(g_jit_ctx, fn);
            }
            s64 osr_off = -1;
            if (fn->jit_entry && fn->osr_stub) {
                for (s32 k = 0; k < fn->n_osr_map; k++)
                    if (fn->osr_map[k].pc == pc) { osr_off = fn->osr_map[k].off; break; }
            }
            if (osr_off >= 0) {
                f.osr_target = (s64)((char *)fn->jit_entry + osr_off);
                SxlJitEntry stub = (SxlJitEntry)fn->osr_stub;
                SxlValue r = stub(&f, globals, &loc, ok);
                /* teardown mirrors the interpreter's own tail exactly -
                 * frame_free releases the register files; the native
                 * path's param/obj releases and frame_recycle do NOT
                 * apply here (the OSR frame came from the interpreter) */
                free(argbuf);
                frame_free(&f, fn, base);
                sxl_rt_arena_leave();
                return r;
            }
        }
    }

    free(argbuf);
    frame_free(&f, fn, base);
    sxl_rt_arena_leave();
    return result;
}

/* ---- JIT per-op fallback (Phase 3 completion, v1.9.0) ----
 * Runs exactly ONE instruction of `fn` at `pc` against the live frame the
 * JIT'd code is executing on, and returns the next pc (-1 on error, with
 * *ok false and the error reported - the JIT'd code then returns
 * immediately). Argument order matches the registers the JIT's emitted
 * fallback sequence sets up: rdi=frame, rsi=fn, rdx=globals, rcx=ok,
 * r8=loc, r9=pc.
 *
 * The static argbuf mirrors what the interpreter loop passes to vm_step;
 * the runtime is single-threaded, like the rest of the VM. */
int sxl_jit_step(SxlVmFrame *frame, IrFunc *fn, SxlScope *globals,
                 bool *ok, SxlLoc *loc, int pc) {
    static SxlValue *argbuf = NULL;
    static int argbuf_cap = 0;
    if (pc < 0 || pc >= fn->n_code) { *ok = false; return -1; }
    SxlValue result = {0}; result.kind = VAL_NONE;
    g_stat_jit_helper_ops++;
    int next = vm_step((VmFrame *)frame, fn, pc, globals,
                       builtin_env(globals), &argbuf, &argbuf_cap,
                       *loc, ok, &result);
    /* A RET can never reach the fallback (it is always lowered natively),
     * but if one ever did, stopping cleanly with the boxed result is not
     * representable through the step interface - treat it as an error-free
     * stop so the JIT returns to the VM. */
    if (next == SXL_VM_DONE) return -1;
    return next;
}

