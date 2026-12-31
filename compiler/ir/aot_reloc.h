#ifndef SXL_AOT_RELOC_H
#define SXL_AOT_RELOC_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

enum SxlAotHelper {
    SXH_STEP = 0,
    SXH_OP,
    SXH_CALL_USER,
    SXH_MOV_OBJ,
    SXH_LDC_OBJ,
    SXH_BOX_REG,
    SXH_BOX_I,
    SXH_BOX_F,
    SXH_BOX_NONE,
    SXH_RET_OBJ,
    SXH_REL_ZERO,
    SXH_OVF,
    SXH_IOP_EXACT,
    SXH_FLAT_KILL,
    SXH_MAX
};

enum SxlAotRelocKind {
    PREF_HELPER = 0,
    PREF_FUNC,
    PREF_FN,
    PREF_INSTR,
};

typedef struct {
    uint32_t patch_off;
    uint8_t  kind;
    uint8_t  _pad[3];
    int32_t  a;
    int64_t  b;
} SxlAotReloc;

typedef struct {
    uint32_t magic;
    uint32_t version;
    int32_t  n_fns;
    int32_t  entry_idx;
} SxlAotImageHdr;

typedef struct {
    uint32_t code_len;
    uint32_t image_len;
    uint32_t src_len;
    uint32_t _pad;
} SxlAotPayloadHdr;

#define SXL_AOT_TRAILER_MAGIC 0x314C5853u
typedef struct {
    uint32_t magic;
    uint32_t payload_off;
    uint32_t payload_len;
    uint32_t _pad;
} SxlAotTrailer;

typedef struct {
    unsigned char *code;     size_t code_len;
    unsigned char *image;    size_t image_len;
    SxlAotReloc   *relocs;   size_t n_relocs;
    int32_t        entry_idx;
} SxlAotObject;

bool sxl_aot_emit_program(SxlAotObject *out, const char **fail_fn, const char **fail_why);

int  sxl_aot_try_run_appended(void);
int  sxl_aot_run_payload(const unsigned char *code, size_t code_len,
                         const unsigned char *image, size_t image_len,
                         const unsigned char *src, uint32_t src_len);
long long sxl_jit_iop_promote(void *f, int dst, int b, int c, int opkind, int next_pc);

#endif
