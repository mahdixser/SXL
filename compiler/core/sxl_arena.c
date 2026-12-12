/*
 * SXL - Arena allocator implementation (Phase 5c, v1.7.0).
 *
 * See sxl_arena.h for the design. The bump allocator is ~10 lines of real
 * logic; the rest is chunk management and the thread-local scope stack.
 */
#include "sxl_arena.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define SXL_ARENA_DEFAULT_CHUNK  (64 * 1024)
#define SXL_ARENA_ALIGN          16

/* ---- chunk helpers ---- */

static SxlArenaChunk *chunk_new(size_t cap) {
    SxlArenaChunk *c = (SxlArenaChunk *)malloc(sizeof(SxlArenaChunk) + cap);
    if (!c) {
        fprintf(stderr, "SXL: arena out of memory (chunk of %zu bytes)\n", cap);
        abort();
    }
    c->next = NULL;
    c->used = 0;
    c->cap = cap;
    return c;
}

static void chunk_free_all(SxlArenaChunk *c) {
    while (c) {
        SxlArenaChunk *next = c->next;
        free(c);
        c = next;
    }
}

/* Round `n` up to SXL_ARENA_ALIGN. Alignment 16 is safe for every scalar
 * type SXL uses (max 8 bytes) and for the SIMD loads the future native
 * backend will emit. */
static inline size_t align_up(size_t n) {
    return (n + (SXL_ARENA_ALIGN - 1)) & ~((size_t)(SXL_ARENA_ALIGN - 1));
}

/* ---- lifecycle ---- */

void sxl_arena_init(SxlArena *a) {
    a->head = NULL;
    a->default_chunk = SXL_ARENA_DEFAULT_CHUNK;
    a->total_alloc = 0;
    a->total_chunks = 0;
}

void sxl_arena_reset(SxlArena *a) {
    if (!a->head) return;
    /* Free every chunk except the head, then zero the head. */
    SxlArenaChunk *keep = a->head;
    chunk_free_all(keep->next);
    keep->next = NULL;
    keep->used = 0;
    a->head = keep;
    a->total_chunks = 1;
    /* total_alloc is cumulative; we don't reset it so the stats report can
     * show how much memory has flowed through the arena over its lifetime. */
}

void sxl_arena_destroy(SxlArena *a) {
    chunk_free_all(a->head);
    a->head = NULL;
    a->total_chunks = 0;
}

/* ---- allocation ---- */

void *sxl_arena_alloc(SxlArena *a, size_t size) {
    size = align_up(size);
    a->total_alloc += size;

    /* Fast path: fits in the current head chunk. */
    if (a->head && a->head->used + size <= a->head->cap) {
        void *p = (char *)(a->head + 1) + a->head->used;
        a->head->used += size;
        return p;
    }

    /* Slow path: need a new chunk. If the request is bigger than the
     * default chunk size, allocate a dedicated chunk just for it (still
     * threaded into the list so it is freed at reset/destroy). */
    size_t cap = a->default_chunk;
    if (size > cap) cap = size;
    SxlArenaChunk *c = chunk_new(cap);
    c->next = a->head;
    a->head = c;
    a->total_chunks++;
    /* The new chunk always fits the request (cap >= size), so place at
     * offset 0. */
    c->used = size;
    return (char *)(c + 1);
}

void *sxl_arena_calloc(SxlArena *a, size_t n, size_t sz) {
    /* Check for overflow on n*sz. */
    if (n != 0 && sz > (size_t)-1 / n) {
        fprintf(stderr, "SXL: arena calloc size overflow (%zu * %zu)\n", n, sz);
        abort();
    }
    size_t total = n * sz;
    void *p = sxl_arena_alloc(a, total);
    memset(p, 0, total);
    return p;
}

/* ---- thread-local scratch arena scope stack ---- */

static __thread SxlArenaScope *g_scope = NULL;
/* A default scratch arena, lazily initialised on first sxl_arena_enter
 * call with a NULL arena argument. Lives for the whole process. */
static __thread SxlArena g_default_arena;
static __thread bool g_default_arena_inited = false;

/* Eviction callback (implemented by the evaluator): called for every
 * object still registered in a scope when the scope is left. */
static SxlArenaEvictFn g_evict = NULL;

void sxl_arena_set_evict(SxlArenaEvictFn fn) { g_evict = fn; }

SxlArenaScope *sxl_arena_enter(SxlArena *a) {
    if (!a) {
        if (!g_default_arena_inited) {
            sxl_arena_init(&g_default_arena);
            g_default_arena_inited = true;
        }
        a = &g_default_arena;
    }
    SxlArenaScope *s = (SxlArenaScope *)malloc(sizeof(SxlArenaScope));
    s->arena = a;
    s->saved_head = a->head;
    s->saved_used = a->head ? a->head->used : 0;
    s->parent = g_scope;
    s->objs_head = NULL;
    g_scope = s;
    return s;
}

void sxl_arena_leave(SxlArenaScope *scope) {
    if (!scope) return;
    SxlArena *a = scope->arena;
    /* Phase 4: every object still registered in this scope is about to
     * lose its backing memory. Objects that died inside the scope were
     * already unlinked by the refcounted free path; what remains is
     * alive and escapes - hand each one to the eviction callback (which
     * copies the backing arrays to the heap and unlinks it) BEFORE the
     * bump pointer is rolled back. The callback unlinks as it goes, so
     * popping the head is safe. */
    while (scope->objs_head && g_evict) {
        void *obj = scope->objs_head;
        g_evict(obj);
    }
    scope->objs_head = NULL;
    /* Free every chunk allocated since enter, restoring the head to the
     * saved chunk and the bump pointer to the saved offset. */
    SxlArenaChunk *c = a->head;
    while (c && c != scope->saved_head) {
        SxlArenaChunk *next = c->next;
        free(c);
        a->total_chunks--;
        c = next;
    }
    a->head = scope->saved_head;
    if (a->head) a->head->used = scope->saved_used;
    g_scope = scope->parent;
    free(scope);
}

SxlArena *sxl_arena_current(void) {
    return g_scope ? g_scope->arena : NULL;
}

SxlArenaScope *sxl_arena_scope_current(void) {
    return g_scope;
}

void sxl_arena_stats(const SxlArena *a, size_t *alloc_bytes, size_t *chunks) {
    if (alloc_bytes) *alloc_bytes = a->total_alloc;
    if (chunks)      *chunks      = a->total_chunks;
}
