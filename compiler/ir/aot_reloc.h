/* ---- v1.12.0: shared AOT/JIT relocation and image contracts ----
 *
 * ONE code generator (compiler/jit/jit.c) produces machine code for both
 * execution modes:
 *   - JIT mode: absolute addresses are resolved at compile time and the
 *     code is mmap'd R-X and run immediately (unchanged since v1.8.0).
 *   - AOT mode: the same bytes are emitted with every pointer site left
 *     as a zero imm64 and recorded here as a relocation record. The
 *     runtime loader (compiler/core/aot_boot.c) rebuilds the IR registry
 *     from the serialized program image, then patches the records against
 *     the rebuilt addresses before flipping the page to R-X (W^X).
 *
 * The relocation kinds are deliberately coarse: only four shapes exist,
 * because the generator already routes every pointer through one helper.
 */
#ifndef SXL_AOT_RELOC_H
#define SXL_AOT_RELOC_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Runtime helpers the generated code may call, by stable id. The id table
 * order is part of the image format - do not reorder, only append. */
enum SxlAotHelper {
    SXH_STEP = 0,       /* sxl_jit_step: per-op interpreter fallback */
    SXH_OP,             /* sxl_jit_op: shared container/call helper  */
    SXH_CALL_USER,      /* sxl_jit_call_user                          */
    SXH_MOV_OBJ,        /* sxl_jit_mov_obj                            */
    SXH_LDC_OBJ,        /* sxl_jit_ldc_obj                            */
    SXH_BOX_REG,        /* sxl_jit_box_reg                            */
    SXH_BOX_I,          /* sxl_jit_box_i                              */
    SXH_BOX_F,          /* sxl_jit_box_f                              */
    SXH_BOX_NONE,       /* sxl_jit_box_none                           */
    SXH_RET_OBJ,        /* sxl_jit_ret_obj                            */
    SXH_REL_ZERO,       /* sxl_rt_release_assume_zero                 */
    SXH_OVF,            /* v1.39.0: unused since 1.40 (append-only table) */
    SXH_IOP_EXACT,      /* v1.40.0: in-place bigint promotion helper */
    SXH_FLAT_KILL,      /* v1.47.0-wip: drop a list's flat i64 mirror (native SET_LIST) */
    SXH_MAX
};

enum SxlAotRelocKind {
    PREF_HELPER = 0,    /* a = SxlAotHelper id                        */
    PREF_FUNC,          /* a = IR registry index (callee fn pointer)  */
    PREF_FN,            /* a = IR registry index (IrFunc* pointer)    */
    PREF_INSTR,         /* a = fn idx, b = pc -> &fn->code[pc]        */
};

typedef struct {
    uint32_t patch_off; /* offset of the imm64 immediate within the code */
    uint8_t  kind;      /* SxlAotRelocKind */
    uint8_t  _pad[3];
    int32_t  a;
    int64_t  b;
} SxlAotReloc;

/* Serialized program image: everything the runtime needs to rebuild the
 * IR registry exactly as it existed after the optimizer ran. */
typedef struct {
    uint32_t magic;        /* 'SXLI' */
    uint32_t version;      /* 1 */
    int32_t  n_fns;
    int32_t  entry_idx;    /* registry index of main / __top__ */
} SxlAotImageHdr;

/* Payload appended to the template executable by `sxl build`. */
typedef struct {
    uint32_t code_len;
    uint32_t image_len;
    uint32_t src_len;      /* v1.39.0: source text appended for the deopt
                            * re-run (typed overflow -> evaluator) */
    uint32_t _pad;
    /* code bytes, image bytes, source bytes, then the trailer (file tail) */
} SxlAotPayloadHdr;

#define SXL_AOT_TRAILER_MAGIC 0x314C5853u /* "SXL1" little-endian */
typedef struct {
    uint32_t magic;        /* SXL_AOT_TRAILER_MAGIC */
    uint32_t payload_off;  /* file offset of SxlAotPayloadHdr */
    uint32_t payload_len;
    uint32_t _pad;
} SxlAotTrailer;

/* Codegen side (jit.c): compile every registry function into a code
 * buffer + relocation list, and serialize the program image. */
typedef struct {
    unsigned char *code;     size_t code_len;
    unsigned char *image;    size_t image_len;
    SxlAotReloc   *relocs;   size_t n_relocs;
    int32_t        entry_idx;
} SxlAotObject;

bool sxl_aot_emit_program(SxlAotObject *out, const char **fail_fn, const char **fail_why); /* jit.c */

/* Runtime side (aot_boot.c): called from the template's main() - detects
 * an appended payload and runs it; returns false when this binary is the
 * plain template (no payload) so the caller proceeds normally. */
int  sxl_aot_try_run_appended(void);
int  sxl_aot_run_payload(const unsigned char *code, size_t code_len,
                         const unsigned char *image, size_t image_len,
                         const unsigned char *src, uint32_t src_len);
long long sxl_jit_iop_promote(void *f, int dst, int b, int c, int opkind, int next_pc);

#endif /* SXL_AOT_RELOC_H */
