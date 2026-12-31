#ifndef SXL_IR_H
#define SXL_IR_H

#include "../common.h"
#include "../ast/ast.h"
#include "../semantic/eval.h"
#include "../semantic/rt_bridge.h"

#include "../semantic/type.h"
typedef uint8_t  u8;
typedef int8_t   s8;
typedef int32_t  s32;
typedef int64_t  s64;
typedef double   f64;

typedef struct {
    s64      *ri;
    f64      *rf;
    SxlValue *ro;
    SxlLoc   *loc;
    bool     *ok;
    SxlScope *globals;
    s32       try_stack[8];
    s32       try_n;
    s64       osr_target;
    SxlValue *ri_promoted;
    s32       resume_pc;
    s32       n_i64;
    s32       n_promoted;
} SxlVmFrame;

typedef enum {
    RK_I64,
    RK_F64,
    RK_OBJ,
} IrRegKind;

typedef enum {
    OP_LDC_I,
    OP_LDC_F,
    OP_LDC_OBJ,
    OP_MOV,
    OP_BOX,
    OP_UNBOX,
    OP_BOX_RELEASE,

    OP_ADD_I, OP_SUB_I, OP_MUL_I, OP_DIV_I, OP_FLOORDIV_I, OP_MOD_I,
    OP_POW_I, OP_AND_I, OP_OR_I, OP_XOR_I, OP_SHL_I, OP_SHR_I,
    OP_NEG_I, OP_BITNOT_I,

    OP_ADD_F, OP_SUB_F, OP_MUL_F, OP_DIV_F, OP_FLOORDIV_F, OP_MOD_F,
    OP_POW_F, OP_NEG_F,

    OP_I2F,
    OP_F2I,

    OP_EQ_I, OP_NE_I, OP_LT_I, OP_GT_I, OP_LE_I, OP_GE_I,
    OP_EQ_F, OP_NE_F, OP_LT_F, OP_GT_F, OP_LE_F, OP_GE_F,
    OP_CMP_OBJ,

    OP_JMP,
    OP_JMPIF,
    OP_JMPIFNOT,

    OP_BIN_DYN,
    OP_UN_DYN,
    OP_TRUTHY,

    OP_CALL_USER,
    OP_CALL_BUILTIN,
    OP_CALL_GNAME,
    OP_CALL_DYN,
    OP_CALL_METHOD,

    OP_APPEND,

    OP_INDEX_DYN,
    OP_SET_INDEX_DYN,

    OP_RET,

    OP_GET_GLOBAL,
    OP_SET_GLOBAL,

    OP_GET_LIST_I,
    OP_GET_LIST_F, OP_GET_LIST_O,
    OP_SET_LIST_I,
    OP_SET_LIST_F, OP_SET_LIST_O,
    OP_GET_STRCHAR,
    OP_LEN,
    OP_BUILD_LIST,
    OP_PRINT,

    OP_GET_ATTR,
    OP_SET_ATTR,

    OP_ITER_SEQ,

    OP_BUILD_DICT,
    OP_BUILD_SET,
    OP_SET_ADDV,

    OP_NEW_CELL,
    OP_CELL_GET,
    OP_CELL_SET,
    OP_MAKE_FUNC,

    OP_NEW_CLASS,
    OP_ADD_METHOD,
    OP_INHERIT,
    OP_IN_OP,
    OP_BUILD_TUPLE,
    OP_IMPORT,
    OP_UNPACKCHK,
    OP_SLICE,

    OP_TRY_PUSH,
    OP_TRY_POP,
    OP_LIST_HDR,
    OP_GET_LIST_IC,
} IrOp;

#define IR_RET_NONE 255

typedef struct {
    u8      op;
    u8      k;
    s32     a, b, c, d;
    s64     imm;
    f64     fimm;
    s32     line;
} IrInstr;

typedef struct {
    char        *name;
    SxlBuiltinFn fn;
} IrBuiltin;

typedef struct {
    char      *name;
    IrRegKind  ret_kind;
    s32        n_i64, n_f64, n_obj;
    IrRegKind *param_kinds;
    s32        n_params;
    IrInstr   *code;
    s32        n_code, cap_code;
    SxlValue  *consts; s32 n_consts, cap_consts;
    s64 *const_i_vals; s32 *const_i_regs; s32 n_const_i, cap_const_i;
    char     **names;  s32 n_names,  cap_names;
    IrBuiltin *builtins; s32 n_builtins, cap_builtins;
    SxlType   *ret_type;

    void *jit_entry;
    s32 hot_calls;
    struct { s32 pc; s64 off; } *osr_map;
    s32 n_osr_map;
    void *osr_stub;
    s32 n_caps;
    s32 *caps_name_idx;
    char *param_has_default;
    SxlValue *param_defaults;
} IrFunc;

#define SXL_JIT_HOT_CALLS 48
#define SXL_JIT_BACKEDGE_WEIGHT 8

IrFunc *sxl_ir_build_func(AstNode *func_node);
IrFunc *sxl_ir_build_top(AstBlock *prog);
extern const char *sxl_ir_last_bail_fn;
extern const char *sxl_ir_last_bail_why;
bool sxl_ir_name_is_global(const char *name);

void sxl_ir_program_scan(AstBlock *prog);

void sxl_ir_opt(IrFunc *fn);
extern int sxl_opt_level;

SxlValue sxl_vm_call(IrFunc *fn, SxlValue *args, int n_args,
                     SxlScope *globals, SxlLoc loc, bool *ok);

void    sxl_vm_registry_reset(void);
int     sxl_vm_registry_add(IrFunc *fn);
IrFunc *sxl_vm_registry_lookup(const char *name);
int     sxl_vm_registry_index(const char *name);
int     sxl_vm_registry_last(void);
void    sxl_vm_registry_patch(IrFunc *added, int idx);

void    sxl_vm_stats_reset(void);
void    sxl_vm_stats_report(void);
void    sxl_ir_dump(IrFunc *fn);
extern int sxl_vm_enabled;
extern int sxl_ir_stats;
extern int sxl_jit_enabled;
extern int sxl_ir_dump_flag;

#endif
