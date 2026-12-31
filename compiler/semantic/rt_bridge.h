/*
 * SXL - runtime bridge between the IR VM and the tree-walking evaluator.
 *
 * The VM reuses the evaluator's value constructors, refcounting, scope
 * machinery and dynamic-call machinery instead of duplicating them. These
 * functions are implemented in eval.c (where the statics live) and declared
 * here for ir/vm.c and ir/ir_build.c.
 */
#ifndef SXL_RT_BRIDGE_H
#define SXL_RT_BRIDGE_H

#include "eval.h"

/* Builtin calling convention (shared with compiler/ir/ir.h). */
typedef SxlValue (*SxlBuiltinFn)(SxlEnv *env, SxlValue *args, int n_args,
                                 SxlValue *kwargs, int n_kwargs, bool *ok);

/* value constructors (owned results) */
SxlValue sxl_rt_make_string(const char *s, size_t n);
SxlValue sxl_rt_make_list(void);
SxlValue sxl_rt_make_dict(void);

/* refcounting */
SxlValue sxl_rt_retain(SxlValue v);
void     sxl_rt_release(SxlValue v);
extern int sxl_ir_gate_aot_lenient; /* v1.40.0a: set by cmd_build - the
                                     * AOT deopt replays on a FRESH
                                     * evaluator (fresh globals), so
                                     * global-state writes are safe to
                                     * lower there; run/JIT replays in
                                     * the same context and must stay
                                     * strict (globals = side effects) */
int      ir_func_calls_module_attr(AstNode *func_node);
int      ir_func_calls_side_effect(AstNode *func_node, char **names, int n_names);
int      sxl_deopt_requested(void);   /* v1.39.0 */
void     sxl_deopt_clear(void);
void     sxl_deopt_request(void);
void     sxl_outbuf_enter(void);
void     sxl_outbuf_exit(void);
void     sxl_outbuf_write(const char *s, size_t n);

/* lists */
void sxl_rt_list_push(SxlValue list, SxlValue item);          /* retains */
void sxl_rt_list_set(SxlValue list, sxl_i64 idx, SxlValue v); /* bounds-checked; retains, releases old */
void sxl_rt_flat_kill(SxlObject *o);                          /* v1.47.0-wip: drop a list's flat i64 mirror */

/* globals */
bool sxl_rt_global_get(SxlScope *globals, const char *name, SxlValue *out); /* borrowed */
void sxl_rt_global_set(SxlScope *globals, const char *name, SxlValue v);    /* retains */

/* dynamic semantics, shared with the evaluator */
SxlValue sxl_rt_arith(int op, SxlValue a, SxlValue b, SxlLoc loc, bool *ok);
bool     sxl_rt_equals(SxlValue a, SxlValue b);
int      sxl_rt_cmp(SxlValue a, SxlValue b, bool *ok);  /* -1/0/1; CmpOpKind applied by caller */
SxlValue sxl_rt_index(SxlValue obj, SxlValue idx, SxlLoc loc, bool *ok);
void     sxl_rt_set_index(SxlValue obj, SxlValue idx, SxlValue v, SxlLoc loc, bool *ok);
SxlValue sxl_rt_call_value(SxlScope *globals, SxlValue callee,
                           SxlValue *args, int n_args, SxlLoc loc, bool *ok);
SxlValue sxl_rt_len(SxlValue v, SxlLoc loc, bool *ok);
SxlValue sxl_rt_unary(int op, SxlValue v, SxlLoc loc, bool *ok);
bool     sxl_rt_truthy(SxlValue v);
SxlBuiltinFn sxl_rt_builtin_lookup(const char *name);   /* NULL when not a builtin */
bool sxl_rt_attr_get(SxlValue obj, const char *name, SxlValue *out); /* v1.13.0 */
SxlValue sxl_rt_core_method(SxlValue obj, const char *m, SxlValue *args, int n_args,
                            SxlLoc loc, bool *ok);                        /* v1.13.0 */
SxlValue sxl_rt_method_call(SxlValue recv, const char *m, SxlValue *args, int n_args,
                            SxlScope *globals, SxlLoc loc, bool *ok);     /* v1.13.0 */
bool sxl_rt_attr_set(SxlValue obj, const char *name, SxlValue v);    /* v1.13.0 */
SxlValue sxl_rt_iter_seq(SxlValue src, SxlLoc loc, bool *ok);        /* v1.14.0 */
SxlValue sxl_rt_new_dict(void);                                       /* v1.14.0 */
SxlValue sxl_rt_new_set(void);                                        /* v1.14.0 */
void sxl_rt_dict_put(SxlValue d, SxlValue k, SxlValue v);             /* v1.14.0 */
void sxl_rt_set_add(SxlValue s, SxlValue item);                       /* v1.14.0 */
SxlValue sxl_rt_new_list(void);                                       /* v1.14.0 */
bool sxl_rt_scope_get(SxlScope *sc, const char *name, SxlValue *out); /* v1.14.0 */
SxlValue sxl_rt_call_ir_captures(SxlScope *globals, SxlValue fnv,
                                 SxlValue *args, int n_args,
                                 SxlLoc loc, bool *ok);               /* v1.14.0 */
SxlValue sxl_rt_make_func_value(void *ir_callee, SxlScope *globals,
                                SxlValue *cells, int n_cells);        /* v1.14.0 */
SxlValue sxl_rt_new_class(SxlScope *globals, const char *name);       /* v1.14.0 */
void sxl_rt_class_add_method(SxlValue cls, const char *name, SxlValue method); /* v1.14.0 */
void sxl_rt_class_inherit(SxlValue derived, SxlValue base);           /* v1.14.0 */
bool sxl_rt_membership(SxlValue l, SxlValue r, SxlLoc loc, bool *ok);  /* v1.14.0 */
bool sxl_rt_is_builtin_name(const char *name);                        /* v1.14.0 */
SxlValue sxl_rt_make_ir_func_value(void *ir_callee);                  /* v1.14.0 */
void sxl_rt_unpack_check(SxlValue v, sxl_i64 n, SxlLoc loc, bool *ok); /* v1.14.0 */
SxlValue make_bool_exported(bool b);                                  /* v1.14.0 */
SxlValue sxl_rt_import(const char *name, SxlLoc loc, bool *ok);        /* v1.14.0 */
SxlValue sxl_rt_slice(SxlValue obj, sxl_i64 start, sxl_i64 stop, sxl_i64 step,
                      bool has_start, bool has_stop, bool has_step,
                      SxlLoc loc, bool *ok);                          /* v1.14.0 */
void     sxl_rt_error(SxlLoc loc, const char *fmt, ...);

void     sxl_rt_error_t(SxlLoc loc, const char *etype, const char *fmt, ...);  /* v1.37.0 */

/* ---- v1.32.0: debugger hooks (implemented in eval.c) ---- */
void sxl_dbg_enable(void);
void sxl_dbg_disable(void);
void sxl_dbg_break_add(int line);
void sxl_dbg_break_del(int line);

#endif /* SXL_RT_BRIDGE_H */

/* v1.11.0 JIT: free an object whose refcount was already decremented to
 * zero by inline machine code (native GET_LIST_O fast path). */
void sxl_rt_release_assume_zero(SxlObject *o);

/* ---- v1.12.0 AOT boot support (eval.c) ---- */
SxlScope *sxl_rt_globals_init(void);                    /* globals + builtins (register_builtins) */
bool sxl_error_take(SxlLoc *loc, char **msg);           /* pending runtime error */
