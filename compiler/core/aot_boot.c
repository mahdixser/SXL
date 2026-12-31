/* ---- v1.12.0 Phase A: AOT boot loader ----
 *
 * `sxl build` appends a payload (native code + serialized program image)
 * to this template executable. At startup the template detects the
 * payload, rebuilds the IR registry from the image, applies the code
 * relocations against the rebuilt addresses (W^X: map RW, patch, then
 * mprotect RX), and calls the entry function through the exact same
 * frame machinery `sxl run` uses.
 *
 * This file is part of the prebuilt toolchain runtime: it contains no
 * per-program generated code of any kind. The user's program exists here
 * only as already-compiled machine bytes, produced by the shared code
 * generator in compiler/jit/jit.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#else
#include "../../compiler/core/win_compat.h"
#endif
#include <sys/stat.h>

#include "eval.h"
#include "../semantic/rt_bridge.h"
#include "../ir/ir.h"
#include "../ir/aot_reloc.h"

/* mirrors ir/vm.c's registry (exported there) */
extern IrFunc **g_ir_registry;
extern int      g_ir_registry_n;
void sxl_vm_registry_reset(void);
int sxl_vm_registry_add(IrFunc *fn);
void sxl_vm_stats_reset(void);
SxlValue sxl_vm_call(IrFunc *fn, SxlValue *args, int n_args,
                     SxlScope *globals, SxlLoc loc, bool *ok);

static int g_verbose = 0;

/* ---- payload discovery ----
 * The trailer sits at the very end of the file: magic, payload offset,
 * payload length. Everything between the ELF image and the trailer is
 * the payload proper. Appending data after the last PT_LOAD segment is
 * ignored by the kernel's ELF loader, so the template stays a perfectly
 * normal executable. */
static int read_self(unsigned char **out, size_t *out_len) {
    unsigned char pathbuf[4096];
    ssize_t n = readlink("/proc/self/exe", (char *)pathbuf, sizeof(pathbuf) - 1);
    if (n <= 0) return -1;
    pathbuf[n] = 0;
    int fd = open((const char *)pathbuf, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)(sizeof(SxlAotTrailer) + 8)) { close(fd); return -1; }
    size_t len = (size_t)st.st_size;
    unsigned char *buf = malloc(len);
    if (!buf) { close(fd); return -1; }
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, buf + got, len - got);
        if (r <= 0) { close(fd); free(buf); return -1; }
        got += (size_t)r;
    }
    close(fd);
    *out = buf; *out_len = len;
    return 0;
}

int sxl_aot_try_run_appended(void) {
    unsigned char *file = NULL; size_t file_len = 0;
    if (read_self(&file, &file_len) != 0) return -2;

    SxlAotTrailer tr;
    memcpy(&tr, file + file_len - sizeof(tr), sizeof(tr));
    if (tr.magic != SXL_AOT_TRAILER_MAGIC) { free(file); return -2; }
    if ((size_t)tr.payload_off + tr.payload_len + sizeof(tr) != file_len) { free(file); return -2; }
    if (tr.payload_len < sizeof(SxlAotPayloadHdr)) { free(file); return -2; }

    SxlAotPayloadHdr ph;
    memcpy(&ph, file + tr.payload_off, sizeof(ph));
    const unsigned char *code = file + tr.payload_off + sizeof(ph);
    const unsigned char *image = code + ph.code_len;
    const unsigned char *srcb = image + ph.image_len;
    /* v1.15.0: code_len == 0 is legal - a program whose every function is
     * interpret-only (try/except) ships image only. */
    if (ph.image_len == 0 ||
        sizeof(ph) + ph.code_len + ph.image_len + ph.src_len != tr.payload_len) { free(file); return -2; }

    return sxl_aot_run_payload(code, ph.code_len, image, ph.image_len, srcb, ph.src_len);
}

/* ---- image reader ---- */
typedef struct { const unsigned char *p; size_t n, at; } Rd;
static int rd_take(Rd *r, void *out, size_t n) {
    if (r->at + n > r->n) return -1;
    memcpy(out, r->p + r->at, n); r->at += n; return 0;
}
static int rd_u32(Rd *r, uint32_t *v) { return rd_take(r, v, 4); }
static int rd_i32(Rd *r, int32_t *v)  { return rd_take(r, v, 4); }
static int rd_u64(Rd *r, uint64_t *v) { return rd_take(r, v, 8); }
static int rd_str(Rd *r, char **out) {
    uint32_t n;
    if (rd_u32(r, &n) != 0) return -1;
    char *s = malloc(n + 1);
    if (!s) return -1;
    if (n && rd_take(r, s, n) != 0) { free(s); return -1; }
    s[n] = 0;
    *out = s;
    return 0;
}

/* runs the payload; returns the process exit code */
int sxl_aot_run_payload(const unsigned char *code, size_t code_len,
                        const unsigned char *image, size_t image_len,
                        const unsigned char *srcb, uint32_t src_len) {
    if (getenv("SXL_AOT_VERBOSE")) g_verbose = 1;

    Rd r = { image, image_len, 0 };
    SxlAotImageHdr ih;
    if (rd_take(&r, &ih, sizeof(ih)) != 0 || ih.magic != 0x494C5853u || ih.version != 4 || ih.n_fns <= 0) {
        fprintf(stderr, "SXL AOT: corrupt program image\n");
        return 3;
    }

    /* W^X: map RW, patch, then flip to RX before anything executes.
     * code_len == 0 (all-interpret payload) skips the mapping entirely. */
    size_t mapped = (code_len + 4095) & ~(size_t)4095;
    void *mem = NULL;
    if (code_len > 0) {
        mem = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) { fprintf(stderr, "SXL AOT: mmap failed\n"); return 3; }
        memcpy(mem, code, code_len);
    }

    /* ---- rebuild the IR registry from the image ---- */
    sxl_vm_registry_reset();
    sxl_vm_stats_reset();
    IrFunc **fns = calloc((size_t)ih.n_fns, sizeof(IrFunc *));
    size_t *code_off = calloc((size_t)ih.n_fns, sizeof(size_t));

    for (int idx = 0; idx < ih.n_fns; idx++) {
        IrFunc *fn = calloc(1, sizeof(IrFunc));
        char *name = NULL;
        uint32_t ret_kind;
        int32_t n_i, n_f, n_o, n_params, n_code;
        if (rd_str(&r, &name) != 0 || rd_u32(&r, &ret_kind) != 0 ||
            rd_i32(&r, &n_i) != 0 || rd_i32(&r, &n_f) != 0 || rd_i32(&r, &n_o) != 0 ||
            rd_i32(&r, &n_params) != 0) goto corrupt;
        fn->name = name;
        fn->ret_kind = (IrRegKind)ret_kind;
        fn->n_i64 = n_i; fn->n_f64 = n_f; fn->n_obj = n_o;
        fn->n_params = n_params;
        fn->param_kinds = calloc(n_params ? (size_t)n_params : 1, sizeof(IrRegKind));
        for (s32 p = 0; p < n_params; p++) {
            uint32_t k;
            if (rd_u32(&r, &k) != 0) goto corrupt;
            fn->param_kinds[p] = (IrRegKind)k;
        }
        if (rd_i32(&r, &n_code) != 0 || n_code < 0) goto corrupt;
        fn->n_code = n_code;
        fn->code = calloc((size_t)(n_code ? n_code : 1), sizeof(IrInstr));
        if (n_code && rd_take(&r, fn->code, (size_t)n_code * sizeof(IrInstr)) != 0) goto corrupt;
        int32_t n_ci;
        if (rd_i32(&r, &n_ci) != 0 || n_ci < 0) goto corrupt;
        fn->n_const_i = n_ci;
        fn->const_i_vals = calloc((size_t)(n_ci ? n_ci : 1), sizeof(s64));
        fn->const_i_regs = calloc((size_t)(n_ci ? n_ci : 1), sizeof(s32));
        for (s32 k = 0; k < n_ci; k++) {
            uint64_t v; int32_t rg;
            if (rd_u64(&r, &v) != 0 || rd_i32(&r, &rg) != 0) goto corrupt;
            fn->const_i_vals[k] = (s64)v;
            fn->const_i_regs[k] = rg;
        }
        int32_t n_consts;
        if (rd_i32(&r, &n_consts) != 0 || n_consts < 0) goto corrupt;
        fn->n_consts = n_consts;
        fn->cap_consts = n_consts ? n_consts : 1;
        fn->consts = calloc((size_t)fn->cap_consts, sizeof(SxlValue));
        for (s32 k = 0; k < n_consts; k++) {
            uint32_t kind;
            if (rd_u32(&r, &kind) != 0) goto corrupt;
            if (kind == VAL_NONE) { fn->consts[k].kind = VAL_NONE; }
            else if (kind == VAL_STRING) {
                uint32_t slen;
                if (rd_u32(&r, &slen) != 0) goto corrupt;
                char *s = malloc((size_t)slen + 1);
                if (!s || (slen && rd_take(&r, s, slen) != 0)) goto corrupt;
                s[slen] = 0;
                fn->consts[k] = sxl_rt_make_string(s, slen);  /* immortal pool */
                free(s);
            } else if (kind == VAL_BOOL) {
                uint32_t bv;
                if (rd_u32(&r, &bv) != 0) goto corrupt;
                fn->consts[k].kind = VAL_BOOL;
                fn->consts[k].u.b = bv != 0;
            } else goto corrupt;
        }
        int32_t n_names;
        if (rd_i32(&r, &n_names) != 0 || n_names < 0) goto corrupt;
        fn->n_names = n_names;
        fn->cap_names = n_names ? n_names : 1;
        fn->names = calloc((size_t)fn->cap_names, sizeof(char *));
        for (s32 k = 0; k < n_names; k++)
            if (rd_str(&r, &fn->names[k]) != 0) goto corrupt;
        int32_t n_builtins;
        if (rd_i32(&r, &n_builtins) != 0 || n_builtins < 0) goto corrupt;
        fn->n_builtins = n_builtins;
        fn->cap_builtins = n_builtins ? n_builtins : 1;
        fn->builtins = calloc((size_t)fn->cap_builtins, sizeof(IrBuiltin));
        for (s32 k = 0; k < n_builtins; k++) {
            char *bn = NULL;
            if (rd_str(&r, &bn) != 0) goto corrupt;
            fn->builtins[k].name = bn;
            fn->builtins[k].fn = sxl_rt_builtin_lookup(bn);
        }
        /* v1.14.0 closures: hidden capture params (image version 2) */
        int32_t n_caps;
        if (rd_i32(&r, &n_caps) != 0 || n_caps < 0) goto corrupt;
        fn->n_caps = n_caps;
        fn->caps_name_idx = calloc((size_t)(n_caps ? n_caps : 1), sizeof(s32));
        for (s32 k = 0; k < n_caps; k++)
            if (rd_i32(&r, &fn->caps_name_idx[k]) != 0) goto corrupt;
        /* v1.14.0 default parameters (image version 3) */
        fn->param_has_default = calloc((size_t)(fn->n_params ? fn->n_params : 1), 1);
        fn->param_defaults = calloc((size_t)(fn->n_params ? fn->n_params : 1), sizeof(SxlValue));
        for (s32 p = 0; p < fn->n_params; p++) {
            uint32_t has;
            if (rd_u32(&r, &has) != 0) goto corrupt;
            if (has) {
                uint32_t dkind;
                if (rd_u32(&r, &dkind) != 0) goto corrupt;
                SxlValue dv = {0};
                dv.kind = (ValKind)dkind;
                if (dkind == VAL_INT) { uint64_t iv; if (rd_u64(&r, &iv) != 0) goto corrupt; dv.u.i = (sxl_i64)iv; }
                else if (dkind == VAL_FLOAT) { if (rd_take(&r, &dv.u.f, sizeof(f64)) != 0) goto corrupt; }
                else if (dkind == VAL_STRING) {
                    uint32_t slen;
                    if (rd_u32(&r, &slen) != 0 || slen > (1u << 24)) goto corrupt;
                    char *sb = malloc((size_t)slen + 1);
                    if (slen && rd_take(&r, sb, slen) != 0) goto corrupt;
                    sb[slen] = 0;
                    dv.u.obj = calloc(1, sizeof(SxlObject));
                    dv.u.obj->str = sb; dv.u.obj->str_len = slen; dv.u.obj->refcount = 1;
                }
                else if (dkind == VAL_BOOL) { uint32_t bv; if (rd_u32(&r, &bv) != 0) goto corrupt; dv.u.b = bv != 0; }
                fn->param_has_default[p] = 1;
                fn->param_defaults[p] = dv;
            }
        }
        fns[idx] = fn;
        code_off[idx] = 0;   /* resolved in the pass below */
    }

    /* map fns into the registry (order == image order == compile order) */
    for (int idx = 0; idx < ih.n_fns; idx++) sxl_vm_registry_add(fns[idx]);

    /* debug: dump the rebuilt IR for byte-level comparison with the
     * compiler's own dump (SXL_AOT_IRDump + SXL_AOT_VERBOSE) */
    if (getenv("SXL_AOT_IRDump")) {
        for (int idx = 0; idx < ih.n_fns; idx++) {
            IrFunc *fn = fns[idx];
            if (!fn) continue;
            fprintf(stderr, "=== boot %s (params %d, regs i%d f%d o%d) ===\n",
                    fn->name, fn->n_params, fn->n_i64, fn->n_f64, fn->n_obj);
            for (s32 pc = 0; pc < fn->n_code; pc++) {
                IrInstr *in = &fn->code[pc];
                fprintf(stderr, "  %3d: op=%d k=%d a=%d b=%d c=%d imm=%lld line=%d\n",
                        pc, in->op, in->k, in->a, in->b, in->c, (long long)in->imm, in->line);
            }
        }
    }

    /* ---- apply relocations ---- */
    uint32_t n_relocs;
    if (rd_u32(&r, &n_relocs) != 0) goto corrupt;
    for (uint32_t ri = 0; ri < n_relocs; ri++) {
        SxlAotReloc rel;
        if (rd_take(&r, &rel, sizeof(rel)) != 0) goto corrupt;
        uint64_t addr = 0;
        switch (rel.kind) {
            case PREF_HELPER: {
                static const void *tbl[SXH_MAX] = { 0 };
                /* resolved via weak externs below - see helper table */
                extern int sxl_jit_step(SxlVmFrame *, IrFunc *, SxlScope *, bool *, SxlLoc *, int);
                extern int sxl_jit_op(SxlVmFrame *, IrInstr *, IrFunc *, SxlScope *, SxlLoc *, bool *);
                extern int sxl_jit_call_user(SxlVmFrame *, int, IrFunc *, int, int, SxlScope *, SxlLoc *, bool *);
                extern void sxl_jit_mov_obj(SxlVmFrame *, int, int);
                extern void sxl_jit_ldc_obj(SxlVmFrame *, IrFunc *, int, int);
                extern void sxl_jit_box_reg(SxlVmFrame *, int, int, int);
                extern SxlValue sxl_jit_box_i(s64);
                extern SxlValue sxl_jit_box_f(f64);
                extern SxlValue sxl_jit_box_none(void);
                extern SxlValue sxl_jit_ret_obj(SxlVmFrame *, int);
                extern void sxl_rt_release_assume_zero(SxlObject *);
                static int inited = 0;
                if (!inited) {
                    tbl[SXH_STEP] = (const void *)sxl_jit_step;
                    tbl[SXH_OP] = (const void *)sxl_jit_op;
                    tbl[SXH_CALL_USER] = (const void *)sxl_jit_call_user;
                    tbl[SXH_MOV_OBJ] = (const void *)sxl_jit_mov_obj;
                    tbl[SXH_LDC_OBJ] = (const void *)sxl_jit_ldc_obj;
                    tbl[SXH_BOX_REG] = (const void *)sxl_jit_box_reg;
                    tbl[SXH_BOX_I] = (const void *)sxl_jit_box_i;
                    tbl[SXH_BOX_F] = (const void *)sxl_jit_box_f;
                    tbl[SXH_BOX_NONE] = (const void *)sxl_jit_box_none;
extern void sxl_jit_ovf_mark(void);   /* v1.39.0 */
                    tbl[SXH_RET_OBJ] = (const void *)sxl_jit_ret_obj;
                    tbl[SXH_REL_ZERO] = (const void *)sxl_rt_release_assume_zero;
                    tbl[SXH_OVF] = (const void *)sxl_jit_ovf_mark;
extern void sxl_rt_flat_kill(SxlObject *o);   /* v1.47.0-wip: native SET_LIST mirror kill */
                    tbl[SXH_FLAT_KILL] = (const void *)sxl_rt_flat_kill;
                    inited = 1;
                }
                if (rel.a < 0 || rel.a >= SXH_MAX || !tbl[rel.a]) goto corrupt;
                addr = (uint64_t)(uintptr_t)tbl[rel.a];
                break;
            }
            case PREF_FUNC:
            case PREF_FN:
                if (rel.a < 0 || rel.a >= ih.n_fns || !fns[rel.a]) goto corrupt;
                addr = (uint64_t)(uintptr_t)fns[rel.a];
                break;
            case PREF_INSTR:
                if (rel.a < 0 || rel.a >= ih.n_fns || !fns[rel.a]) goto corrupt;
                addr = (uint64_t)(uintptr_t)&fns[rel.a]->code[rel.b];
                break;
            default: goto corrupt;
        }
        if ((size_t)rel.patch_off + 8 > code_len) goto corrupt;
        memcpy((unsigned char *)mem + rel.patch_off, &addr, 8);
        if (g_verbose && n_relocs - ri <= 8)
            fprintf(stderr, "[aot-boot] reloc[%u/%u] off=%u kind=%d a=%d\n",
                    ri, n_relocs, rel.patch_off, rel.kind, rel.a);
    }

    /* function entry points into the code buffer */
    int force_interp = getenv("SXL_AOT_INTERP") != NULL;   /* debug: run all fns interpreted */
    for (int idx = 0; idx < ih.n_fns; idx++)
        if (fns[idx]) fns[idx]->jit_entry = NULL;
    /* offsets: 0xFFFFFFFF marks an interpret-only function (try/except -
     * the interpreter owns the handler stack and error unwind); anything
     * else is the byte offset of the function's native entry. */
    {
        int32_t n_offs;
        if (rd_i32(&r, &n_offs) != 0 || n_offs != ih.n_fns) goto corrupt;
        for (int idx = 0; idx < ih.n_fns; idx++) {
            uint32_t off;
            if (rd_u32(&r, &off) != 0) goto corrupt;
            code_off[idx] = off == 0xFFFFFFFFu ? 0 : off;
            if (fns[idx] && off != 0xFFFFFFFFu && !force_interp)
                fns[idx]->jit_entry = (void *)((unsigned char *)mem + off);
        }
    }

    if (getenv("SXL_AOT_CODEDump")) {
        FILE *df = fopen("/tmp/sxls/aot_code_patched.bin", "wb");
        if (df) { fwrite(mem, 1, code_len, df); fclose(df); }
    }
    if (mem && mprotect(mem, mapped, PROT_READ | PROT_EXEC) != 0) {
        fprintf(stderr, "SXL AOT: mprotect failed\n");
        return 3;
    }

    if (g_verbose) {
        size_t nr = n_relocs;
        fprintf(stderr, "[aot] fns: %d, code: %zu bytes, relocs: %u, entry: %d\n",
                ih.n_fns, code_len, nr, ih.entry_idx);
    }

    /* ---- run ---- */
    SxlScope *globals = sxl_rt_globals_init();
    /* v1.14.0: bind every module fn as a globals value - the evaluator
     * env_set's top-level defs, so first-class uses (apply(factorial, 6))
     * must see them */
    for (int idx = 0; idx < ih.n_fns; idx++) {
        if (fns[idx] && fns[idx]->name && strcmp(fns[idx]->name, "__top__") != 0)
            sxl_rt_global_set(globals, fns[idx]->name, sxl_rt_make_ir_func_value(fns[idx]));
    }
    if (ih.entry_idx < 0 || ih.entry_idx >= ih.n_fns || !fns[ih.entry_idx]) {
        fprintf(stderr, "SXL AOT: no entry function\n");
        return 3;
    }
    SxlLoc loc = { 0, 0 };
    bool ok = true;
    SxlValue result = sxl_vm_call(fns[ih.entry_idx], NULL, 0, globals, loc, &ok);
    (void)result;

    /* v1.39.0: a typed i64 overflow deopts the call - re-run the whole
     * program on the evaluator from the payload's source text, where the
     * bigint promotion is exact. The partial run's output was buffered
     * and discarded. */
    if (sxl_deopt_requested() && src_len > 0) {
        /* the flag overrides a garbage error from the partial native run */
        ok = true;
        sxl_deopt_clear();
        char *srcc = malloc((size_t)src_len + 1);
        if (!srcc) return 3;
        memcpy(srcc, srcb, src_len);
        srcc[src_len] = 0;
        int rc = sxl_eval_source_only(srcc, "program");
        free(srcc);
        return rc;
    }

    if (!ok) {
        SxlLoc eloc; char *msg = NULL;
        if (sxl_error_take(&eloc, &msg)) {
            fprintf(stderr, "SX Runtime Error:\n\n%d:%d\n\n%s\n",
                    eloc.line, eloc.col, msg ? msg : "");
            free(msg);
        } else {
            fprintf(stderr, "SX Runtime Error\n");
        }
        return 3;
    }
    return 0;

corrupt:
    fprintf(stderr, "SXL AOT: corrupt program image (truncated)\n");
    return 3;
}
