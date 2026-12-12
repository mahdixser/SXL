/*
 * SXL - Arena allocator (Phase 5c, v1.7.0).
 *
 * A simple, fast region allocator for short-lived bulk allocations. The
 * classic use case (and the one the roadmap calls out for Phase 5) is a
 * per-function-call scratch arena: every temporary a function builds while
 * evaluating expressions - intermediate lists, dict probes, formatted
 * strings - can be allocated from the arena, and the whole arena is freed
 * in one shot when the call returns. This eliminates per-allocation malloc
 * churn for temporaries and turns N frees into one.
 *
 * Design
 * ------
 * - Bump-pointer allocation within fixed-size chunks (default 64 KiB).
 * - No per-block free; the whole arena is freed at once via sxl_arena_reset
 *   or sxl_arena_destroy.
 * - 16-byte alignment for every allocation (safe for any scalar and for
 *   SIMD loads the future native backend will emit).
 * - Oversized allocations (> chunk size) get their own dedicated chunk,
 *   threaded into the chunk list so they are freed with everything else.
 * - Thread-unsafe by design: each arena belongs to one call stack. The
 *   evaluator is single-threaded today; when SXL grows concurrency, each
 *   scheduler thread will own its own arena.
 *
 * What this is NOT
 * ----------------
 * - Not a replacement for the refcounted SxlObject heap. Long-lived values
 *   (a list returned from a function, a string stored in a global) still
 *   live on the refcounted heap. The arena is for *transient* allocations
 *   whose lifetime is bounded by a single call.
 * - Not a garbage collector. Reclamation is explicit (reset/destroy).
 *
 * The runtime wires this in via a global thread-local arena (see
 * sxl_arena_enter / sxl_arena_leave) so that list_push and friends can opt
 * into arena allocation for their backing arrays when the caller has
 * pushed an arena scope. Outside an arena scope, allocation falls back to
 * malloc/free exactly as before, so existing behaviour is unchanged.
 */
#ifndef SXL_ARENA_H
#define SXL_ARENA_H

#include "common.h"

#include <stddef.h>

typedef struct SxlArenaChunk SxlArenaChunk;
struct SxlArenaChunk {
    SxlArenaChunk *next;
    size_t used;        /* bytes used in this chunk                  */
    size_t cap;         /* bytes available in this chunk             */
    /* The payload follows immediately after this header. We access it via
     * (char *)(c + 1). Keeping it inline avoids an extra pointer indirection
     * on every allocation. */
};

typedef struct {
    SxlArenaChunk *head;     /* most-recently-allocated chunk first */
    size_t default_chunk;    /* size for new normal chunks          */
    size_t total_alloc;      /* total bytes handed out (stats)      */
    size_t total_chunks;     /* chunk count (stats)                 */
} SxlArena;

/* Lifecycle. init() prepares an empty arena; destroy() frees every chunk.
 * reset() frees every chunk *except* the first one and zeroes it, so the
 * arena can be reused without re-mallocing its head chunk. */
void sxl_arena_init   (SxlArena *a);
void sxl_arena_reset  (SxlArena *a);
void sxl_arena_destroy(SxlArena *a);

/* Allocate `size` bytes with 16-byte alignment. Never returns NULL: on
 * allocation failure the process exits (an arena is a bounded resource and
 * running out of memory is unrecoverable for the evaluator). */
void *sxl_arena_alloc(SxlArena *a, size_t size);

/* Convenience: allocate `n` elements of `sz` bytes each, zeroed. */
void *sxl_arena_calloc(SxlArena *a, size_t n, size_t sz);

/* ---- thread-local scratch arena for the evaluator ----
 *
 * The evaluator pushes an arena scope on function entry and pops it on
 * exit. Allocation routines that respect the arena (list_push_arena etc.)
 * check sxl_arena_current() and, if non-NULL, allocate from it. The
 * push/pop pair is reentrant: nested calls get nested scopes.
 *
 * Phase 4 (v1.10.0): list/dict/set backing arrays created while a scope is
 * active are arena-backed. Each scope keeps a registry of the objects it
 * backs (intrusive, linked by the evaluator). At sxl_arena_leave the
 * registered objects are handed to the eviction callback BEFORE the bump
 * pointer is reset: objects that are still alive escape to the refcounted
 * heap (their arrays are copied out), dead ones were already unlinked and
 * their arrays are simply reclaimed with the scope. This is the "careful
 * lifetime coordination with the refcounted free path" the v1.7.0 notes
 * deferred to a later release.
 */
typedef struct SxlArenaScope SxlArenaScope;
struct SxlArenaScope {
    SxlArena *arena;
    SxlArenaChunk *saved_head;   /* head chunk before this scope       */
    size_t saved_used;           /* bump offset within that chunk      */
    SxlArenaScope *parent;
    void *objs_head;             /* intrusive registry of backed objects */
};

/* Callback signature used to evacuate a still-alive object before its
 * scope's memory is reclaimed. Implemented by the evaluator (it knows the
 * SxlObject layout); the arena layer treats the objects as opaque. */
typedef void (*SxlArenaEvictFn)(void *obj);

/* Register the single eviction callback (call once at runtime init). */
void sxl_arena_set_evict(SxlArenaEvictFn fn);

/* Push a new scratch scope on the current thread. Subsequent allocations
 * from sxl_arena_current() come from `a`. Returns a scope handle to pass
 * to sxl_arena_leave(). */
SxlArenaScope *sxl_arena_enter(SxlArena *a);

/* Pop the most recent scope, restoring the bump pointer to where it was
 * at enter time. Allocations made in this scope are no longer valid. */
void sxl_arena_leave(SxlArenaScope *scope);

/* Returns the currently-active scratch arena, or NULL if none. */
SxlArena *sxl_arena_current(void);

/* Returns the currently-active scope (for the evaluator's object
 * registry), or NULL if no scope is active. */
SxlArenaScope *sxl_arena_scope_current(void);

/* Stats helper for the IR stats report. */
void sxl_arena_stats(const SxlArena *a, size_t *alloc_bytes, size_t *chunks);

#endif /* SXL_ARENA_H */
