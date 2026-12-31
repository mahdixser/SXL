#ifndef SXL_JIT_H
#define SXL_JIT_H

#include "../ir/ir.h"
#include "../semantic/eval.h"

typedef struct SxlJitCtx SxlJitCtx;

SxlJitCtx *sxl_jit_ctx_new(void);
void       sxl_jit_ctx_free(SxlJitCtx *ctx);
void       sxl_jit_ctx_reset(SxlJitCtx *ctx);

bool sxl_jit_compile(SxlJitCtx *ctx, IrFunc *fn);

typedef struct {
    int compiled;
    int fell_back;
    size_t code_bytes;
} SxlJitStats;

void sxl_jit_stats(const SxlJitCtx *ctx, SxlJitStats *out);
void sxl_jit_stats_reset(SxlJitCtx *ctx);

typedef SxlValue (*SxlJitEntry)(void *frame,
                                SxlScope *globals,
                                SxlLoc *loc,
                                bool *ok);

#endif
