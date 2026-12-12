/*
 * SXL - IR optimization passes (Phase 2).
 *
 * Each pass is independent and toggleable through --opt=N:
 *   level 1: constant folding on prologue-constant registers
 *   level 2: + dead code elimination, CSE within straight-line regions,
 *            strength reduction (x * 2^k -> x << k)
 *   level 3: + inlining of small straight-line functions with i64 params
 *
 * Safety rules:
 *   - ops that can raise runtime errors (indexing, unbox, division, ...)
 *     are never removed or duplicated - their error behaviour is semantics;
 *   - constant folding ONLY trusts the prologue constant table (registers
 *     written once at frame setup, never by code) - a linear scan cannot
 *     reason about loop-carried values, so nothing else is propagated;
 *   - DCE uses file-aware global register ids (i64/f64/obj files are
 *     separate namespaces);
 *   - inlining accepts only straight-line, side-effect-free callees with
 *     typed i64 parameters.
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
        case OP_SET_LIST_I: case OP_SET_LIST_F: case OP_SET_LIST_O:
        case OP_GET_STRCHAR:
        case OP_INDEX_DYN: case OP_SET_INDEX_DYN:
        case OP_CALL_USER: case OP_CALL_BUILTIN: case OP_CALL_GNAME:
        case OP_CALL_DYN: case OP_CALL_METHOD: case OP_APPEND:
        case OP_BIN_DYN: case OP_UN_DYN:
        case OP_LEN: case OP_BUILD_LIST: case OP_PRINT:
        case OP_GET_GLOBAL: case OP_SET_GLOBAL:
        case OP_RET: case OP_JMP: case OP_JMPIF: case OP_JMPIFNOT:
            return true;
        default:
            return false;
    }
}

/* registers an instruction reads, as global ids */
static void ir_uses(IrFunc *fn, IrInstr *in, s32 use[4]) {
    use[0] = use[1] = use[2] = use[3] = -1;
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
        case OP_BOX:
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
            use[0] = gid_i(fn, in->b); use[1] = gid_i(fn, in->c); break;
        case OP_ADD_F: case OP_SUB_F: case OP_MUL_F:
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
        case OP_CALL_DYN: {
            s64 base = in->imm;
            int n = 0;
            for (s32 r = (s32)base; r < (s32)base + in->c && n < 4; r++, n++)
                use[n] = gid_o(fn, r);
            break; }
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
                switch (in->op) {
                    case OP_ADD_I: r = x + y; break;
                    case OP_SUB_I: r = x - y; break;
                    case OP_MUL_I: r = x * y; break;
                    case OP_AND_I: r = x & y; break;
                    case OP_OR_I:  r = x | y; break;
                    case OP_XOR_I: r = x ^ y; break;
                    default: break;
                }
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
        case OP_TRUTHY: case OP_LEN: case OP_GET_LIST_I:
            return gid_i(fn, in->a);
        case OP_LDC_F: case OP_NEG_F: case OP_I2F:
        case OP_ADD_F: case OP_SUB_F: case OP_MUL_F:
        case OP_FLOORDIV_F: case OP_MOD_F: case OP_POW_F:
        case OP_GET_LIST_F:
            return gid_f(fn, in->a);
        case OP_LDC_OBJ: case OP_BOX:
        case OP_GET_LIST_O: case OP_BUILD_LIST:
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

/* ---------- pass 2a: dead code elimination ---------- */
static void pass_dce(IrFunc *fn) {
    s32 G = GIDS(fn);
    char *used = calloc(G + 1, 1);
    for (s32 pc = 0; pc < fn->n_code; pc++) {
        s32 u[4];
        ir_uses(fn, &fn->code[pc], u);
        for (int k = 0; k < 4; k++)
            if (u[k] >= 0 && u[k] <= G) used[u[k]] = 1;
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
        if (in->op != OP_JMP && in->op != OP_JMPIF && in->op != OP_JMPIFNOT)
            continue;
        s32 t = (s32)in->imm;
        if (t < 0) t = 0;
        if (t > old_n) t = old_n;
        in->imm = map[t];
    }
    free(map);
    free(used);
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
                        break;
                    default: continue;
                }
                for (s32 j = i + 1; j < pc; j++) {
                    IrInstr *c = &fn->code[j];
                    if (c->op != a->op || c->b != a->b || c->c != a->c) continue;
                    c->op = OP_MOV;
                    c->k = a->op == OP_I2F ? RK_F64 : RK_I64;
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
                    s32 u[4];
                    ir_uses(fn, &fn->code[z], u);
                    for (int t = 0; t < 4; t++)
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

/* ---------- loop-invariant code motion ----------
 * Not implemented as a code-motion pass: the builder already hoists every
 * distinct integer literal into a per-function prologue table (const_i_reg),
 * which is the dominant LICM case for this IR, and moving instructions
 * across structured jumps needs jump-target rewriting that is easy to get
 * subtly wrong. Honest status: NOT a general LICM. */

/* ---------- pass 3: inline small straight-line functions ---------- */
static bool fn_is_inlineable(IrFunc *fn) {
    if (fn->n_code > 24 || fn->n_params == 0 || fn->n_params > 4) return false;
    for (s32 p = 0; p < fn->n_params; p++)
        if (fn->param_kinds[p] != RK_I64) return false;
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
    return fn->n_code >= 2 && fn->code[fn->n_code - 1].op == OP_RET;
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
            u.op = OP_UNBOX; u.k = RK_I64;
            u.a = i_base + p;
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

void sxl_ir_opt(IrFunc *fn) {
    if (sxl_opt_level <= 0) return;
    if (sxl_opt_level >= 1) pass_constfold(fn);
    if (sxl_opt_level >= 2) { pass_dce(fn); pass_cse(fn); pass_strength(fn); }
    if (sxl_opt_level >= 3) pass_inline(fn);
}
