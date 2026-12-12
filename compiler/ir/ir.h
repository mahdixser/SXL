/*
 * SXL - Typed register IR (Phase 1 of the native-performance roadmap).
 *
 * Sits between the AST and execution. Each function body is lowered to a
 * flat sequence of register instructions; every register has a compile-time
 * kind (I64 / F64 / OBJ) chosen by the Phase-1 type inference pass. Typed
 * registers hold raw unboxed values; OBJ registers hold refcounted SxlValue
 * boxes for genuinely dynamic data.
 *
 * Execution model: sxl run executes IrFunc bodies on the register VM in
 * vm.c. Functions whose bodies use constructs the IR cannot express yet
 * (classes, try/except, lambdas, comprehensions, attribute calls other than
 * list.append, ...) fail to lower and transparently fall back to the
 * tree-walking evaluator - existing programs keep their exact semantics.
 *
 * Ownership: OBJ registers own their value (+1 reference). The VM releases
 * every OBJ register when the frame dies. Values loaded from scopes or
 * lists are retained on load. Typed registers need no refcounting.
 */
#ifndef SXL_IR_H
#define SXL_IR_H

#include "../common.h"
#include "../ast/ast.h"
#include "../semantic/eval.h"
#include "../semantic/rt_bridge.h"

/* short fixed-width aliases used throughout the IR/VM */
#include "../semantic/type.h"
typedef uint8_t  u8;
typedef int8_t   s8;
typedef int32_t  s32;
typedef int64_t  s64;
typedef double   f64;

/* The per-activation frame passed to both the interpreter (vm.c) and the
 * JIT'd code (jit.c). Three parallel register files: unboxed i64, unboxed
 * f64, and boxed SxlValue. The JIT loads these three pointers once at
 * entry and addresses registers as [ptr + idx*8]. */
typedef struct {
    s64      *ri;
    f64      *rf;
    SxlValue *ro;
    /* v1.12.0: error location + ok flag travel IN the frame instead of
     * prologue stack slots - the generated code reads them at [f+24] /
     * [f+32], which removes the whole class of stack-slot misreads and
     * makes JIT and AOT emissions identical. */
    SxlLoc   *loc;
    bool     *ok;
} SxlVmFrame;

/* ---- register kinds ---- */
typedef enum {
    RK_I64,   /* unboxed 64-bit int; bools live here as 0/1 */
    RK_F64,   /* unboxed 64-bit float */
    RK_OBJ,   /* boxed SxlValue (string/list/dict/func/... or dynamic) */
} IrRegKind;

/* ---- opcodes ----
 * Operand conventions: a/b/c are s32 register or table indices; imm/fimm
 * carry literals. CMP_* write 0/1 into an I64 register.
 */
typedef enum {
    /* constants & moves */
    OP_LDC_I,       /* a = imm                                        */
    OP_LDC_F,       /* a = fimm                                       */
    OP_LDC_OBJ,     /* a = consts[b] (retained)                       */
    OP_MOV,         /* a = b (same kind; OBJ retains)                 */
    OP_BOX,         /* a(OBJ) = box(b: k)                             */
    OP_UNBOX,       /* a(k) = unbox(b: OBJ), runtime-checked          */
    OP_BOX_RELEASE, /* a(OBJ) = box(b: k) then kill b (move-in)       */

    /* integer arithmetic (a = b op c) */
    OP_ADD_I, OP_SUB_I, OP_MUL_I, OP_DIV_I, OP_FLOORDIV_I, OP_MOD_I,
    OP_POW_I, OP_AND_I, OP_OR_I, OP_XOR_I, OP_SHL_I, OP_SHR_I,
    OP_NEG_I, OP_BITNOT_I,

    /* float arithmetic (a = b op c) */
    OP_ADD_F, OP_SUB_F, OP_MUL_F, OP_DIV_F, OP_FLOORDIV_F, OP_MOD_F,
    OP_POW_F, OP_NEG_F,

    /* conversions */
    OP_I2F,         /* a(F64) = (f64)b(I64)                           */
    OP_F2I,         /* a(I64) = trunc(b(F64))                         */

    /* comparisons -> 0/1 in I64 reg */
    OP_EQ_I, OP_NE_I, OP_LT_I, OP_GT_I, OP_LE_I, OP_GE_I,
    OP_EQ_F, OP_NE_F, OP_LT_F, OP_GT_F, OP_LE_F, OP_GE_F,
    OP_CMP_OBJ,     /* a = cmp(b:OBJ, c:OBJ); c-operand carries CmpOpKind */

    /* control flow */
    OP_JMP,         /* -> imm (instruction index)                     */
    OP_JMPIF,       /* if a(I64)!=0 -> imm                            */
    OP_JMPIFNOT,    /* if a(I64)==0 -> imm                            */

    /* dynamic arithmetic on OBJ regs (mixed-type fallback) */
    OP_BIN_DYN,     /* a = arith(b:OBJ, c:OBJ); imm = BinOpKind        */
    OP_UN_DYN,      /* a = unary(b:OBJ); imm = UnaryOpKind             */
    OP_TRUTHY,      /* a(I64) = truthy(b:OBJ)                          */

    /* calls: a=dst, b=selector, c=argc, imm=argbase
     * (OP_CALL_METHOD packs imm = (name_idx << 20) | argbase) */
    OP_CALL_USER,   /* a(OBJ) = irfuncs[b]( objregs[imm..+c) )        */
    OP_CALL_BUILTIN,/* a(OBJ) = builtins[b]( objregs[imm..+c) )       */
    OP_CALL_GNAME,  /* a(OBJ) = global[names[b]]( args ) - rt-resolved */
    OP_CALL_DYN,    /* a(OBJ) = call_value(objregs[b], objregs[imm..+c)) */
    OP_CALL_METHOD, /* a(OBJ) = objregs[b].names[imm>>20](objregs[imm&..+c)) */

    OP_APPEND,      /* objregs[b].append(objregs[c]) - the one IR'd method */

    /* generic dynamic index */
    OP_INDEX_DYN,       /* a(OBJ) = objregs[b][objregs[c]]            */
    OP_SET_INDEX_DYN,   /* objregs[a][objregs[b]] = objregs[c]        */

    /* returns */
    OP_RET,         /* return reg a (kind = k; k==255 -> None)        */

    /* globals */
    OP_GET_GLOBAL,  /* a(OBJ) = global[names[b]] (retained)           */
    OP_SET_GLOBAL,  /* global[names[b]] = a(OBJ)                      */

    /* typed list element access (List[T] annotated bindings) */
    OP_GET_LIST_I,  /* a(I64) = objregs[b].list[c(I64)]  (unboxed, bounds-checked) */
    OP_GET_LIST_F, OP_GET_LIST_O,
    OP_SET_LIST_I,  /* objregs[a].list[b(I64)] = c (boxed, bounds-checked) */
    OP_SET_LIST_F, OP_SET_LIST_O,
    OP_GET_STRCHAR, /* a(OBJ) = 1-char string of objregs[b].str[c(I64)] */
    OP_LEN,         /* a(I64) = len(objregs[b]) (str/list/tuple/dict)  */
    OP_BUILD_LIST,  /* a(OBJ) = [objregs[argbase..+c)]                 */
    OP_PRINT,       /* print(objregs[a]) - exact builtin formatting    */

    /* v1.13.0 Phase B: attribute access (exact evaluator semantics)
     * OP_GET_ATTR: a(OBJ) = attr lookup on objregs[b] by names[c]
     *   (instance fields, class methods bound to VAL_BOUND, module
     *    members, dict keys via attribute-style access)
     * OP_SET_ATTR: objregs[a].attrs[names[b]] = objregs[c]
     *   (instances only - mirrors the evaluator's assignment rule) */
    OP_GET_ATTR,
    OP_SET_ATTR,
} IrOp;

#define IR_RET_NONE 255

/* One instruction. `a` is the destination where applicable; call ops use
 * a=dst, b=selector (registry/builtin/name index or callee reg), c=argc,
 * d=argbase. k refines the register kind; imm carries jump targets,
 * operator kinds or literal payloads. */
typedef struct {
    u8      op;
    u8      k;
    s32     a, b, c, d;
    s64     imm;
    f64     fimm;
    s32     line;      /* source line, for runtime errors */
} IrInstr;

typedef struct {
    char        *name;
    SxlBuiltinFn fn;
} IrBuiltin;

typedef struct {
    char      *name;
    IrRegKind  ret_kind;      /* annotated return kind (RK_OBJ if unknown) */
    /* register file sizes */
    s32        n_i64, n_f64, n_obj;
    /* parameter kinds, parallel to the AST param list */
    IrRegKind *param_kinds;
    s32        n_params;
    IrInstr   *code;
    s32        n_code, cap_code;
    SxlValue  *consts; s32 n_consts, cap_consts;   /* immortal const pool */
    /* literal registers, written once per call by the VM prologue so a
     * literal never depends on the executed path that first mentions it */
    s64 *const_i_vals; s32 *const_i_regs; s32 n_const_i, cap_const_i;
    char     **names;  s32 n_names,  cap_names;    /* name table */
    IrBuiltin *builtins; s32 n_builtins, cap_builtins;
    SxlType   *ret_type;    /* resolved annotation, for Phase-2/3 passes */

    /* Phase 3 (v1.8.0): if the JIT successfully compiled this function,
     * jit_entry points to the native code; the VM calls it instead of the
     * interpreter loop. NULL means "use the interpreter". The JIT ctx owns
     * the underlying memory; this is just a borrowed pointer. */
    void *jit_entry;
    /* v1.13.0 Phase D: tiered execution. With --jit, functions start on
     * the interpreter and are promoted to native code after
     * SXL_JIT_HOT_CALLS invocations - short scripts skip the compile
     * entirely, hot loops still get the native path. */
    s32 hot_calls;
} IrFunc;

/* v1.13.0 Phase D: interpreter->native promotion threshold */
#define SXL_JIT_HOT_CALLS 48
/* each loop back-edge counts as this many call-entries toward the
 * threshold, so a hot LOOP inside a once-called function promotes too */
#define SXL_JIT_BACKEDGE_WEIGHT 8

/* ---- build API (ir_build.c) ----
 * Lower a function AST to IR. Returns NULL when the body uses constructs
 * the IR cannot express - the caller keeps the tree-walking path. */
IrFunc *sxl_ir_build_func(AstNode *func_node);
IrFunc *sxl_ir_build_top(AstBlock *prog);              /* v1.12.0: top-level -> __top__ */
extern const char *sxl_ir_last_bail_fn;                /* v1.12.0: last lowering bail reason */
extern const char *sxl_ir_last_bail_why;
bool sxl_ir_name_is_global(const char *name);   /* v1.13.0: module-level binding? */

/* Scan a module-level block for annotated return kinds (call once before
 * building any function). */
void sxl_ir_program_scan(AstBlock *prog);

/* ---- Phase 2 optimization (opt.c) ---- */
void sxl_ir_opt(IrFunc *fn);
extern int sxl_opt_level;           /* --opt=N, default 3 */

/* ---- VM API (vm.c) ----
 * Call an IrFunc with boxed arguments; returns a boxed, owned result. */
SxlValue sxl_vm_call(IrFunc *fn, SxlValue *args, int n_args,
                     SxlScope *globals, SxlLoc loc, bool *ok);

/* Registry of IR'd functions for the running program (vm.c). */
void    sxl_vm_registry_reset(void);
void    sxl_vm_registry_add(IrFunc *fn);
IrFunc *sxl_vm_registry_lookup(const char *name);
int     sxl_vm_registry_index(const char *name);
void    sxl_vm_registry_patch(IrFunc *added, int idx);

/* Coverage reporting (--ir-stats). */
void    sxl_vm_stats_reset(void);
void    sxl_vm_stats_report(void);
void    sxl_ir_dump(IrFunc *fn);
extern int sxl_vm_enabled;          /* --no-vm turns this off */
extern int sxl_ir_stats;            /* --ir-stats turns this on  */
extern int sxl_jit_enabled;         /* x86-64 JIT - ON by default since v1.11.0; --no-jit opts out */
extern int sxl_ir_dump_flag;        /* --ir-dump prints every compiled fn */

#endif /* SXL_IR_H */
