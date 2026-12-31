#ifndef SXL_RT_BRIDGE_H
#define SXL_RT_BRIDGE_H

#include "eval.h"

typedef SxlValue (*SxlBuiltinFn)(SxlEnv *env, SxlValue *args, int n_args,
                                 SxlValue *kwargs, int n_kwargs, bool *ok);

SxlValue sxl_rt_make_string(const char *s, size_t n);
SxlValue sxl_rt_make_list(void);
SxlValue sxl_rt_make_dict(void);

SxlValue sxl_rt_retain(SxlValue v);
void     sxl_rt_release(SxlValue v);
extern int sxl_ir_gate_aot_lenient;
int      ir_func_calls_module_attr(AstNode *func_node);
int      ir_func_calls_side_effect(AstNode *func_node, char **names, int n_names);
int      sxl_deopt_requested(void);
void     sxl_deopt_clear(void);
void     sxl_deopt_request(void);
void     sxl_outbuf_enter(void);
void     sxl_outbuf_exit(void);
void     sxl_outbuf_write(const char *s, size_t n);

void sxl_rt_list_push(SxlValue list, SxlValue item);
void sxl_rt_list_set(SxlValue list, sxl_i64 idx, SxlValue v);
void sxl_rt_flat_kill(SxlObject *o);

bool sxl_rt_global_get(SxlScope *globals, const char *name, SxlValue *out);
void sxl_rt_global_set(SxlScope *globals, const char *name, SxlValue v);

SxlValue sxl_rt_arith(int op, SxlValue a, SxlValue b, SxlLoc loc, bool *ok);
bool     sxl_rt_equals(SxlValue a, SxlValue b);
int      sxl_rt_cmp(SxlValue a, SxlValue b, bool *ok);
SxlValue sxl_rt_index(SxlValue obj, SxlValue idx, SxlLoc loc, bool *ok);
void     sxl_rt_set_index(SxlValue obj, SxlValue idx, SxlValue v, SxlLoc loc, bool *ok);
SxlValue sxl_rt_call_value(SxlScope *globals, SxlValue callee,
                           SxlValue *args, int n_args, SxlLoc loc, bool *ok);
SxlValue sxl_rt_len(SxlValue v, SxlLoc loc, bool *ok);
SxlValue sxl_rt_unary(int op, SxlValue v, SxlLoc loc, bool *ok);
bool     sxl_rt_truthy(SxlValue v);
SxlBuiltinFn sxl_rt_builtin_lookup(const char *name);
bool sxl_rt_attr_get(SxlValue obj, const char *name, SxlValue *out);
SxlValue sxl_rt_core_method(SxlValue obj, const char *m, SxlValue *args, int n_args,
                            SxlLoc loc, bool *ok);
SxlValue sxl_rt_method_call(SxlValue recv, const char *m, SxlValue *args, int n_args,
                            SxlScope *globals, SxlLoc loc, bool *ok);
bool sxl_rt_attr_set(SxlValue obj, const char *name, SxlValue v);
SxlValue sxl_rt_iter_seq(SxlValue src, SxlLoc loc, bool *ok);
SxlValue sxl_rt_new_dict(void);
SxlValue sxl_rt_new_set(void);
void sxl_rt_dict_put(SxlValue d, SxlValue k, SxlValue v);
void sxl_rt_set_add(SxlValue s, SxlValue item);
SxlValue sxl_rt_new_list(void);
bool sxl_rt_scope_get(SxlScope *sc, const char *name, SxlValue *out);
SxlValue sxl_rt_call_ir_captures(SxlScope *globals, SxlValue fnv,
                                 SxlValue *args, int n_args,
                                 SxlLoc loc, bool *ok);
SxlValue sxl_rt_make_func_value(void *ir_callee, SxlScope *globals,
                                SxlValue *cells, int n_cells);
SxlValue sxl_rt_new_class(SxlScope *globals, const char *name);
void sxl_rt_class_add_method(SxlValue cls, const char *name, SxlValue method);
void sxl_rt_class_inherit(SxlValue derived, SxlValue base);
bool sxl_rt_membership(SxlValue l, SxlValue r, SxlLoc loc, bool *ok);
bool sxl_rt_is_builtin_name(const char *name);
SxlValue sxl_rt_make_ir_func_value(void *ir_callee);
void sxl_rt_unpack_check(SxlValue v, sxl_i64 n, SxlLoc loc, bool *ok);
SxlValue make_bool_exported(bool b);
SxlValue sxl_rt_import(const char *name, SxlLoc loc, bool *ok);
SxlValue sxl_rt_slice(SxlValue obj, sxl_i64 start, sxl_i64 stop, sxl_i64 step,
                      bool has_start, bool has_stop, bool has_step,
                      SxlLoc loc, bool *ok);
void     sxl_rt_error(SxlLoc loc, const char *fmt, ...);

void     sxl_rt_error_t(SxlLoc loc, const char *etype, const char *fmt, ...);

void sxl_dbg_enable(void);
void sxl_dbg_disable(void);
void sxl_dbg_break_add(int line);
void sxl_dbg_break_del(int line);

#endif

void sxl_rt_release_assume_zero(SxlObject *o);

SxlScope *sxl_rt_globals_init(void);
bool sxl_error_take(SxlLoc *loc, char **msg);
