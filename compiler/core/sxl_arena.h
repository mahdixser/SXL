#ifndef SXL_ARENA_H
#define SXL_ARENA_H

#include "common.h"

#include <stddef.h>

typedef struct SxlArenaChunk SxlArenaChunk;
struct SxlArenaChunk {
    SxlArenaChunk *next;
    size_t used;
    size_t cap;
};

typedef struct {
    SxlArenaChunk *head;
    size_t default_chunk;
    size_t total_alloc;
    size_t total_chunks;
} SxlArena;

void sxl_arena_init   (SxlArena *a);
void sxl_arena_reset  (SxlArena *a);
void sxl_arena_destroy(SxlArena *a);

void *sxl_arena_alloc(SxlArena *a, size_t size);

void *sxl_arena_calloc(SxlArena *a, size_t n, size_t sz);

typedef struct SxlArenaScope SxlArenaScope;
struct SxlArenaScope {
    SxlArena *arena;
    SxlArenaChunk *saved_head;
    size_t saved_used;
    SxlArenaScope *parent;
    void *objs_head;
};

typedef void (*SxlArenaEvictFn)(void *obj);

void sxl_arena_set_evict(SxlArenaEvictFn fn);

SxlArenaScope *sxl_arena_enter(SxlArena *a);

void sxl_arena_leave(SxlArenaScope *scope);

SxlArena *sxl_arena_current(void);

SxlArenaScope *sxl_arena_scope_current(void);

void sxl_arena_stats(const SxlArena *a, size_t *alloc_bytes, size_t *chunks);

#endif
