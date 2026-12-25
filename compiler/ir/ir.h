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
    /* v1.15.0 Phase C: the globals scope, stored by sxl_vm_call so the
     * generated code loads it from the frame ([f+40]) at helper-call
     * sites - RBX joins the allocatable register pool instead of being
     * pinned to the globals pointer for the whole function. */
    SxlScope *globals;
    /* v1.15.0 Phase B3: handler pcs of the active try blocks in THIS
     * activation (innermost last). Only the interpreter touches it -
     * functions containing try/except are interpret-only. */
    s32       try_stack[8];
    s32       try_n;
    /* v1.24.0-wip OSR: the interpreter fills this with the absolute
     * (jit_entry + pom[header]) address before calling the OSR stub; the
     * stub's epilogue-free jump lands there. The interpreter's live
     * register files ARE the frame's ri/rf/ro, so the entered code picks
     * the current state up through the join's reload discipline. */
    s64       osr_target;
    /* v1.40.0: in-place bigint promotion. ri_promoted[r].kind == VAL_BIG
     * means register r holds an exact bigint (lazily allocated, NULL
     * until the first promotion). resume_pc >= 0 asks the native
     * dispatcher to continue THIS activation on the interpreter from
     * that pc - execution never repeats a side effect. */
    SxlValue *ri_promoted;
    s32       resume_pc;   /* v1.40.0: unused by native (kept for ABI) */
    s32       n_i64;       /* v1.40.0: for the lazy ri_promoted allocation */
    s32       n_promoted;  /* v1.40.0: sticky - native ops route to the
                              * exact helper once any register is promoted */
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

    /* v1.14.0 Phase B: a(OBJ) = the iteration sequence of objregs[b],
     * exact iter_next semantics: LIST/TUPLE/SET iterate their element
     * storage, STRING its characters, DICT its keys (a fresh keys list -
     * the evaluator's dict iterator yields keys[i]); RANGE values bail
     * (use range(...) loops). */
    OP_ITER_SEQ,

    /* v1.14.0 Phase B: literals. Window of OBJ registers [b, b+c):
     * OP_BUILD_DICT takes (key, value) pairs (c = pair count, window 2c),
     * OP_BUILD_SET takes c elements. Exact evaluator insert semantics. */
    OP_BUILD_DICT,
    OP_BUILD_SET,
    OP_SET_ADDV,    /* v1.14.0: objregs[a].set_add(objregs[b]) - set comprehension accumulation */

    /* v1.14.0 Phase B: closures. Cells are 1-element LIST values shared
     * by reference between the defining frame and every closure that
     * captures the variable - writes through any closure are visible to
     * all of them (the evaluator's shared-scope late binding).
     * OP_NEW_CELL:  a(OBJ) = cell holding objregs[b] (boxed)
     * OP_CELL_GET:  a = unboxed?? no - a(OBJ) = the cell's current value
     * OP_CELL_SET:  objregs[a] cell := objregs[b]
     * OP_MAKE_FUNC: a(OBJ) = VAL_FUNC wrapping irfuncs[b] with closure
     *               scope {caps_name_idx[i] -> objregs[imm+i]} for i<c */
    OP_NEW_CELL,
    OP_CELL_GET,
    OP_CELL_SET,
    OP_MAKE_FUNC,

    /* v1.14.0 Phase B: classes.
     * OP_NEW_CLASS:  a(OBJ) = fresh VAL_CLASS (b = name idx, for messages)
     * OP_ADD_METHOD: objregs[a] class := method objregs[c] under names[b]
     * OP_INHERIT:    copy objregs[b] base's non-overridden members into
     *                objregs[a] derived class (exact evaluator loop) */
    OP_NEW_CLASS,
    OP_ADD_METHOD,
    OP_INHERIT,
    OP_IN_OP,       /* v1.14.0: a(I64) = objregs[b] in objregs[c]; imm=1 inverts (not-in) */
    OP_BUILD_TUPLE, /* v1.14.0: a(OBJ) = tuple of the OBJ window [b, b+c) */
    OP_IMPORT,      /* v1.14.0: a(OBJ) = module value for names[b] (VAL_MODULE) */
    OP_UNPACKCHK,   /* v1.14.0: objregs[b] must be a list/tuple of exactly a elements */
    OP_SLICE,       /* v1.14.0: a(OBJ) = objregs[b][slice]; c = I64 window base
                     * (start?,stop?,step? per imm flags), imm bits:
                     * bit0=has_start bit1=has_stop bit2=has_step */

    /* v1.15.0 Phase B3: try/except. imm of OP_TRY_PUSH is the handler pc
     * (patched like a jump target). The interpreter keeps the ACTIVE
     * handler stack per frame (VmFrame.try_stack); on any op error it
     * unwinds to the innermost handler, clears the pending error and
     * continues there - the evaluator's catch-all except semantics.
     * Functions containing try/except never run native (JIT + AOT native
     * emit skip them: interpret-only), so no native unwind machinery. */
    OP_TRY_PUSH,    /* push handler pc = imm                        */
    OP_TRY_POP,     /* leave the try body normally                  */
    /* v1.23.0-wip Phase D: hoisted list-read chain (pass_list_hoist).
     * Created ONLY for loop regions with no list mutators and a
     * write-free container register, so the hoisted flat pointer stays
     * valid for the whole region. */
    OP_LIST_HDR,    /* a=count(I64) c=flat(I64) <- objregs[b]; kind-checked */
    OP_GET_LIST_IC, /* a(I64) = flat[idx]; imm=(flat_v<<32)|cnt_v;
                     * b=container for the null-flat fallback, c=index */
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
    /* v1.24.0-wip OSR: the pc->code-offset map (copied from the compile's
     * pc_off table) and the OSR entry stub. Runtime-only, never
     * serialized - a fresh process starts both NULL. */
    struct { s32 pc; s64 off; } *osr_map;
    s32 n_osr_map;
    void *osr_stub;
    /* v1.14.0 closures: hidden capture params appended after the real
     * params, each an OBJ register holding a 1-element LIST cell shared
     * with the defining scope (late binding). caps_name_idx indexes this
     * function's names table. Serialized with the image (version 2). */
    s32 n_caps;
    s32 *caps_name_idx;
    /* v1.14.0: default parameters (literal defaults only). Entries without
     * a default have has_default[p] == 0; sxl_vm_call fills missing
     * trailing real params from these at call time (the evaluator's
     * callenv semantics). Serialized with the image (version 3). */
    char *param_has_default;
    SxlValue *param_defaults;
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
int     sxl_vm_registry_add(IrFunc *fn);    /* v1.14.0: returns the index */
IrFunc *sxl_vm_registry_lookup(const char *name);
int     sxl_vm_registry_index(const char *name);
int     sxl_vm_registry_last(void);         /* v1.14.0: index of the last-added fn */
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
