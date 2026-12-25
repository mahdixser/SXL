/*
 * SXL - IR optimization passes (Phase 2).
 *
 * Each pass is independent and toggleable through --opt=N:
 *   level 1: constant folding on prologue-constant registers
 *   level 2: + general constant propagation & folding in straight-line
 *            regions, copy propagation, dead code elimination (to
 *            fixpoint), LICM (loop-invariant code motion), CSE within
 *            straight-line regions, strength reduction (x * 2^k -> x << k)
 *   level 3: + inlining of small straight-line functions with i64/f64 params
 *
 * Safety rules:
 *   - ops that can raise runtime errors (indexing, unbox, division, ...)
 *     are never *removed or duplicated* by CSE/DCE - their error behaviour
 *     is semantics. Constant folding may only rewrite them when the folded
 *     operands prove the error case impossible (e.g. a division whose
 *     divisor is a non-zero constant);
 *   - the constant/copy propagation map is cleared at every jump target and
 *     every unconditional jump, and on every impure op - a region is only
 *     ever entered through a single predecessor, so loop-carried values can
 *     never leak into a fold across a back-edge;
 *   - DCE uses file-aware global register ids (i64/f64/obj files are
 *     separate namespaces);
 *   - LICM hoists only pure, non-trapping instructions from the straight
 *     spine of a loop body, whose destination is written exactly once in
 *     the whole function and is not touched by the loop header, and whose
 *     operands are defined before the loop or by already-hoisted
 *     instructions (see pass_licm);
 *   - inlining accepts only straight-line callees with typed i64/f64
 *     parameters; trapping ops inside the callee are fine because inlining
 *     *moves* (never duplicates) the body - it executes exactly as often
 *     as the call it replaces.
 */
#include "ir.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

int sxl_opt_level = 3;

/* registry (vm.c owns the table) */
extern IrFunc **g_ir_registry;
extern int      g_ir_registry_n;

/* ---------- file-aware global register ids ---------- */
static s32 gid_i(IrFunc *fn, s32 r) { (void)fn; return r; }
static s32 gid_f(IrFunc *fn, s32 r) { return fn->n_i64 + r; }
static s32 gid_o(IrFunc *fn, s32 r) { return fn->n_i64 + fn->n_f64 + r; }
#define GIDS(fn) ((fn)->n_i64 + (fn)->n_f64 + (fn)->n_obj)

/* ops whose execution may raise a runtime error or mutate state */
static bool op_impure(u8 op) {
    switch (op) {
        case OP_DIV_I: case OP_FLOORDIV_I: case OP_MOD_I:
        case OP_DIV_F: case OP_FLOORDIV_F: case OP_MOD_F:
        case OP_UNBOX:
        case OP_GET_LIST_I: case OP_GET_LIST_F: case OP_GET_LIST_O:
        case OP_LIST_HDR: case OP_GET_LIST_IC:
        case OP_SET_LIST_I: case OP_SET_LIST_F: case OP_SET_LIST_O:
        case OP_GET_STRCHAR:
        case OP_INDEX_DYN: case OP_SET_INDEX_DYN:
        case OP_CALL_USER: case OP_CALL_BUILTIN: case OP_CALL_GNAME:
        case OP_CALL_DYN: case OP_CALL_METHOD: case OP_APPEND:
        /* v1.13.0: attribute ops mutate objects or resolve against
         * mutable state - LICM must never hoist them out of loops and
         * CSE must never merge across them. (GET/SET_GLOBAL and LEN were
         * already listed.) */
        case OP_GET_ATTR: case OP_SET_ATTR:
        /* v1.14.0: iteration normalization + container literals - kept
         * out of hoisting/merging for safety (fresh allocations, dict
         * key materialization). Closure ops share state through cells and
         * allocate - never hoist or merge them. */
        case OP_ITER_SEQ: case OP_BUILD_DICT: case OP_BUILD_SET: case OP_SET_ADDV:
        case OP_NEW_CELL: case OP_CELL_GET: case OP_CELL_SET: case OP_MAKE_FUNC:
        case OP_NEW_CLASS: case OP_ADD_METHOD: case OP_INHERIT:
        case OP_UNPACKCHK:
        case OP_BIN_DYN: case OP_UN_DYN:
        case OP_LEN: case OP_BUILD_LIST: case OP_PRINT:
        case OP_GET_GLOBAL: case OP_SET_GLOBAL:
        case OP_RET: case OP_JMP: case OP_JMPIF: case OP_JMPIFNOT:
            return true;
        default:
            return false;
    }
}

/* registers an instruction reads, as global ids.
 * v1.15.0: the array was 4 slots, which silently truncated the ARGUMENT
 * WINDOW marking of every call op at argc >= 4 (the receiver overwrite in
 * the CALL case then dropped the last mark entirely) - DCE deleted the
 * BOX feeding the 4th argument and re.sub(a,b,c,1) lost its count.
 * 130 slots cover the largest windows the builder emits (62 call args,
 * 64 dict key/value pairs). */
#define SXL_IR_MAX_USE 130
static void ir_uses(IrFunc *fn, IrInstr *in, s32 use[SXL_IR_MAX_USE]) {
    for (int i = 0; i < SXL_IR_MAX_USE; i++) use[i] = -1;
    switch (in->op) {
        case OP_MOV:
            /* MOV's source register is in the file named by in->k, NOT
             * always OBJ. The previous code always used gid_o, which made
             * DCE believe i64/f64 MOV sources were never read - and so it
             * removed the instructions that wrote them (e.g. the ADD_I
             * feeding `s += i`), silently deleting the loop body. This
             * was the root cause of the infinite-loop bug on opt>=2. */
            if (in->k == RK_F64) use[0] = gid_f(fn, in->b);
            else if (in->k == RK_OBJ) use[0] = gid_o(fn, in->b);
            else use[0] = gid_i(fn, in->b);
            break;
        case OP_UNBOX:
            use[0] = gid_o(fn, in->b); break;
        case OP_BOX: case OP_BOX_RELEASE:
            if (in->k == RK_I64) use[0] = gid_i(fn, in->b);
            else if (in->k == RK_F64) use[0] = gid_f(fn, in->b);
            else use[0] = gid_o(fn, in->b);
            break;
        case OP_NEG_I: case OP_BITNOT_I:
            use[0] = gid_i(fn, in->b); break;
        case OP_NEG_F:
            use[0] = gid_f(fn, in->b); break;
        case OP_I2F:
            use[0] = gid_i(fn, in->b); break;
        case OP_F2I:
            use[0] = gid_f(fn, in->b); break;
        case OP_ADD_I: case OP_SUB_I: case OP_MUL_I: case OP_AND_I:
        case OP_OR_I: case OP_XOR_I: case OP_SHL_I: case OP_SHR_I:
        case OP_DIV_I: case OP_FLOORDIV_I: case OP_MOD_I: case OP_POW_I:
            use[0] = gid_i(fn, in->b); use[1] = gid_i(fn, in->c); break;
        case OP_ADD_F: case OP_SUB_F: case OP_MUL_F: case OP_DIV_F:
        case OP_FLOORDIV_F: case OP_MOD_F: case OP_POW_F:
            use[0] = gid_f(fn, in->b); use[1] = gid_f(fn, in->c); break;
        case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I:
        case OP_LE_I: case OP_GE_I:
            use[0] = gid_i(fn, in->b); use[1] = gid_i(fn, in->c); break;
        case OP_EQ_F: case OP_NE_F: case OP_LT_F: case OP_GT_F:
        case OP_LE_F: case OP_GE_F:
            use[0] = gid_f(fn, in->b); use[1] = gid_f(fn, in->c); break;
        case OP_BIN_DYN: case OP_UN_DYN: case OP_CMP_OBJ:
            use[0] = gid_o(fn, in->b); use[1] = gid_o(fn, in->c); break;
        case OP_TRUTHY:
            use[0] = gid_o(fn, in->b); break;
        case OP_GET_LIST_I: case OP_GET_LIST_F: case OP_GET_LIST_O:
            use[0] = gid_o(fn, in->b); use[1] = gid_i(fn, in->c); break;
        case OP_LIST_HDR:
            use[0] = gid_o(fn, in->b); break;
        case OP_GET_LIST_IC:
            use[0] = gid_o(fn, in->b); use[1] = gid_i(fn, in->c);
            use[2] = gid_i(fn, (s32)(in->imm >> 32));
            use[3] = gid_i(fn, (s32)(in->imm & 0xffffffffLL));
            break;
        case OP_SET_LIST_I:
            use[0] = gid_o(fn, in->a); use[1] = gid_i(fn, in->b); use[2] = gid_i(fn, in->c); break;
        case OP_SET_LIST_F:
            use[0] = gid_o(fn, in->a); use[1] = gid_i(fn, in->b); use[2] = gid_f(fn, in->c); break;
        case OP_SET_LIST_O:
            use[0] = gid_o(fn, in->a); use[1] = gid_i(fn, in->b); use[2] = gid_o(fn, in->c); break;
        case OP_GET_STRCHAR:
            use[0] = gid_o(fn, in->b); use[1] = gid_i(fn, in->c); break;
        case OP_LEN:
            use[0] = gid_o(fn, in->b); break;
        case OP_APPEND:
            use[0] = gid_o(fn, in->a); use[1] = gid_o(fn, in->b); break;
        case OP_INDEX_DYN:
            use[0] = gid_o(fn, in->b); use[1] = gid_o(fn, in->c); break;
        case OP_SET_INDEX_DYN:
            use[0] = gid_o(fn, in->a); use[1] = gid_o(fn, in->b); use[2] = gid_o(fn, in->c); break;
        case OP_CALL_USER: case OP_CALL_BUILTIN: case OP_CALL_GNAME:
        case OP_CALL_DYN: case OP_CALL_METHOD: {
            /* CALL_METHOD packs imm = (name_idx << 20) | argbase - decode
             * it before treating imm as a register base (the packed value
             * is far beyond G, so the raw read marked nothing and DCE
             * deleted the argument setup). */
            s64 base = in->op == OP_CALL_METHOD ? (in->imm & 0xFFFFF) : in->imm;
            int n = 0;
            for (s32 r = (s32)base; r < (s32)base + in->c && n < SXL_IR_MAX_USE - 1; r++, n++)
                use[n] = gid_o(fn, r);
            /* CALL_DYN reads the callee register (b);
             * CALL_METHOD reads the receiver register (b). */
            if (in->op == OP_CALL_DYN || in->op == OP_CALL_METHOD)
                use[n] = gid_o(fn, in->b);
            break; }
        case OP_BUILD_LIST:
            /* elements live in OBJ registers [b, b+c) - b is the argbase,
             * NOT imm. This case was missing from ir_uses since v1.6.0, so
             * DCE saw the element BOX/LDC instructions as dead and deleted
             * them: every list literal built from typed constants
             * degenerated to [None, None, ...] at opt>=2 (the v1.9.0
             * 'return [literal]' quirk, now fixed). */
            for (s32 i = 0; i < in->c && i < SXL_IR_MAX_USE; i++)
                use[i] = gid_o(fn, in->b + i);
            break;
        case OP_ITER_SEQ:
            use[0] = gid_o(fn, in->b);
            break;
        case OP_SET_ADDV:
            /* mutates the set in a, reads the element from b */
            use[0] = gid_o(fn, in->a);
            use[1] = gid_o(fn, in->b);
            break;
        case OP_NEW_CELL: case OP_CELL_GET:
            use[0] = gid_o(fn, in->b);
            break;
        case OP_ADD_METHOD:
            /* class in a, method value in c (b = name index) */
            use[0] = gid_o(fn, in->a);
            use[1] = gid_o(fn, in->c);
            break;
        case OP_INHERIT:
            /* derived in a, base in b */
            use[0] = gid_o(fn, in->a);
            use[1] = gid_o(fn, in->b);
            break;
        case OP_IN_OP:
            /* container in b (OBJ), item in c (OBJ) */
            use[0] = gid_o(fn, in->b);
            use[1] = gid_o(fn, in->c);
            break;
        case OP_UNPACKCHK:
            use[0] = gid_o(fn, in->b);
            break;
        case OP_SET_ATTR:
            /* v1.14.0 fix: the attribute VALUE in c was never marked -
             * DCE deleted the BOX feeding it and every literal attribute
             * assignment (self.count = 0) stored garbage/None */
            use[0] = gid_o(fn, in->a);
            use[1] = gid_o(fn, in->c);
            break;
        case OP_GET_ATTR:
            /* v1.18.0 fix: the receiver lives in b (emit: a=destination,
             * b=receiver, c=name index - ir.h documents the same), but
             * this case read a, the DESTINATION register. The MOV/BOX
             * feeding a receiver held in a named slot therefore looked
             * dead and DCE deleted it: every attribute read on an object
             * local (result.sha256) then saw an uninitialized register
             * and raised "Object has no attribute". Found while bringing
             * up unannotated top-level typing - examples/stdlib.sx was
             * the first shape where a receiver sat in a slot with nothing
             * else marking it used. */
            use[0] = gid_o(fn, in->b);
            break;
        case OP_SLICE: {
            /* obj in b (OBJ); I64 bound window at [c, c+popcount(imm)).
             * v1.35.0: the window uses start at use[1] - they used to
             * overwrite use[0], erasing the OBJ operand read, so DCE saw
             * the definition of the sliced value as dead and deleted it
             * (w[0:4] on a top-level string read an unwritten register:
             * "Cannot slice this value" wherever the string was not also
             * kept alive by another use). */
            use[0] = gid_o(fn, in->b);
            int nbound = ((in->imm & 1) ? 1 : 0) + ((in->imm & 2) ? 1 : 0) + ((in->imm & 4) ? 1 : 0);
            for (s32 r = in->c; r < in->c + nbound && r - in->c < 3; r++)
                use[1 + (r - in->c)] = gid_i(fn, r);
            break; }
        case OP_CELL_SET:
            /* writes THROUGH the cell in a, reads the value from b */
            use[0] = gid_o(fn, in->a);
            use[1] = gid_o(fn, in->b);
            break;
        case OP_MAKE_FUNC: {
            /* imm = argbase of the cell window [imm, imm+c); b = registry
             * index (not a register) */
            for (s32 r = (s32)in->imm; r < (s32)in->imm + in->c && r - (s32)in->imm < 4; r++)
                use[r - (s32)in->imm] = gid_o(fn, r);
            break; }
        case OP_BUILD_DICT: case OP_BUILD_SET:
            /* v1.14.0: same window shape as BUILD_LIST - BUILD_DICT reads
             * 2c registers (key/value pairs). Marked here AND via the full
             * pass_dce window below for literals larger than 4 slots. */
            for (s32 r = in->b; r < in->b + 2 * in->c && r - in->b < 4; r++)
                use[r - in->b] = gid_o(fn, r);
            break;
        case OP_BUILD_TUPLE:
            for (s32 r = in->b; r < in->b + in->c && r - in->b < 4; r++)
                use[r - in->b] = gid_o(fn, r);
            break;
        case OP_JMPIF: case OP_JMPIFNOT:
            use[0] = gid_i(fn, in->a); break;
        case OP_PRINT:
            use[0] = gid_o(fn, in->a); break;
        case OP_SET_GLOBAL:
            use[0] = gid_o(fn, in->a); break;
        case OP_RET:
            if (in->k == RK_I64) use[0] = gid_i(fn, in->a);
            else if (in->k == RK_F64) use[0] = gid_f(fn, in->a);
            else if (in->k == RK_OBJ) use[0] = gid_o(fn, in->a);
            break;
        default:
            break;
    }
}

/* ---------- pass 1: constant folding on prologue constants ---------- */
static void pass_constfold(IrFunc *fn) {
    char *imm = calloc(GIDS(fn) + 1, 1);
    for (s32 i = 0; i < fn->n_const_i; i++)
        if (fn->const_i_regs[i] < fn->n_i64) imm[fn->const_i_regs[i]] = 1;
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        IrInstr *in = &fn->code[pc];
        switch (in->op) {
            case OP_ADD_I: case OP_SUB_I: case OP_MUL_I: case OP_AND_I:
            case OP_OR_I: case OP_XOR_I: {
                if (in->b >= fn->n_i64 || in->c >= fn->n_i64) break;
                if (!imm[in->b] || !imm[in->c]) break;
                s64 x = 0, y = 0;
                for (s32 i = 0; i < fn->n_const_i; i++) {
                    if (fn->const_i_regs[i] == in->b) x = fn->const_i_vals[i];
                    if (fn->const_i_regs[i] == in->c) y = fn->const_i_vals[i];
                }
                s64 r = 0;
                bool ovf = false;
                switch (in->op) {
                    /* v1.39.0: an overflowing fold would bake the wrapped
                     * value into the IR - leave the op for the runtime,
                     * which deopts to the exact bigint path */
                    case OP_ADD_I: ovf = __builtin_add_overflow(x, y, &r); break;
                    case OP_SUB_I: ovf = __builtin_sub_overflow(x, y, &r); break;
                    case OP_MUL_I: ovf = __builtin_mul_overflow(x, y, &r); break;
                    case OP_AND_I: r = x & y; break;
                    case OP_OR_I:  r = x | y; break;
                    case OP_XOR_I: r = x ^ y; break;
                    default: break;
                }
                if (ovf) break;
                in->op = OP_LDC_I; in->imm = r; in->b = in->c = 0;
                break; }
            default:
                break;
        }
    }
    free(imm);
}

/* destination register of an instruction, as a global id (-1 if none) */
static s32 dst_gid(IrFunc *fn, IrInstr *in) {
    switch (in->op) {
        case OP_LDC_I: case OP_NEG_I: case OP_BITNOT_I: case OP_F2I:
        case OP_ADD_I: case OP_SUB_I: case OP_MUL_I: case OP_AND_I:
        case OP_OR_I: case OP_XOR_I: case OP_SHL_I: case OP_SHR_I:
        case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I:
        case OP_LE_I: case OP_GE_I: case OP_EQ_F: case OP_NE_F:
        case OP_LT_F: case OP_GT_F: case OP_LE_F: case OP_GE_F:
        case OP_FLOORDIV_I: case OP_MOD_I: case OP_POW_I:
        case OP_TRUTHY: case OP_LEN: case OP_GET_LIST_I:
        case OP_LIST_HDR: case OP_GET_LIST_IC:
        case OP_CMP_OBJ:
            return gid_i(fn, in->a);
        case OP_LDC_F: case OP_NEG_F: case OP_I2F:
        case OP_ADD_F: case OP_SUB_F: case OP_MUL_F:
        case OP_FLOORDIV_F: case OP_MOD_F: case OP_POW_F:
        case OP_DIV_I:          /* int/int division produces an f64 result */
        case OP_GET_LIST_F:
            return gid_f(fn, in->a);
        case OP_LDC_OBJ: case OP_BOX:
        case OP_GET_LIST_O: case OP_BUILD_LIST:
        case OP_INDEX_DYN: case OP_GET_STRCHAR: case OP_GET_GLOBAL:
        case OP_CALL_USER: case OP_CALL_BUILTIN: case OP_CALL_GNAME:
        case OP_CALL_DYN: case OP_CALL_METHOD: case OP_BIN_DYN: case OP_UN_DYN:
        case OP_ITER_SEQ: case OP_BUILD_DICT: case OP_BUILD_SET: case OP_SET_ADDV:
        case OP_NEW_CELL: case OP_CELL_GET: case OP_MAKE_FUNC: case OP_NEW_CLASS:
        case OP_SLICE: case OP_BUILD_TUPLE: case OP_IMPORT:
            return gid_o(fn, in->a);
        case OP_MOV:
            /* MOV's destination is in the file named by in->k, NOT always
             * OBJ. The previous code always returned gid_o, which made DCE
             * believe i64/f64 MOV destinations were never written to the
             * file the rest of the code reads them from - so it deleted
             * the MOV that initialized a loop counter (reg 1 = reg 2),
             * leaving the counter as garbage and breaking the loop. Mirror
             * of the ir_uses(OP_MOV) bug fixed above. */
            if (in->k == RK_F64) return gid_f(fn, in->a);
            if (in->k == RK_OBJ) return gid_o(fn, in->a);
            return gid_i(fn, in->a);
        case OP_UNBOX:
            return in->k == RK_I64 ? gid_i(fn, in->a)
                 : in->k == RK_F64 ? gid_f(fn, in->a) : -1;
        default:
            return -1;
    }
}

/* ---------- pass 2a': general constant propagation + copy propagation ----------
 *
 * Walks the function in layout order and maintains, per register, one of:
 *   - unknown
 *   - known i64/f64 constant (from LDC_I/LDC_F, or a folded result)
 *   - copy of another same-kind register (from MOV)
 * Uses of known-constant operands in pure ops are folded in place; uses of
 * copy sources are rewritten to read the source directly (which lets DCE
 * delete the MOV afterwards). The map is cleared:
 *   - at every jump target and every unconditional JMP (a region is only
 *     ever entered through a single predecessor, so loop-carried values
 *     can never reach a fold across a back-edge);
 *   - on every impure op (it may write registers we don't model);
 *   - whenever a register is rewritten (its constant/copy entry and every
 *     copy *from* it are invalidated).
 * Trapping ops are folded only when the trap case is provably impossible:
 * DIV/MOD by a non-zero constant, shifts by a constant in [0, 63], F2I of
 * a float that fits in s64. */
typedef enum { CV_UNKNOWN, CV_ICONST, CV_FCONST, CV_COPY } CvKind;

typedef struct {
    CvKind *kind;
    s64    *iv;
    f64    *fv;
    s32    *src;        /* CV_COPY: source gid */
    s32     G;
} ConstMap;

static void cmap_init(ConstMap *m, s32 G) {
    m->G = G;
    m->kind = calloc((size_t)G + 1, sizeof(CvKind));
    m->iv   = calloc((size_t)G + 1, sizeof(s64));
    m->fv   = calloc((size_t)G + 1, sizeof(f64));
    m->src  = calloc((size_t)G + 1, sizeof(s32));
}
static void cmap_free(ConstMap *m) {
    free(m->kind); free(m->iv); free(m->fv); free(m->src);
}
static void cmap_clear(ConstMap *m) {
    for (s32 g = 0; g < m->G; g++) m->kind[g] = CV_UNKNOWN;
}
/* register g was rewritten: drop its entry and every copy sourced from it */
static void cmap_kill(ConstMap *m, s32 g) {
    m->kind[g] = CV_UNKNOWN;
    for (s32 q = 0; q < m->G; q++)
        if (m->kind[q] == CV_COPY && m->src[q] == g) m->kind[q] = CV_UNKNOWN;
}

/* resolve a use operand through the copy map (chains followed, bounded) */
static s32 cmap_resolve(ConstMap *m, s32 g) {
    int depth = 0;
    while (m->kind[g] == CV_COPY && depth++ < 8)
        g = m->src[g];
    return g;
}

static void pass_constprop(IrFunc *fn, int *changes) {
    s32 G = GIDS(fn);
    ConstMap m; cmap_init(&m, G);
    /* jump-target bitmap: a region boundary. OP_TRY_PUSH's imm is the
     * handler pc - the unwinder can enter there after ANY failing op in
     * the body, so its constant state is not the sequential one. */
    char *target = calloc((size_t)fn->n_code + 1, 1);
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        u8 op = fn->code[pc].op;
        if (op == OP_JMP || op == OP_JMPIF || op == OP_JMPIFNOT || op == OP_TRY_PUSH) {
            s64 t = fn->code[pc].imm;
            if (t >= 0 && t < fn->n_code) target[t] = 1;
        }
    }
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        IrInstr *in = &fn->code[pc];
        u8 op = in->op;
        if (target[pc]) cmap_clear(&m);
        if (op == OP_JMP) { cmap_clear(&m); continue; }
        if (op_impure(op)) {
            /* impure op: mapping dies, its dst (if any) is untracked too */
            cmap_clear(&m);
            continue;
        }
        switch (op) {
            case OP_LDC_I: {
                s32 d = gid_i(fn, in->a);
                cmap_kill(&m, d);
                m.kind[d] = CV_ICONST; m.iv[d] = in->imm;
                break; }
            case OP_LDC_F: {
                s32 d = gid_f(fn, in->a);
                cmap_kill(&m, d);
                m.kind[d] = CV_FCONST; m.fv[d] = in->fimm;
                break; }
            case OP_MOV: {
                s32 d, s;
                if (in->k == RK_F64)      { d = gid_f(fn, in->a); s = gid_f(fn, in->b); }
                else if (in->k == RK_OBJ) { d = gid_o(fn, in->a); s = gid_o(fn, in->b); }
                else                      { d = gid_i(fn, in->a); s = gid_i(fn, in->b); }
                cmap_kill(&m, d);
                /* resolve the source through existing copies */
                s32 rs = cmap_resolve(&m, s);
                CvKind sk = m.kind[rs];
                if (sk == CV_ICONST && in->k != RK_OBJ) {
                    in->op = OP_LDC_I; in->imm = m.iv[rs]; in->b = in->c = 0;
                    m.kind[d] = CV_ICONST; m.iv[d] = in->imm;
                    (*changes)++;
                } else if (sk == CV_FCONST && in->k != RK_OBJ) {
                    in->op = OP_LDC_F; in->fimm = m.fv[rs]; in->b = in->c = 0;
                    m.kind[d] = CV_FCONST; m.fv[d] = in->fimm;
                    (*changes)++;
                } else {
                    /* record the copy (obj copies too: rewriting their uses
                     * is refcount-neutral, DCE deletes the dead MOV) */
                    m.kind[d] = CV_COPY; m.src[d] = rs;
                }
                break; }
            case OP_ADD_I: case OP_SUB_I: case OP_MUL_I: case OP_AND_I:
            case OP_OR_I: case OP_XOR_I: case OP_SHL_I: case OP_SHR_I: {
                s32 b = gid_i(fn, in->b), c = gid_i(fn, in->c);
                s32 rb = cmap_resolve(&m, b), rc = cmap_resolve(&m, c);
                /* rewrite copy sources so DCE can remove the MOVs */
                if (m.kind[rb] != CV_ICONST && rb != b) { in->b = rb; (*changes)++; }
                if (m.kind[rc] != CV_ICONST && rc != c) { in->c = rc; (*changes)++; }
                if (m.kind[rb] == CV_ICONST && m.kind[rc] == CV_ICONST) {
                    s64 x = m.iv[rb], y = m.iv[rc], r = 0;
                    bool fold = true;
                    switch (op) {
                        case OP_ADD_I: fold = !__builtin_add_overflow(x, y, &r); break;
                        case OP_SUB_I: fold = !__builtin_sub_overflow(x, y, &r); break;
                        case OP_MUL_I: fold = !__builtin_mul_overflow(x, y, &r); break;
                        case OP_AND_I: r = x & y; break;
                        case OP_OR_I:  r = x | y; break;
                        case OP_XOR_I: r = x ^ y; break;
                        case OP_SHL_I: fold = y >= 0 && y <= 63 && !__builtin_mul_overflow(x, (s64)1 << y, &r); break;
                        case OP_SHR_I: if (y >= 0 && y <= 63) r = x >> y; else fold = false; break;
                        default: fold = false; break;
                    }
                    if (fold) {
                        s32 d = gid_i(fn, in->a);
                        cmap_kill(&m, d);
                        in->op = OP_LDC_I; in->imm = r; in->b = in->c = 0;
                        m.kind[d] = CV_ICONST; m.iv[d] = r;
                        (*changes)++;
                    }
                }
                break; }
            case OP_FLOORDIV_I: case OP_MOD_I: {
                s32 rb = cmap_resolve(&m, gid_i(fn, in->b));
                s32 rc = cmap_resolve(&m, gid_i(fn, in->c));
                if (m.kind[rb] == CV_ICONST && m.kind[rc] == CV_ICONST && m.iv[rc] != 0) {
                    s64 x = m.iv[rb], y = m.iv[rc], r;
                    if (op == OP_FLOORDIV_I) r = x / y;
                    else {
                        r = x % y;
                        if (r != 0 && ((r < 0) != (y < 0))) r += y;  /* Python-style */
                    }
                    s32 d = gid_i(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_I; in->imm = r; in->b = in->c = 0;
                    m.kind[d] = CV_ICONST; m.iv[d] = r;
                    (*changes)++;
                }
                break; }
            case OP_ADD_F: case OP_SUB_F: case OP_MUL_F: {
                s32 rb = cmap_resolve(&m, gid_f(fn, in->b));
                s32 rc = cmap_resolve(&m, gid_f(fn, in->c));
                if (m.kind[rb] == CV_FCONST && m.kind[rc] == CV_FCONST) {
                    f64 x = m.fv[rb], y = m.fv[rc], r = 0;
                    switch (op) {
                        case OP_ADD_F: r = x + y; break;
                        case OP_SUB_F: r = x - y; break;
                        case OP_MUL_F: r = x * y; break;
                        default: break;
                    }
                    s32 d = gid_f(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_F; in->fimm = r; in->b = in->c = 0;
                    m.kind[d] = CV_FCONST; m.fv[d] = r;
                    (*changes)++;
                }
                break; }
            case OP_DIV_F: {
                s32 rb = cmap_resolve(&m, gid_f(fn, in->b));
                s32 rc = cmap_resolve(&m, gid_f(fn, in->c));
                /* fold only a provably non-zero divisor: a zero divisor
                 * raises, and that error is semantics */
                if (m.kind[rb] == CV_FCONST && m.kind[rc] == CV_FCONST && m.fv[rc] != 0.0) {
                    f64 r = m.fv[rb] / m.fv[rc];
                    s32 d = gid_f(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_F; in->fimm = r; in->b = in->c = 0;
                    m.kind[d] = CV_FCONST; m.fv[d] = r;
                    (*changes)++;
                }
                break; }
            case OP_NEG_I: case OP_BITNOT_I: {
                s32 rb = cmap_resolve(&m, gid_i(fn, in->b));
                if (m.kind[rb] == CV_ICONST) {
                    /* v1.39.0: negating INT64_MIN wraps - leave it to the
                     * runtime deopt for the exact 2**63 */
                    if (op == OP_NEG_I && m.iv[rb] == INT64_MIN) break;
                    s64 r = op == OP_NEG_I ? -m.iv[rb] : ~m.iv[rb];
                    s32 d = gid_i(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_I; in->imm = r; in->b = in->c = 0;
                    m.kind[d] = CV_ICONST; m.iv[d] = r;
                    (*changes)++;
                }
                break; }
            case OP_NEG_F: {
                s32 rb = cmap_resolve(&m, gid_f(fn, in->b));
                if (m.kind[rb] == CV_FCONST) {
                    f64 r = -m.fv[rb];
                    s32 d = gid_f(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_F; in->fimm = r; in->b = in->c = 0;
                    m.kind[d] = CV_FCONST; m.fv[d] = r;
                    (*changes)++;
                }
                break; }
            case OP_I2F: {
                s32 rb = cmap_resolve(&m, gid_i(fn, in->b));
                if (m.kind[rb] == CV_ICONST) {
                    f64 r = (f64)m.iv[rb];
                    s32 d = gid_f(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_F; in->fimm = r; in->b = in->c = 0;
                    m.kind[d] = CV_FCONST; m.fv[d] = r;
                    (*changes)++;
                }
                break; }
            case OP_F2I: {
                s32 rb = cmap_resolve(&m, gid_f(fn, in->b));
                /* only fold when the truncation cannot be UB */
                if (m.kind[rb] == CV_FCONST && m.fv[rb] > -9.2e18 && m.fv[rb] < 9.2e18) {
                    s64 r = (s64)m.fv[rb];
                    s32 d = gid_i(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_I; in->imm = r; in->b = in->c = 0;
                    m.kind[d] = CV_ICONST; m.iv[d] = r;
                    (*changes)++;
                }
                break; }
            case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I:
            case OP_LE_I: case OP_GE_I: {
                s32 rb = cmap_resolve(&m, gid_i(fn, in->b));
                s32 rc = cmap_resolve(&m, gid_i(fn, in->c));
                if (m.kind[rb] == CV_ICONST && m.kind[rc] == CV_ICONST) {
                    s64 x = m.iv[rb], y = m.iv[rc];
                    bool r = op == OP_EQ_I ? x == y : op == OP_NE_I ? x != y
                           : op == OP_LT_I ? x < y  : op == OP_GT_I ? x > y
                           : op == OP_LE_I ? x <= y : x >= y;
                    s32 d = gid_i(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_I; in->imm = r ? 1 : 0; in->b = in->c = 0;
                    m.kind[d] = CV_ICONST; m.iv[d] = r ? 1 : 0;
                    (*changes)++;
                }
                break; }
            case OP_EQ_F: case OP_NE_F: case OP_LT_F: case OP_GT_F:
            case OP_LE_F: case OP_GE_F: {
                s32 rb = cmap_resolve(&m, gid_f(fn, in->b));
                s32 rc = cmap_resolve(&m, gid_f(fn, in->c));
                if (m.kind[rb] == CV_FCONST && m.kind[rc] == CV_FCONST) {
                    f64 x = m.fv[rb], y = m.fv[rc];
                    bool r = op == OP_EQ_F ? x == y : op == OP_NE_F ? x != y
                           : op == OP_LT_F ? x < y  : op == OP_GT_F ? x > y
                           : op == OP_LE_F ? x <= y : x >= y;
                    s32 d = gid_i(fn, in->a);
                    cmap_kill(&m, d);
                    in->op = OP_LDC_I; in->imm = r ? 1 : 0; in->b = in->c = 0;
                    m.kind[d] = CV_ICONST; m.iv[d] = r ? 1 : 0;
                    (*changes)++;
                }
                break; }
            default:
                break;
        }
        /* a pure op that wrote a register invalidates it - except MOVs
         * (their case maintained the map) and LDC_I/LDC_F, including the
         * folded instructions whose case replaced them with an LDC and
         * recorded the folded constant themselves */
        s32 d = dst_gid(fn, in);
        if (d >= 0 && d < G && op != OP_MOV
            && in->op != OP_LDC_I && in->op != OP_LDC_F) cmap_kill(&m, d);
    }
    cmap_free(&m);
    free(target);
}

/* ---------- pass 2a: dead code elimination (returns instrs removed) ---------- */
static int pass_dce(IrFunc *fn) {
    s32 G = GIDS(fn);
    char *used = calloc(G + 1, 1);
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        s32 u[SXL_IR_MAX_USE];
        ir_uses(fn, &fn->code[pc], u);
        for (int k = 0; k < SXL_IR_MAX_USE; k++)
            if (u[k] >= 0 && u[k] <= G) used[u[k]] = 1;
        /* BUILD_LIST reads its element window [b, b+c) which can exceed
         * the 4-slot use[] array (the v1.9.0 fix marked only the first
         * four; a 20-element literal still lost elements 4.. to DCE). */
        if (fn->code[pc].op == OP_BUILD_LIST) {
            s32 base = fn->code[pc].b, cnt = fn->code[pc].c;
            for (s32 r = base; r < base + cnt; r++)
                if (r >= 0) { s32 g = gid_o(fn, r); if (g >= 0 && g <= G) used[g] = 1; }
        }
        if (fn->code[pc].op == OP_BUILD_DICT) {
            s32 base = fn->code[pc].b, cnt = 2 * fn->code[pc].c;
            for (s32 r = base; r < base + cnt; r++)
                if (r >= 0) { s32 g = gid_o(fn, r); if (g >= 0 && g <= G) used[g] = 1; }
        }
        if (fn->code[pc].op == OP_BUILD_SET) {
            s32 base = fn->code[pc].b, cnt = fn->code[pc].c;
            for (s32 r = base; r < base + cnt; r++)
                if (r >= 0) { s32 g = gid_o(fn, r); if (g >= 0 && g <= G) used[g] = 1; }
        }
        if (fn->code[pc].op == OP_BUILD_TUPLE) {
            s32 base = fn->code[pc].b, cnt = fn->code[pc].c;
            for (s32 r = base; r < base + cnt; r++)
                if (r >= 0) { s32 g = gid_o(fn, r); if (g >= 0 && g <= G) used[g] = 1; }
        }
        if (fn->code[pc].op == OP_MAKE_FUNC) {
            s32 base = (s32)fn->code[pc].imm, cnt = fn->code[pc].c;
            for (s32 r = base; r < base + cnt; r++)
                if (r >= 0) { s32 g = gid_o(fn, r); if (g >= 0 && g <= G) used[g] = 1; }
        }
    }
    /* v1.9.0 fix: compacting the array shifts every later instruction, so
     * each jump target must be remapped through an old-pc -> new-pc map.
     * The v1.6-v1.8 DCE deleted instructions and left JMPIF/JMP targets
     * pointing one instruction off (e.g. at a CALL_B instead of the MOV
     * that loaded its argument) whenever the deleted instruction sat
     * between a loop header and its exit jump. Remapping a deleted target
     * to the next kept instruction is safe: only pure ops are removable. */
    s32 old_n = fn->n_code;
    s32 *map = malloc((old_n + 1) * sizeof(s32));
    s32 w = 0;
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        map[pc] = w;
        IrInstr *in = &fn->code[pc];
        bool removable = false;
        switch (in->op) {
            case OP_LDC_I: case OP_LDC_F: case OP_LDC_OBJ:
            case OP_BOX: case OP_MOV:
            case OP_NEG_I: case OP_BITNOT_I: case OP_NEG_F:
            case OP_I2F: case OP_F2I:
            case OP_ADD_I: case OP_SUB_I: case OP_MUL_I: case OP_AND_I:
            case OP_OR_I: case OP_XOR_I: case OP_SHL_I: case OP_SHR_I:
            case OP_ADD_F: case OP_SUB_F: case OP_MUL_F:
            case OP_FLOORDIV_F: case OP_MOD_F: case OP_POW_F:
            case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I:
            case OP_LE_I: case OP_GE_I: case OP_EQ_F: case OP_NE_F:
            case OP_LT_F: case OP_GT_F: case OP_LE_F: case OP_GE_F:
                s32 dg = dst_gid(fn, in);
                removable = dg >= 0 && dg <= G && !used[dg];
                break;
            default:
                break;
        }
        if (!removable) fn->code[w++] = *in;
    }
    map[old_n] = w;
    fn->n_code = w;
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        IrInstr *in = &fn->code[pc];
        /* OP_TRY_PUSH carries the handler pc in imm - remap it exactly
         * like a jump target (v1.15.0: it was missed, so a DCE compaction
         * shifted the handler landing site and try/except silently skipped
         * its handler). */
        if (in->op != OP_JMP && in->op != OP_JMPIF && in->op != OP_JMPIFNOT &&
            in->op != OP_TRY_PUSH)
            continue;
        s32 t = (s32)in->imm;
        if (t < 0) t = 0;
        if (t > old_n) t = old_n;
        in->imm = map[t];
    }
    free(map);
    free(used);
    return old_n - w;
}

/* ---------- pass 2b: CSE within straight-line regions ---------- */
static void pass_cse(IrFunc *fn) {
    s32 start = 0;
    for (s32 pc = 1; pc <= fn->n_code; pc++) {
        bool boundary = pc == fn->n_code;
        if (!boundary) {
            u8 op = fn->code[pc].op;
            if (op_impure(op) || op == OP_LDC_I || op == OP_LDC_F || op == OP_LDC_OBJ) boundary = true;
        }
        if (boundary) {
            for (s32 i = start; i < pc; i++) {
                IrInstr *a = &fn->code[i];
                switch (a->op) {
                    case OP_ADD_I: case OP_SUB_I: case OP_MUL_I: case OP_AND_I:
                    case OP_OR_I: case OP_XOR_I: case OP_I2F:
                    case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I:
                    case OP_LE_I: case OP_GE_I:
                    case OP_ADD_F: case OP_SUB_F: case OP_MUL_F:
                    case OP_EQ_F: case OP_NE_F: case OP_LT_F: case OP_GT_F:
                    case OP_LE_F: case OP_GE_F:
                        break;
                    default: continue;
                }
                for (s32 j = i + 1; j < pc; j++) {
                    IrInstr *c = &fn->code[j];
                    if (c->op != a->op || c->b != a->b || c->c != a->c) continue;
                    c->op = OP_MOV;
                    /* destination kind: F64 arith + I2F produce f64; the
                     * *_F comparisons still write 0/1 into an i64 register */
                    bool isf_arith = a->op == OP_I2F
                        || (a->op >= OP_ADD_F && a->op <= OP_MUL_F);
                    c->k = isf_arith ? RK_F64 : RK_I64;
                    c->b = a->a; c->c = 0;
                }
            }
            start = pc;
        }
    }
}

/* ---------- pass 2c: strength reduction (x * 2^k -> x << k) ---------- */
static void pass_strength(IrFunc *fn) {
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        IrInstr *in = &fn->code[pc];
        if (in->op != OP_MUL_I) continue;
        for (s32 q = pc - 1; q >= 0 && q > pc - 64; q--) {
            IrInstr *l = &fn->code[q];
            if (l->op == OP_LDC_I && (l->a == in->b || l->a == in->c)) {
                s64 v = l->imm;
                if (v <= 0 || (v & (v - 1)) != 0) break;
                s32 k = 0;
                while ((v >> k) > 1) k++;
                bool other_use = false;
                for (s32 z = 0; z < fn->n_code && !other_use; z++) {
                    if (z == pc) continue;
                    s32 u[SXL_IR_MAX_USE];
                    ir_uses(fn, &fn->code[z], u);
                    for (int t = 0; t < SXL_IR_MAX_USE; t++)
                        if (u[t] == gid_i(fn, l->a)) other_use = true;
                }
                if (other_use) break;
                in->op = OP_SHL_I;
                if (l->a == in->c) { s32 t = in->b; in->b = in->c; in->c = t; }
                l->imm = k;
                break;
            }
        }
    }
}

/* ---------- pass 2d: loop-invariant code motion (LICM) ----------
 *
 * The v1.6.0 note said a general LICM was "intentionally not implemented".
 * This is that pass, built for the shapes the IR builder actually emits:
 *
 *   header:   <condition instructions>          <- back-edge lands here
 *             JMPIFNOT cond -> end
 *   body:     <straight spine>                  <- hoist source
 *             [internal branches: spine stops]
 *   latch:    JMP header                        <- the back-edge
 *
 * For every back-edge (JMP whose target is earlier in the layout):
 *   1. the loop region is [header, back-edge];
 *   2. the *spine* is the maximal run of instructions after the header's
 *      conditional jump that contains no jumps and is not a jump target -
 *      those instructions execute on every iteration on every path;
 *   3. an instruction is hoistable when it is pure and cannot trap
 *      (LDC/MOV/BOX, + - * & | ^ neg, comparisons, I2F, TRUTHY - no
 *      division, no shifts (UB on huge counts), no memory access);
 *   4. it is *invariant* when every operand register is written before the
 *      loop, or by an earlier hoisted instruction, or is a parameter /
 *      prologue constant (no instruction writes it at all);
 *   5. its destination register is written exactly once in the whole
 *      function (by this instruction) and is neither read nor written by
 *      the loop header - so hoisting cannot clobber a loop-carried value;
 *   6. no jump from outside the region targets the middle of the body.
 * Hoisted instructions keep their order and are inserted immediately before
 * the header (a pre-header), so they run once per loop *entry*; the
 * back-edge re-enters the header without re-running them. All jump targets
 * at or after the insertion point are shifted. Hoisting an OBJ write is
 * refcount-neutral: the per-iteration retain/release pairs around the
 * overwritten register collapse into a single pair owned by the frame.
 */
static bool op_hoistable(u8 op) {
    switch (op) {
        /* v1.34.0 FIX (bug 4): OP_BOX / OP_LDC_OBJ / obj-kind OP_MOV are
         * NOT hoistable. The writer census only tracks i64/f64 registers;
         * OBJ-kind destinations are invisible to it, so hoisting a boxed
         * copy of a range variable froze `i / 4.0` at the initial value
         * (the BIN_DYN read the pre-loop box forever). */
        case OP_LDC_I: case OP_LDC_F:
        case OP_ADD_I: case OP_SUB_I: case OP_MUL_I:
        case OP_AND_I: case OP_OR_I: case OP_XOR_I:
        case OP_ADD_F: case OP_SUB_F: case OP_MUL_F:
        case OP_NEG_I: case OP_NEG_F:
        case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I:
        case OP_LE_I: case OP_GE_I:
        case OP_EQ_F: case OP_NE_F: case OP_LT_F: case OP_GT_F:
        case OP_LE_F: case OP_GE_F:
        case OP_TRUTHY:
            return true;
        default:
            return false;
    }
}

static bool is_jump_op(u8 op) {
    return op == OP_JMP || op == OP_JMPIF || op == OP_JMPIFNOT;
}

/* pass 2b: accumulator copy-propagation - re-landed on top of the RA
 * join-unassign. The for-loop lowering emits `t2 = t + k; t = t2` (ALU
 * dst, then a MOV into the real accumulator). When the ALU result has
 * exactly one use (that MOV) and the MOV is not a jump target, retarget
 * the ALU's dst to the accumulator and drop the MOV: one less store +
 * load pair in every hot loop. Soundness now rests on the JIT side:
 * the retargeted accumulator's slot is assigned inside a branch, and
 * the RA drops branch-local assignments at the join, so a sibling
 * branch reloads instead of trusting a register from a path that never
 * ran. One rewrite per invocation, driven to fixpoint by the caller. */
static int pass_copyprop_once(IrFunc *fn) {
    char *target = calloc((size_t)fn->n_code + 1, 1);
    for (s32 pc = 0; pc < fn->n_code; pc++)
        if (is_jump_op(fn->code[pc].op)) {
            s64 t = fn->code[pc].imm;
            if (t >= 0 && t < fn->n_code) target[t] = 1;
        }
    for (s32 pc = 0; pc + 1 < fn->n_code; pc++) {
        IrInstr *al = &fn->code[pc], *mv = &fn->code[pc + 1];
        u8 op = al->op;
        bool alu = op == OP_ADD_I || op == OP_SUB_I || op == OP_MUL_I
                || op == OP_AND_I || op == OP_OR_I || op == OP_XOR_I;
        if (!alu || mv->op != OP_MOV || mv->k != 0) continue;
        s32 y = al->a, x = mv->a;
        if (y != mv->b || x == y) continue;
        if (target[pc + 1]) continue;           /* entry into the MOV */
        /* y must have exactly one use: this MOV */
        s32 uses = 0;
        for (s32 q = 0; q < fn->n_code && uses <= 1; q++) {
            s32 u[SXL_IR_MAX_USE];
            ir_uses(fn, &fn->code[q], u);
            for (int k = 0; k < SXL_IR_MAX_USE; k++) if (u[k] == y) uses++;
        }
        if (uses != 1) continue;
        al->a = x;
        s32 d = pc + 1;
        memmove(&fn->code[d], &fn->code[d + 1],
                (size_t)(fn->n_code - d - 1) * sizeof(IrInstr));
        fn->n_code--;
        /* jump targets past the deleted slot shift down */
        for (s32 q = 0; q < fn->n_code; q++)
            if (is_jump_op(fn->code[q].op) && fn->code[q].imm > d)
                fn->code[q].imm--;
        free(target);
        return 1;
    }
    free(target);
    return 0;
}
static int pass_copyprop(IrFunc *fn) {
    int n = 0;
    for (int i = 0; i < 64 && pass_copyprop_once(fn); i++) n++;
    return n;
}

/* ---------- pass 2c: typed-list read hoisting (v1.23.0-wip Phase D) ----------
 *
 * Decomposes the per-access container chain of OP_GET_LIST_I inside a
 * loop region: OP_LIST_HDR performs the kind check and extracts
 * (object, count, flat) ONCE at the pre-header; OP_GET_LIST_IC reads
 * through the hoisted header - the per-access chain drops the kind
 * branch, the object load and the object-dereferenced neg/bounds steps.
 *
 * Soundness: the pass rewrites a loop only when the region
 * [header..back] contains NO list mutator op (append/set/call/dynamic/
 * print/global-set/try) and the container register has no writer inside
 * the region - the hoisted flat pointer cannot be killed mid-loop.
 * GET_LIST_IC still falls back through the container when flat is NULL,
 * so a hoisted header of a never-mirrored list stays correct. */
static bool op_is_list_mutator(u8 op) {
    switch (op) {
        case OP_APPEND: case OP_SET_LIST_I: case OP_SET_LIST_F: case OP_SET_LIST_O:
        case OP_CALL_USER: case OP_CALL_BUILTIN: case OP_CALL_GNAME: case OP_CALL_DYN:
        case OP_CALL_METHOD: case OP_BIN_DYN: case OP_UN_DYN: case OP_PRINT:
        case OP_SET_GLOBAL: case OP_SET_INDEX_DYN: case OP_SET_ATTR:
        case OP_TRY_PUSH: case OP_TRY_POP:
            return true;
        default: return false;
    }
}
static void pass_list_hoist(IrFunc *fn) {
    s64 skip_pair[64];
    s32 n_skip = 0;
    for (int round = 0; round < 8; round++) {
        /* first unprocessed back-edge (same scheme as pass_licm) */
        s32 back = -1;
        s64 cur_key = 0;
        for (s32 pc = 1; pc < fn->n_code; pc++) {
            if (fn->code[pc].op == OP_JMP && fn->code[pc].imm >= 0 && fn->code[pc].imm < pc) {
                s64 key = ((s64)fn->code[pc].imm << 32) | pc;
                bool seen = false;
                for (s32 q = 0; q < n_skip; q++)
                    if (skip_pair[q] == key) { seen = true; break; }
                if (!seen) { back = pc; cur_key = key; break; }
            }
        }
        if (back < 0) return;
        s32 header = (s32)fn->code[back].imm;

        char *target = calloc((size_t)fn->n_code + 1, 1);
        for (s32 pc = 0; pc < fn->n_code; pc++) {
            if (is_jump_op(fn->code[pc].op)) {
                s64 t = fn->code[pc].imm;
                if (t >= 0 && t < fn->n_code) target[t] = 1;
            }
        }
        bool unsafe = false;
        for (s32 pc = 0; pc < fn->n_code && !unsafe; pc++) {
            if (!is_jump_op(fn->code[pc].op)) continue;
            s64 t = fn->code[pc].imm;
            if (t > header && t < back && (pc < header || pc > back)) unsafe = true;
        }
        s32 jend = -1;
        for (s32 pc = header; pc < back && !unsafe; pc++) {
            if (fn->code[pc].op == OP_JMPIF || fn->code[pc].op == OP_JMPIFNOT) { jend = pc; break; }
        }
        if (jend < 0) unsafe = true;

        s32 spine[128];
        s32 n_spine = 0;
        for (s32 p = jend + 1; p < back && !unsafe; p++) {
            if (is_jump_op(fn->code[p].op)) break;
            if (target[p]) break;
            if (n_spine < 128) spine[n_spine++] = p;
        }
        free(target);

        /* no mutator anywhere in [header..back] */
        for (s32 pc = header; pc <= back && !unsafe; pc++)
            if (op_is_list_mutator(fn->code[pc].op)) {
                unsafe = true;
                if (getenv("SXL_LH_TRACE"))
                    fprintf(stderr, "[lh]   mutator at pc=%d op=%d\n", pc, (int)fn->code[pc].op);
            }

        /* candidate reads: spine GET_LIST_I whose container register has
         * no writer inside the region; one header per container */
        s32 cons_pc[64], cons_ci[64];
        s32 n_cons = 0;
        s32 cont_b[64], cnt_v[64], flat_v[64];
        s32 n_cont = 0;
        s32 G = GIDS(fn);
        for (s32 si = 0; si < n_spine && !unsafe; si++) {
            s32 p = spine[si];
            IrInstr *in = &fn->code[p];
            if (in->op != OP_GET_LIST_I) continue;
            s32 b = in->b;
            if (b < 0) continue;
            s32 bg = gid_o(fn, b);
            if (bg < 0 || bg > G) continue;
            bool written = false;
            for (s32 pc = header; pc <= back && !written; pc++) {
                s32 d = dst_gid(fn, &fn->code[pc]);
                if (d == bg) written = true;
            }
            if (written) continue;
            int ci = -1;
            for (int q = 0; q < n_cont; q++)
                if (cont_b[q] == b) { ci = q; break; }
            if (ci < 0) {
                if (n_cont >= 64) continue;
                ci = n_cont++;
                cont_b[ci] = b;
                cnt_v[ci] = fn->n_i64++;
                flat_v[ci] = fn->n_i64++;
            }
            if (n_cons >= 64) continue;
            cons_pc[n_cons] = p;
            cons_ci[n_cons] = ci;
            n_cons++;
        }

        if (n_skip < 64) skip_pair[n_skip++] = cur_key;
        if (getenv("SXL_LH_TRACE"))
            fprintf(stderr, "[lh] region hdr=%d back=%d jend=%d spine=%d unsafe=%d n_cons=%d\n",
                    header, back, jend, n_spine, (int)unsafe, n_cons);
        if (unsafe || n_cons == 0) continue;

        /* rewrite the reads in place (pcs recorded on the current layout) */
        for (s32 i = 0; i < n_cons; i++) {
            IrInstr *in = &fn->code[cons_pc[i]];
            in->op = OP_GET_LIST_IC;
            in->imm = ((s64)flat_v[cons_ci[i]] << 32) | (s64)cnt_v[cons_ci[i]];
        }

        /* insert the LIST_HDR block immediately before the header - no
         * removals, so every jump target >= header shifts by n_block */
        s32 n_block = n_cont;
        IrInstr *block = malloc((size_t)n_block * sizeof(IrInstr));
        for (int q = 0; q < n_cont; q++) {
            IrInstr *h = &block[q];
            memset(h, 0, sizeof *h);
            h->op = OP_LIST_HDR;
            h->k = (u8)RK_I64;
            h->a = cnt_v[q];
            h->b = cont_b[q];
            h->c = flat_v[q];
            h->line = fn->code[header].line;
        }
        s32 old_n = fn->n_code;
        IrInstr *out = malloc((size_t)(old_n + n_block) * sizeof(IrInstr));
        memcpy(out, fn->code, (size_t)header * sizeof(IrInstr));
        memcpy(out + header, block, (size_t)n_block * sizeof(IrInstr));
        memcpy(out + header + n_block, fn->code + header,
               (size_t)(old_n - header) * sizeof(IrInstr));
        for (s32 pc = 0; pc < old_n + n_block; pc++)
            if (is_jump_op(out[pc].op)) {
                s64 t = out[pc].imm;
                if (t >= header && t < old_n) out[pc].imm += n_block;
            }
        free(fn->code);
        fn->code = out;
        fn->n_code = old_n + n_block;
        free(block);
        /* loop again: more back-edges may remain */
    }
}

/* ---------- pass 2d: 2x-unrolled dual-accumulator list reduction ----------
 *
 * (see the block comment above pass_licm's implementation for the shape
 * and the correctness argument) */
static void pass_list_reduce(IrFunc *fn) {
    s64 skip_pair[64];
    s32 n_skip = 0;
    for (int round = 0; round < 8; round++) {
        /* first unprocessed back-edge (same scheme as the other passes) */
        s32 back = -1;
        s64 cur_key = 0;
        for (s32 pc = 1; pc < fn->n_code; pc++) {
            if (fn->code[pc].op == OP_JMP && fn->code[pc].imm >= 0 && fn->code[pc].imm < pc) {
                s64 key = ((s64)fn->code[pc].imm << 32) | pc;
                bool seen = false;
                for (s32 q = 0; q < n_skip; q++)
                    if (skip_pair[q] == key) { seen = true; break; }
                if (!seen) { back = pc; cur_key = key; break; }
            }
        }
        if (back < 0) return;
        s32 header = (s32)fn->code[back].imm;

        char *target = calloc((size_t)fn->n_code + 1, 1);
        for (s32 pc = 0; pc < fn->n_code; pc++) {
            if (is_jump_op(fn->code[pc].op)) {
                s64 t = fn->code[pc].imm;
                if (t >= 0 && t < fn->n_code) target[t] = 1;
            }
        }
        bool unsafe = false;
        for (s32 pc = 0; pc < fn->n_code && !unsafe; pc++) {
            if (!is_jump_op(fn->code[pc].op)) continue;
            s64 t = fn->code[pc].imm;
            if (t > header && t < back && (pc < header || pc > back)) unsafe = true;
        }
        s32 jend = -1;
        for (s32 pc = header; pc < back && !unsafe; pc++) {
            if (fn->code[pc].op == OP_JMPIF || fn->code[pc].op == OP_JMPIFNOT) { jend = pc; break; }
        }
        if (jend < 0) unsafe = true;

        s32 spine[128];
        s32 n_spine = 0;
        for (s32 p = jend + 1; p < back && !unsafe; p++) {
            if (is_jump_op(fn->code[p].op)) break;
            if (target[p]) break;
            if (n_spine < 128) spine[n_spine++] = p;
        }
        free(target);

        /* the canonical shape: [MOV tmp<-idx][GET_LIST_IC e][ADD acc][ADD idx+1] */
        s32 p_mov = -1, p_gli = -1, p_acc = -1, p_inc = -1;
        s32 idx_v = -1, s_v = -1, bound_v = -1, one_v = -1, tmp_v = -1, e_v = -1, cont_v = -1;
        s64 packed = 0;
        if (n_spine == 4 && !unsafe) {
            IrInstr *m = &fn->code[spine[0]], *g = &fn->code[spine[1]];
            IrInstr *ac = &fn->code[spine[2]], *inc = &fn->code[spine[3]];
            if (m->op == OP_MOV && m->k == 0 &&
                g->op == OP_GET_LIST_IC && g->k == 0 &&
                ac->op == OP_ADD_I && ac->a == ac->b &&
                inc->op == OP_ADD_I && inc->a == inc->b &&
                ac->c == g->a && g->c == m->a) {
                p_mov = spine[0]; p_gli = spine[1]; p_acc = spine[2]; p_inc = spine[3];
                tmp_v = m->a; idx_v = m->b;
                e_v = g->a; cont_v = g->b; packed = g->imm;
                s_v = ac->a;
                one_v = inc->c;
                /* find the LT that feeds the header's JMPIFNOT */
                s32 lt_pc = -1;
                for (s32 pc = header; pc <= jend; pc++)
                    if (fn->code[pc].op == OP_LT_I && fn->code[pc].a == fn->code[jend].a) { lt_pc = pc; break; }
                if (lt_pc >= 0) {
                    bound_v = fn->code[lt_pc].c;
                    /* the LT's lhs must be the same idx the spine advances */
                    if (fn->code[lt_pc].b != idx_v) bound_v = -1;
                }
                /* one_v must be a const-1 slot: single writer LDC_I imm=1 */
                bool one_ok = false;
                s32 w = -1;
                for (s32 pc = 0; pc < fn->n_code; pc++) {
                    s32 d = dst_gid(fn, &fn->code[pc]);
                    if (d == gid_i(fn, one_v)) { if (w >= 0) { w = -2; break; } w = pc; }
                }
                if (w >= 0 && fn->code[w].op == OP_LDC_I && fn->code[w].imm == 1) one_ok = true;
                /* s must not be used or written anywhere else in the region */
                bool s_clean = true;
                s32 sg = gid_i(fn, s_v);
                for (s32 pc = header; pc <= back && s_clean; pc++) {
                    if (pc == p_acc) continue;
                    s32 u[SXL_IR_MAX_USE];
                    ir_uses(fn, &fn->code[pc], u);
                    for (int k = 0; k < SXL_IR_MAX_USE; k++)
                        if (u[k] == sg) { s_clean = false; break; }
                    s32 d = dst_gid(fn, &fn->code[pc]);
                    if (d == sg) s_clean = false;
                }
                /* idx must be written only by the inc inside the region */
                bool idx_clean = true;
                s32 ig = gid_i(fn, idx_v);
                for (s32 pc = header; pc <= back && idx_clean; pc++) {
                    if (pc == p_inc) continue;
                    s32 d = dst_gid(fn, &fn->code[pc]);
                    if (d == ig) idx_clean = false;
                }
                if (!one_ok || !s_clean || !idx_clean || bound_v < 0) unsafe = true;
            } else {
                unsafe = true;
            }
        } else {
            unsafe = true;
        }

        if (n_skip < 64) skip_pair[n_skip++] = cur_key;
        if (unsafe) {
            if (getenv("SXL_LH_TRACE"))
                fprintf(stderr, "[lr] region hdr=%d back=%d spine=%d rejected\n", header, back, n_spine);
            continue;
        }

        /* fresh vregs: two lane accumulators, the stride const, the
         * narrowed bound, and two read temps */
        s32 s_a = fn->n_i64++, s_b = fn->n_i64++;
        s32 two_v = fn->n_i64++, lim_v = fn->n_i64++;
        s32 e1 = fn->n_i64++, e_t = fn->n_i64++;
        s32 ip1 = fn->n_i64++;   /* idx+1 temp for the second lane read */

        /* --- 1. rewrite the spine in place (pcs still valid) --- */
        fn->code[p_acc].a = s_a; fn->code[p_acc].b = s_a;
        fn->code[p_inc].c = two_v;
        s32 H = header;   /* pre-header insertion point */

        /* --- 2. insert the pre-header block at the header --- */
        IrInstr pre[4];
        memset(pre, 0, sizeof pre);
        pre[0].op = OP_LDC_I; pre[0].k = 0; pre[0].a = s_a; pre[0].imm = 0; pre[0].line = fn->code[H].line;
        pre[1].op = OP_LDC_I; pre[1].k = 0; pre[1].a = s_b; pre[1].imm = 0; pre[1].line = fn->code[H].line;
        pre[2].op = OP_LDC_I; pre[2].k = 0; pre[2].a = two_v; pre[2].imm = 2; pre[2].line = fn->code[H].line;
        pre[3].op = OP_SUB_I; pre[3].k = 0; pre[3].a = lim_v; pre[3].b = bound_v; pre[3].c = one_v; pre[3].line = fn->code[H].line;
        {
            s32 old_n = fn->n_code;
            IrInstr *out = malloc((size_t)(old_n + 4) * sizeof(IrInstr));
            memcpy(out, fn->code, (size_t)H * sizeof(IrInstr));
            memcpy(out + H, pre, 4 * sizeof(IrInstr));
            memcpy(out + H + 4, fn->code + H, (size_t)(old_n - H) * sizeof(IrInstr));
            for (s32 pc = 0; pc < old_n + 4; pc++)
                if (is_jump_op(out[pc].op)) {
                    s64 t = out[pc].imm;
                    if (t >= H && t < old_n) out[pc].imm += 4;
                }
            free(fn->code);
            fn->code = out;
            fn->n_code = old_n + 4;
        }
        /* narrow the header's bound: the LT moved to H+5 (hdr LT was at
         * jend-1... recompute: the LT feeding the JMPIFNOT) */
        for (s32 pc = H; pc <= jend + 4; pc++)
            if (fn->code[pc].op == OP_LT_I && fn->code[pc].b == idx_v &&
                fn->code[pc].c == bound_v) { fn->code[pc].c = lim_v; break; }
        /* the back-edge and the exit shifted by 4: recompute the exit */
        s32 T = (s32)fn->code[jend + 4].imm;   /* the header JMPIFNOT's target */

        /* --- 3. insert the tail + combine block at the exit --- */
        IrInstr tail[6];
        memset(tail, 0, sizeof tail);
        tail[0].op = OP_LT_I;  tail[0].k = 0; tail[0].a = e_t; tail[0].b = idx_v; tail[0].c = bound_v; tail[0].line = fn->code[T < fn->n_code ? T : fn->n_code - 1].line;
        tail[1].op = OP_JMPIFNOT; tail[1].k = 0; tail[1].a = e_t; tail[1].imm = 4;
        tail[2].op = OP_GET_LIST_IC; tail[2].k = 0; tail[2].a = e_t; tail[2].b = cont_v; tail[2].c = idx_v; tail[2].imm = packed; tail[2].line = fn->code[H + 4].line;
        tail[3].op = OP_ADD_I; tail[3].k = 0; tail[3].a = s_a; tail[3].b = s_a; tail[3].c = e_t; tail[3].line = fn->code[H + 4].line;
        tail[4].op = OP_ADD_I; tail[4].k = 0; tail[4].a = s_v; tail[4].b = s_v; tail[4].c = s_a; tail[4].line = fn->code[H + 4].line;
        tail[5].op = OP_ADD_I; tail[5].k = 0; tail[5].a = s_v; tail[5].b = s_v; tail[5].c = s_b; tail[5].line = fn->code[H + 4].line;
        {
            s32 old_n = fn->n_code;
            s32 Tc = T;   /* T < old_n by construction (the old exit code) */
            IrInstr *out = malloc((size_t)(old_n + 6) * sizeof(IrInstr));
            memcpy(out, fn->code, (size_t)Tc * sizeof(IrInstr));
            memcpy(out + Tc, tail, 6 * sizeof(IrInstr));
            memcpy(out + Tc + 6, fn->code + Tc, (size_t)(old_n - Tc) * sizeof(IrInstr));
            for (s32 pc = 0; pc < old_n + 6; pc++) {
                if (!is_jump_op(out[pc].op)) continue;
                s64 t = out[pc].imm;
                if (t >= Tc && t < old_n) out[pc].imm += 6;
            }
            /* the tail's own JMPIFNOT skips to the first combine (Tc+4) -
             * the shift loop above moved its relative target; re-point it */
            out[Tc + 1].imm = Tc + 4;
            /* the header's JMPIFNOT must enter the TAIL (Tc), not the
             * shifted old exit - the shift loop moved it to Tc+6 */
            out[jend + 4].imm = Tc;
            free(fn->code);
            fn->code = out;
            fn->n_code = old_n + 6;
        }
        /* the second-lane read: MUST land BEFORE the stride bump (the
         * inc ADD) - inserting it before the back-edge put it after
         * idx += 2, so ip1 = (idx+2)+1 = idx+3 and every lane-2 read
         * skipped an element (and walked OOB on the last one) */
        {
            s32 be = p_inc + 4;   /* the inc's shifted pc (pre-header +4) */
            if (be < fn->n_code && fn->code[be].op == OP_ADD_I) {
                /* lane 2 reads flat[idx+1]: bump a temp by one FIRST (the
                 * stride ADD already ran with two, so reading idx here
                 * would fetch flat[idx+2] and skip every other element) */
                IrInstr lane[3];
                memset(lane, 0, sizeof lane);
                lane[0].op = OP_ADD_I; lane[0].k = 0; lane[0].a = ip1; lane[0].b = idx_v; lane[0].c = one_v; lane[0].line = fn->code[be].line;
                lane[1].op = OP_GET_LIST_IC; lane[1].k = 0; lane[1].a = e1; lane[1].b = cont_v; lane[1].c = ip1; lane[1].imm = packed; lane[1].line = fn->code[be].line;
                lane[2].op = OP_ADD_I; lane[2].k = 0; lane[2].a = s_b; lane[2].b = s_b; lane[2].c = e1; lane[2].line = fn->code[be].line;
                IrInstr *out = malloc((size_t)(fn->n_code + 3) * sizeof(IrInstr));
                memcpy(out, fn->code, (size_t)be * sizeof(IrInstr));
                memcpy(out + be, lane, 3 * sizeof(IrInstr));
                memcpy(out + be + 3, fn->code + be, (size_t)(fn->n_code - be) * sizeof(IrInstr));
                for (s32 pc = 0; pc < fn->n_code + 3; pc++) {
                    if (!is_jump_op(out[pc].op)) continue;
                    s64 t = out[pc].imm;
                    if (t >= be && t < fn->n_code) out[pc].imm += 3;
                }
                /* the back-edge itself moved to be+3 and still targets H+4 */
                free(fn->code);
                fn->code = out;
                fn->n_code += 3;
            }
        }
        if (getenv("SXL_LH_TRACE"))
            fprintf(stderr, "[lr] region hdr=%d->%d reduced (s=%d lanes %d/%d)\n",
                    header, H + 4, s_v, s_a, s_b);
    }
}

static void pass_licm(IrFunc *fn) {
    /* v1.21.0-wip: barren-region fix - the old code RETURNED when the
     * first back-edge's region had nothing to hoist, so every loop after
     * a barren one (e.g. the append/setup loops that precede the compute
     * loop in virtually every benchmark) never got LICM at all. Barren
     * (header,back) pairs are now marked and the scan moves on to the
     * next back-edge; pairs that DID hoist stay re-analyzable so a
     * mutation can cascade. */
    s64 skip_pair[64];
    s32 n_skip = 0;
    for (int round = 0; round < 8; round++) {
        /* find the first back-edge whose region was not already found
         * barren (same (header,back) pair) */
        s32 back = -1;
        s64 cur_key = 0;
        for (s32 pc = 1; pc < fn->n_code; pc++) {
            if (fn->code[pc].op == OP_JMP && fn->code[pc].imm >= 0 && fn->code[pc].imm < pc) {
                s64 key = ((s64)fn->code[pc].imm << 32) | pc;
                bool seen = false;
                for (s32 q = 0; q < n_skip; q++)
                    if (skip_pair[q] == key) { seen = true; break; }
                if (!seen) { back = pc; cur_key = key; break; }
            }
        }
        if (back < 0) return;
        s32 header = (s32)fn->code[back].imm;

        /* jump-target bitmap for the whole function */
        char *target = calloc((size_t)fn->n_code + 1, 1);
        for (s32 pc = 0; pc < fn->n_code; pc++) {
            if (is_jump_op(fn->code[pc].op)) {
                s64 t = fn->code[pc].imm;
                if (t >= 0 && t < fn->n_code) target[t] = 1;
            }
        }
        /* no jump from outside the region may land inside the body */
        bool unsafe = false;
        for (s32 pc = 0; pc < fn->n_code && !unsafe; pc++) {
            if (!is_jump_op(fn->code[pc].op)) continue;
            s64 t = fn->code[pc].imm;
            if (t > header && t < back && (pc < header || pc > back)) unsafe = true;
        }

        /* the header's conditional exit: first conditional jump at/after
         * the header */
        s32 jend = -1;
        for (s32 pc = header; pc < back && !unsafe; pc++) {
            if (fn->code[pc].op == OP_JMPIF || fn->code[pc].op == OP_JMPIFNOT) { jend = pc; break; }
        }
        if (jend < 0) unsafe = true;

        /* spine walk: from the instruction after the conditional exit to
         * the back-edge, stopping at any jump or jump target */
        s32 spine[128];
        s32 n_spine = 0;
        for (s32 p = jend + 1; p < back && !unsafe; p++) {
            if (is_jump_op(fn->code[p].op)) break;      /* branchy body    */
            if (target[p]) break;                        /* entry from afar */
            if (n_spine < 128) spine[n_spine++] = p;
        }

        s32 G = GIDS(fn);
        /* writer census: how many instructions write each register, and
         * where the single writer sits (-1 = prologue/param/unwritten) */
        s32 *wcount = calloc((size_t)G + 1, sizeof(s32));
        s32 *wpos   = calloc((size_t)G + 1, sizeof(s32));
        for (s32 i = 0; i < G + 1; i++) wpos[i] = -1;
        for (s32 pc = 0; pc < fn->n_code; pc++) {
            s32 d = dst_gid(fn, &fn->code[pc]);
            if (d >= 0 && d <= G) { wcount[d]++; wpos[d] = pc; }
        }
        /* v1.34.0 FIX (bug 4): a register written ANYWHERE inside
         * [header..back] is loop-carried - even when dst_gid's census
         * misses the writer (the range lowering's induction write is
         * invisible to it). The census-only rule let `t = I2F(i)` of a
         * range variable hoist out of its own loop, freezing every
         * `i / c` expression at the initial value. */
        char *wloop = calloc((size_t)G + 1, 1);
        for (s32 pc = header; pc <= back; pc++) {
            s32 d = dst_gid(fn, &fn->code[pc]);
            if (d >= 0 && d <= G) wloop[d] = 1;
        }
        /* header touch set: registers the per-iteration condition reads or
         * writes - hoisted destinations must avoid all of them */
        char *hdr = calloc((size_t)G + 1, 1);
        for (s32 pc = header; pc <= jend; pc++) {
            s32 u[SXL_IR_MAX_USE];
            ir_uses(fn, &fn->code[pc], u);
            for (int k = 0; k < SXL_IR_MAX_USE; k++)
                if (u[k] >= 0 && u[k] <= G) hdr[u[k]] = 1;
            s32 d = dst_gid(fn, &fn->code[pc]);
            if (d >= 0 && d <= G) hdr[d] = 1;
        }

        char *invariant = calloc((size_t)fn->n_code + 1, 1);
        s32 hoist[128];
        s32 n_hoist = 0;
        for (s32 si = 0; si < n_spine; si++) {
            s32 p = spine[si];
            IrInstr *in = &fn->code[p];
            if (!op_hoistable(in->op)) continue;
            s32 d = dst_gid(fn, in);
            if (d < 0 || d > G) continue;
            if (wcount[d] != 1) continue;               /* single writer   */
            if (hdr[d]) continue;                       /* header-untouched */
            s32 u[SXL_IR_MAX_USE];
            ir_uses(fn, in, u);
            bool inv = true;
            for (int k = 0; k < SXL_IR_MAX_USE && inv; k++) {
                s32 g = u[k];
                if (g < 0 || g > G) continue;
                if (wloop[g]) { inv = false; break; }   /* loop-carried  */
                if (wcount[g] == 0) continue;           /* param/prologue  */
                if (wcount[g] == 1) {
                    s32 q = wpos[g];
                    if (q < header) continue;           /* defined earlier */
                    if (q < back && invariant[q]) continue; /* hoisted earlier */
                }
                inv = false;
            }
            if (!inv) continue;
            invariant[p] = true;
            if (n_hoist < 128) hoist[n_hoist++] = p;
        }
        free(invariant);
        free(hdr);
        free(wcount);
        free(wpos);
        free(wloop);
        free(target);

        if (n_skip < 64) skip_pair[n_skip++] = cur_key;
        if (unsafe || n_hoist == 0) continue;   /* barren: next back-edge */

        /* compact the array without the hoisted instructions, then insert
         * the hoisted block right before the header. No hoisted instruction
         * precedes the header in the original layout (all sit in the spine,
         * after the conditional exit), so the header's position in the
         * compacted array is unchanged - the block simply lands at
         * [header, header + n_hoist). Jump targets need BOTH fixups, in
         * order: first the old-pc -> compacted-pc map (the same remap the
         * v1.9.0 DCE needed), then the insertion shift. A target can never
         * point at a hoisted instruction: the spine walk stops at jump
         * targets, so no hoisted position is a target. */
        IrInstr *block = malloc((size_t)n_hoist * sizeof(IrInstr));
        s32 w = 0;
        for (s32 si = 0; si < n_spine; si++)
            for (s32 hi = 0; hi < n_hoist; hi++)
                if (hoist[hi] == spine[si]) block[w++] = fn->code[spine[si]];
        IrInstr *tmp = malloc((size_t)fn->n_code * sizeof(IrInstr));
        char *is_hoisted = calloc((size_t)fn->n_code + 1, 1);
        for (s32 hi = 0; hi < n_hoist; hi++) is_hoisted[hoist[hi]] = 1;
        s32 old_n = fn->n_code;
        s32 *pcmap = malloc((size_t)(old_n + 1) * sizeof(s32));
        s32 tw = 0;
        for (s32 pc = 0; pc < old_n; pc++) {
            pcmap[pc] = tw;
            if (!is_hoisted[pc]) tmp[tw++] = fn->code[pc];
        }
        pcmap[old_n] = tw;
        /* the pre-header goes immediately before the loop header - NOT at
         * the array front. The header's compacted position (pcmap[header])
         * is where the block lands; every hoisted instruction sits after
         * the header in the original layout, so nothing the block reads
         * can be defined after it. */
        s32 h2 = pcmap[header];
        s32 new_n = tw + n_hoist;
        IrInstr *out = malloc((size_t)new_n * sizeof(IrInstr));
        memcpy(out, tmp, (size_t)h2 * sizeof(IrInstr));
        memcpy(out + h2, block, (size_t)n_hoist * sizeof(IrInstr));
        memcpy(out + h2 + n_hoist, tmp + h2, (size_t)(tw - h2) * sizeof(IrInstr));
        /* fix jump targets: compacted position first, then the shift */
        for (s32 pc = 0; pc < new_n; pc++) {
            if (is_jump_op(out[pc].op)) {
                s64 t = out[pc].imm;
                if (t < 0) t = 0;
                if (t > old_n) t = old_n;
                s32 t2 = pcmap[t];
                if (t2 >= h2) t2 += n_hoist;
                out[pc].imm = t2;
            }
        }
        free(fn->code);
        fn->code = out;
        fn->n_code = new_n;
        free(block);
        free(tmp);
        free(is_hoisted);
        free(pcmap);
        /* loop again: more back-edges may remain */
    }
}

/* ---------- pass 3: inline small straight-line functions ---------- */
static bool fn_is_inlineable(IrFunc *fn) {
    if (fn->n_code > 48 || fn->n_params > 4) return false;
    for (s32 p = 0; p < fn->n_params; p++)
        if (fn->param_kinds[p] != RK_I64 && fn->param_kinds[p] != RK_F64) return false;
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        switch (fn->code[pc].op) {
            case OP_JMP: case OP_JMPIF: case OP_JMPIFNOT:
            case OP_CALL_USER: case OP_CALL_BUILTIN: case OP_CALL_GNAME:
            case OP_CALL_DYN: case OP_CALL_METHOD: case OP_APPEND:
            case OP_BIN_DYN: case OP_UN_DYN: case OP_PRINT:
            case OP_INDEX_DYN: case OP_SET_INDEX_DYN:
            case OP_GET_GLOBAL: case OP_SET_GLOBAL:
                return false;
            case OP_RET:
                if (pc != fn->n_code - 1) return false;
                break;
            default: break;
        }
    }
    /* a callee returning None cannot inline: the tail would need to box a
     * None value and the caller's const pool has no None entry */
    if (fn->code[fn->n_code - 1].op == OP_RET && fn->code[fn->n_code - 1].k == IR_RET_NONE)
        return false;
    return fn->n_code >= 1 && fn->code[fn->n_code - 1].op == OP_RET;
}

static void pass_inline(IrFunc *fn) {
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        IrInstr *in = &fn->code[pc];
        if (in->op != OP_CALL_USER) continue;
        IrFunc *callee = (in->b >= 0 && in->b < g_ir_registry_n) ? g_ir_registry[in->b] : NULL;
        if (!callee || callee == fn || !fn_is_inlineable(callee)) continue;
        if (in->c != callee->n_params) continue;
        s32 argbase = (s32)in->imm;
        s32 i_base = fn->n_i64, f_base = fn->n_f64, o_base = fn->n_obj;
        IrInstr *body = malloc((callee->n_code + callee->n_params + 2) * sizeof(IrInstr));
        s32 w = 0;
        for (s32 p = 0; p < callee->n_params; p++) {
            IrInstr u = {0};
            u.op = OP_UNBOX;
            u.k = callee->param_kinds[p] == RK_F64 ? RK_F64 : RK_I64;
            u.a = callee->param_kinds[p] == RK_F64 ? f_base + p : i_base + p;
            u.b = argbase + p;
            u.line = in->line;
            body[w++] = u;
        }
        for (s32 q = 0; q < callee->n_code - 1; q++) {
            IrInstr c = callee->code[q];
            if (c.op == OP_RET) continue;
            if (c.a >= 0) {
                if (c.a < callee->n_i64) c.a += i_base;
                else if (c.a < callee->n_i64 + callee->n_f64) c.a = f_base + (c.a - callee->n_i64);
                else c.a = o_base + (c.a - callee->n_i64 - callee->n_f64);
            }
            if (c.b >= 0) {
                if (c.b < callee->n_i64) c.b += i_base;
                else if (c.b < callee->n_i64 + callee->n_f64) c.b = f_base + (c.b - callee->n_i64);
                else c.b = o_base + (c.b - callee->n_i64 - callee->n_f64);
            }
            if (c.c >= 0) {
                if (c.c < callee->n_i64) c.c += i_base;
                else if (c.c < callee->n_i64 + callee->n_f64) c.c = f_base + (c.c - callee->n_i64);
                else c.c = o_base + (c.c - callee->n_i64 - callee->n_f64);
            }
            body[w++] = c;
        }
        IrInstr *ret = &callee->code[callee->n_code - 1];
        IrInstr out = {0};
        out.line = in->line;
        if (ret->k == RK_I64)      { out.op = OP_BOX; out.k = RK_I64; out.a = in->a; out.b = i_base + ret->a; }
        else if (ret->k == RK_F64) { out.op = OP_BOX; out.k = RK_F64; out.a = in->a; out.b = f_base + ret->a; }
        else                       { out.op = OP_MOV; out.k = RK_OBJ; out.a = in->a; out.b = o_base + ret->a; }
        body[w++] = out;
        fn->n_i64 += callee->n_i64;
        fn->n_f64 += callee->n_f64;
        fn->n_obj += callee->n_obj;
        s32 total = w;
        fn->code = realloc(fn->code, (fn->n_code + total) * sizeof(IrInstr));
        memmove(&fn->code[pc + total], &fn->code[pc + 1], (fn->n_code - pc - 1) * sizeof(IrInstr));
        memcpy(&fn->code[pc], body, total * sizeof(IrInstr));
        fn->n_code += total - 1;
        free(body);
        /* v1.9.0 fix: inserting the body shifts every later instruction,
         * so jumps with targets past the call site must shift too. The
         * inlined body itself never jumps (fn_is_inlineable rejects that),
         * and a target equal to the call site lands on the first body
         * instruction - which is the same pc - so only targets > pc move. */
        for (s32 q = 0; q < fn->n_code; q++) {
            IrInstr *j = &fn->code[q];
            if (j->op != OP_JMP && j->op != OP_JMPIF && j->op != OP_JMPIFNOT)
                continue;
            if ((s32)j->imm > pc) j->imm += total - 1;
        }
        pc += total - 1;
    }
}

static void opt_trace(IrFunc *fn, const char *tag) {
    if (!getenv("SXL_OPT_TRACE")) return;
    fprintf(stderr, "[opt] after %s: n_code=%d\n", tag, fn->n_code);
    for (s32 pc = 0; pc < fn->n_code; pc++)
        fprintf(stderr, "[opt]   pc=%d op=%d a=%d b=%d c=%d imm=%ld\n",
                pc, fn->code[pc].op, fn->code[pc].a, fn->code[pc].b,
                fn->code[pc].c, (long)fn->code[pc].imm);
}

void sxl_ir_opt(IrFunc *fn) {
    if (sxl_opt_level <= 0) return;
    opt_trace(fn, "entry");
    const char *skip = getenv("SXL_SKIP_PASS");   /* pass-bisection helper */
    if (sxl_opt_level >= 1 && (!skip || strcmp(skip, "constfold") != 0)) pass_constfold(fn);
    if (sxl_opt_level >= 2) {
        for (int round = 0; round < 2; round++) {
            int changes = 0;
            if (!skip || strcmp(skip, "dce") != 0) changes = pass_dce(fn);
            if (!skip || strcmp(skip, "constprop") != 0) pass_constprop(fn, &changes);
            if (!skip || strcmp(skip, "copyprop") != 0) changes += pass_copyprop(fn);
            if (!changes) break;
        }
        if (!skip || strcmp(skip, "licm") != 0) pass_licm(fn);
        opt_trace(fn, "after_licm");
        if (!skip || strcmp(skip, "listhoist") != 0) pass_list_hoist(fn);
        /* v1.39.0: the vector pre-loop wraps i64 sums (paddq), which is
         * no longer the language semantics - integer overflow promotes to
         * an exact bigint. The rewrite is disabled until its accumulators
         * grow overflow detection; scalar loops remain exact everywhere. */
        if (!skip || strcmp(skip, "listreduce") != 0) { /* pass_list_reduce(fn); */ (void)pass_list_reduce; }
        if (!skip || strcmp(skip, "cse") != 0) pass_cse(fn);
        if (!skip || strcmp(skip, "strength") != 0) pass_strength(fn);
        if (!skip || strcmp(skip, "dce") != 0) pass_dce(fn);
        opt_trace(fn, "level2");
    }
    if (sxl_opt_level >= 3) {
        if (!skip || strcmp(skip, "inline") != 0) pass_inline(fn);
        int changes = 0;
        if (!skip || strcmp(skip, "constprop") != 0) pass_constprop(fn, &changes);
        if (changes && (!skip || strcmp(skip, "dce") != 0)) pass_dce(fn);
    }
    opt_trace(fn, "done");
}
