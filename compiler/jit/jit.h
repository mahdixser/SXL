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
 * What it compiles natively (the hot inner loop of numeric programs):
 *   - i64 and f64 register file (mapped to a single VmFrame: ri[], rf[], ro[])
 *   - integer arithmetic: ADD/SUB/MUL/AND/OR/XOR/SHL/SHR/NEG/BITNOT
 *   - integer comparisons -> 0/1 (SETcc)
 *   - float arithmetic: ADD/SUB/MUL/DIV/NEG (SSE2)
 *   - float comparisons -> 0/1 (UCOMISS+SETcc)
 *   - I2F / F2I conversions
 *   - LDC_I / LDC_F / MOV (same-kind) / OP_BOX_RELEASE (i64/f64 -> obj)
 *   - control flow: JMP / JMPIF / JMPIFNOT (rel32 jumps, patched after emit)
 *   - RET (i64/f64/none) - writes boxed result and returns
 *
 * What falls back to a C helper call (emitted as a single `call rel32`):
 *   - anything touching OBJ registers (lists, dicts, strings, calls)
 *   - division/modulo (need runtime error on divide-by-zero)
 *   - OP_UNBOX (type-check failure is a runtime error)
 *   - all CALL_* opcodes (the call goes through the normal VM dispatch)
 *
 * The JIT is opt-in (`sxl run --jit` or `sxl jit <file>`). When a function
 * cannot be JIT-compiled (uses unsupported ops, or is too large), it is
 * silently left on the interpreter - the program keeps its exact
 * semantics. This matches the IR VM's existing fallback philosophy.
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
 * same way the interpreter expects it. */
typedef SxlValue (*SxlJitEntry)(void *frame,     /* VmFrame*  */
                                SxlScope *globals,
                                SxlLoc loc,
                                bool *ok);

#endif /* SXL_JIT_H */
