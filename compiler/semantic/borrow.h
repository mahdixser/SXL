/*
 * SXL - Ownership & borrow checker (Phase 5, v1.7.0).
 *
 * Goal
 * ----
 * The dynamic evaluator is reference-counted, so memory safety is already
 * free at runtime. The borrow checker adds *static* safety: it catches
 * use-after-move and double-move at compile time, before any code runs,
 * exactly the way Rust does. The model is deliberately smaller than Rust's:
 *
 *   - Every name in scope has one of four states:
 *       OWNED   - bound to a heap value; can be read, written, moved or
 *                 borrowed.
 *       MOVED   - the value was transferred elsewhere via `move x`; any
 *                 later read of `x` is a use-after-move error.
 *       FREED   - the binding was explicitly released via `del x`; any
 *                 later read is a use-after-free error.
 *       BORROWED_MUT - a `&mut` alias of `x` exists; until that alias is
 *                 dropped, `x` may be read but not moved or aliased again.
 *
 *   - `move x` is the only operation that *moves* a binding (it leaves the
 *     source in the MOVED state). `del x` leaves it in the FREED state.
 *     Plain `y = x` is still a copy (the dynamic evaluator is refcounted,
 *     so this is sound and matches Python intuition); we do not enforce
 *     uniqueness on copies in this cut.
 *
 *   - Loops: a binding moved inside a loop body is conservatively marked
 *     MOVED at the loop exit only if the move is unconditional; a move on
 *     one branch of an `if` is "killed" (re-OWNED) only at control-flow
 *     join points where every path re-owns it. This is a flow-insensitive
 *     approximation: false positives are possible, false negatives are not.
 *
 *   - The checker is opt-in (`sxl run --borrow-check` / `sxl check
 *     --borrow-check`). Without the flag, SXL behaves exactly as before.
 *
 * What v1.10.0 added (Phase 4 completion):
 *   - Interprocedural ownership contracts: function summaries record
 *     which parameters the body consumes (`move p` / `del p`); passing
 *     `move x` to a non-consuming parameter is an error.
 *   - Element move-out: `move xs[i]` with a literal i tracks the slot -
 *     reads of a moved slot are use-after-move, re-owning is assignment.
 *
 * What this cut still deliberately does NOT do:
 *   - Lifetimes / aliasing across function boundaries (no `&'a T` yet).
 *   - Dynamic-index element moves (only literal indices are tracked).
 *   - Borrow tracking on attribute accesses.
 *   - Move-out of struct fields (no structs in the typed subset yet).
 *
 * The checker reuses the same diagnostic sink as the type checker so error
 * formatting is identical.
 */
#ifndef SXL_BORROW_H
#define SXL_BORROW_H

#include "ast.h"

/* Same diagnostic sink shape as the type checker (see typecheck.h). The
 * borrow checker is independent of the type checker and does not require
 * --strict-types to be set. */
typedef void (*SxlBorrowErrorSink)(const char *file, int line,
                                   const char *message, void *ud);

/* Walk `program` and report ownership/borrow violations via the sink.
 * Returns the number of errors found (0 = ok). The walk is per-function:
 * each function body is analysed in isolation with a fresh state, since
 * moves do not flow across call boundaries in this cut (callers always
 * copy). Top-level statements are analysed in the global "function". */
int sxl_borrow_check(const AstBlock *program, const char *file,
                     SxlBorrowErrorSink on_error, void *ud);

#endif /* SXL_BORROW_H */
