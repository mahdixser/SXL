/*
 * SXL - x86-64 JIT backend (Phase 3, v1.8.0).
 *
 * Compiles an IrFunc's body to native x86-64 machine code, written into
 * mmap'd executable memory, and runs it directly - no interpretation.
 *
 * This is the real Phase 3 / v2.0-roadmap native execution path. It does
 * NOT go through a C compiler (that's the AOT c_emit path, Phase 4); it
 * emits machine bytes directly and jumps to them.
 *
 * What it compiles natively (v1.9.0, Phase 3 completion):
 *   - i64 and f64 register file (mapped to a single VmFrame: ri[], rf[], ro[])
 *   - integer arithmetic: ADD/SUB/MUL/DIV (-> f64)/FLOORDIV/MOD (Python
 *     sign-adjusted)/AND/OR/XOR/SHL/SHR/NEG/BITNOT; DIV/FLOORDIV/MOD check
 *     for a zero divisor and raise through the step path like the VM
 *   - integer comparisons -> 0/1 (SETcc)
 *   - float arithmetic: ADD/SUB/MUL/NEG (SSE2)
 *   - float comparisons -> 0/1 (UCOMISD+SETcc with IEEE-754 NaN rules)
 *   - I2F / F2I conversions
 *   - LDC_I / LDC_F / LDC_OBJ / MOV (all kinds) / BOX / BOX_RELEASE
 *   - control flow: JMP / JMPIF / JMPIFNOT (rel32 jumps, patched after emit)
 *   - CALL_USER: direct call into sxl_vm_call, so a JIT'd caller runs its
 *     loop natively and the callee (JIT'd or interpreted) is one C call away
 *   - RET: i64 (box_i), f64 (box_f), OBJ (retain helper) or none
 *
 * Every other op (builtins, dynamic calls, indexing, globals, print, ...)
 * is emitted as a single `call` to sxl_jit_step, which executes exactly
 * that one instruction with the interpreter's semantics against the live
 * frame and returns the next pc. On an error the step reports it through
 * `ok` and the JIT'd code returns immediately, so behaviour is identical
 * to the interpreter everywhere.
 *
 * The JIT is opt-in (`sxl run --jit` or `sxl jit <file>`). The
 * all-or-nothing pre-check of v1.8.0 is gone: only an internal size cap
 * (n_code > 8192) leaves a function wholly on the interpreter, and the
 * `[jit]` stats line reports how many ops were executed via the step
 * helper so you can see how native a program really ran.
 *
 * Safety:
 *   - exec memory is allocated RW, written, then mprotect'd to R-X. Never
 *     writable and executable at the same time (W^X).
 *   - the JIT'd function receives the same (VmFrame*, IrFunc*, SxlScope*,
 *     SxlLoc*, bool*) arguments the interpreter uses, so it can call back
 *     into the runtime for any op it doesn't lower natively.
 *   - the entry stub saves callee-saved registers (rbx, r12-r15, rbp) and
 *     the exit stub restores them, so the JIT'd code is a well-behaved
 *     C function from the caller's perspective.
 */
#ifndef SXL_JIT_H
#define SXL_JIT_H

#include "../ir/ir.h"
#include "../semantic/eval.h"

/* Per-program JIT state. Created once per program run, holds the pool of
 * compiled function bodies. Reset between program runs (like the VM
 * registry). */
typedef struct SxlJitCtx SxlJitCtx;

SxlJitCtx *sxl_jit_ctx_new(void);
void       sxl_jit_ctx_free(SxlJitCtx *ctx);
void       sxl_jit_ctx_reset(SxlJitCtx *ctx);

/* Try to JIT-compile `fn`. On success, fn->jit_entry is set to a function
 * pointer that the VM can call instead of the interpreter loop; returns
 * true. On failure (unsupported op, OOM, etc.), leaves fn->jit_entry NULL
 * and returns false - the VM falls back to interpretation. The ctx owns
 * the emitted code's memory. */
bool sxl_jit_compile(SxlJitCtx *ctx, IrFunc *fn);

/* Stats: number of functions JIT-compiled, number that fell back. */
typedef struct {
    int compiled;
    int fell_back;
    size_t code_bytes;
} SxlJitStats;

void sxl_jit_stats(const SxlJitCtx *ctx, SxlJitStats *out);
void sxl_jit_stats_reset(SxlJitCtx *ctx);

/* The JIT entry point signature. Matches what sxl_vm_call passes in,
 * minus the IrFunc* (the JIT'd code already knows its own fn). The frame
 * is pre-populated with parameters and constants by the VM prologue, the
 * same way the interpreter expects it. `loc` is a pointer to the caller's
 * SxlLoc: SxlLoc is a 16-byte struct and passing it by value would
 * consume a second argument register (v1.8.0's prologue misaccounted for
 * this; the pointer form keeps rdi/rsi/rdx/rcx = frame/globals/loc/ok). */
typedef SxlValue (*SxlJitEntry)(void *frame,     /* VmFrame*  */
                                SxlScope *globals,
                                SxlLoc *loc,
                                bool *ok);

#endif /* SXL_JIT_H */
