/*
 * SXL - DEFLATE / gzip codec (v1.30.0). See sxl_deflate.h.
 */
#include "sxl_deflate.h"

#include <stdlib.h>
#include <string.h>

/* ================= bit writer / reader ================= */

typedef struct {
    uint8_t *buf;
    size_t   len, cap;
    uint32_t acc;      /* bit accumulator, LSB-first */
    int      nbits;
} bw_t;

static int bw_put(bw_t *w, uint32_t v, int n) {
    w->acc |= (v & ((1u << n) - 1)) << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        if (w->len == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 256;
            w->buf = realloc(w->buf, w->cap);
            if (!w->buf) return -1;
        }
        w->buf[w->len++] = (uint8_t)(w->acc & 0xFF);
        w->acc >>= 8;
        w->nbits -= 8;
    }
    return 0;
}

static int bw_flush(bw_t *w) {
    if (w->nbits > 0) {
        if (w->len == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 256;
            w->buf = realloc(w->buf, w->cap);
            if (!w->buf) return -1;
        }
        w->buf[w->len++] = (uint8_t)(w->acc & 0xFF);
        w->acc = 0;
        w->nbits = 0;
    }
    return 0;
}

typedef struct {
    const uint8_t *p;
    size_t n, pos;
    uint32_t acc;
    int nbits;
} br_t;

static int br_bits(br_t *r, int n, uint32_t *out) {
    while (r->nbits < n) {
        if (r->pos >= r->n) return -1;   /* out of input */
        r->acc |= (uint32_t)r->p[r->pos++] << r->nbits;
        r->nbits += 8;
    }
    *out = r->acc & ((1u << n) - 1);
    r->acc >>= n;
    r->nbits -= n;
    return 0;
}

/* ================= canonical Huffman tables ================= */

typedef struct {
    uint16_t counts[16];        /* number of codes per length */
    uint16_t symbols[288];      /* symbols ordered by (length, symbol) */
} huff_t;

static void huff_build(huff_t *h, const uint8_t *lengths, int nsym) {
    memset(h->counts, 0, sizeof(h->counts));
    for (int i = 0; i < nsym; i++) h->counts[lengths[i]]++;
    h->counts[0] = 0;
    uint16_t offs[16];
    offs[0] = 0;
    for (int i = 1; i < 16; i++) offs[i] = offs[i - 1] + h->counts[i - 1];
    for (int i = 0; i < nsym; i++)
        if (lengths[i]) h->symbols[offs[lengths[i]]++] = (uint16_t)i;
}

/* decode one symbol; returns the symbol or -1 on corrupt input */
static int huff_decode(br_t *r, const huff_t *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        uint32_t bit;
        if (br_bits(r, 1, &bit)) return -1;
        code |= (int)bit;
        int count = h->counts[len];
        if (code - first < count) return h->symbols[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

/* ================= fixed-Huffman constants ================= */

static uint8_t FIX_LIT[288];   /* literal/length lengths, built once */
static int fix_lit_ready = 0;
static void fix_lit_init(void) {
    if (fix_lit_ready) return;
    for (int i = 0; i < 288; i++)
        FIX_LIT[i] = (uint8_t)(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
    fix_lit_ready = 1;
}
static const uint8_t FIX_DIST[30] = { 5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5 };

/* ================= length/distance tables ================= */

static const uint16_t LEN_BASE[29] = {
    3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t LEN_EXTRA[29] = {
    0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t DIST_BASE[30] = {
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,
    3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t DIST_EXTRA[30] = {
    0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };

static int len_code(int l) {
    for (int i = 28; i >= 0; i--)
        if (l >= LEN_BASE[i]) return i;
    return 0;
}
static int dist_code(int d) {
    for (int i = 29; i >= 0; i--)
        if (d >= DIST_BASE[i]) return i;
    return 0;
}

/* DEFLATE packs Huffman codes MSB-first while the stream is LSB-first:
 * emit each code bit-reversed so the decoder reads it correctly. */
static uint32_t rev_bits(uint32_t v, int n) {
    uint32_t r = 0;
    for (int i = 0; i < n; i++) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}
static int bw_fixed_sym(bw_t *w, int sym) {
    if (sym < 144)      return bw_put(w, rev_bits((uint32_t)(0x30 + sym), 8), 8);
    if (sym < 256)      return bw_put(w, rev_bits((uint32_t)(0x190 + sym - 144), 9), 9);
    if (sym < 280)      return bw_put(w, rev_bits((uint32_t)(sym - 256), 7), 7);
    return bw_put(w, rev_bits((uint32_t)(0xC0 + sym - 280), 8), 8);
}

/* ================= compressor: fixed-Huffman LZ77 ================= */

#define WINDOW 32768
#define HSHIFT 4
#define HSIZE  (1 << 15)
#define MINMATCH 3
#define MAXMATCH 258

static int put_match(bw_t *w, int len, int dist) {
    int lc = len_code(len);
    if (bw_fixed_sym(w, 257 + lc)) return -1;
    if (bw_put(w, (uint32_t)(len - LEN_BASE[lc]), LEN_EXTRA[lc])) return -1;
    int dc = dist_code(dist);
    /* the distance code is a 5-bit Huffman code: MSB-first too */
    if (bw_put(w, rev_bits((uint32_t)dc, 5), 5)) return -1;
    if (bw_put(w, (uint32_t)(dist - DIST_BASE[dc]), DIST_EXTRA[dc])) return -1;
    return 0;
}

int sxl_deflate(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n) {
    bw_t w = {0};
    int32_t *head = malloc(sizeof(int32_t) * HSIZE);
    int32_t *prev = malloc(sizeof(int32_t) * (n ? n : 1));
    if (!head || !prev) { free(head); free(prev); free(w.buf); return -1; }
    for (int i = 0; i < HSIZE; i++) head[i] = -1;

    /* final fixed-Huffman block */
    if (bw_put(&w, 1, 1) || bw_put(&w, 1, 2)) goto fail;

    size_t i = 0;
    while (i < n) {
        int best_len = 0, best_dist = 0;
        if (i + MINMATCH <= n) {
            uint32_t h = ((uint32_t)in[i] | ((uint32_t)in[i + 1] << 8) |
                          ((uint32_t)in[i + 2] << 16)) << HSHIFT;
            int32_t cand = head[h & (HSIZE - 1)];
            int chain = 64;
            size_t maxm = n - i > MAXMATCH ? MAXMATCH : n - i;
            while (cand >= 0 && chain-- > 0) {
                size_t d = i - (size_t)cand;
                if (d == 0 || d > WINDOW) break;
                if (in[(size_t)cand + best_len] == in[i + best_len]) {
                    size_t l = 0;
                    while (l < maxm && in[(size_t)cand + l] == in[i + l]) l++;
                    if ((int)l > best_len) { best_len = (int)l; best_dist = (int)d; }
                }
                cand = prev[cand];
            }
        }
        if (best_len >= MINMATCH) {
            if (put_match(&w, best_len, best_dist)) goto fail;
            for (int k = 0; k < best_len && i + k + MINMATCH <= n; k++) {
                uint32_t h = ((uint32_t)in[i + k] | ((uint32_t)in[i + k + 1] << 8) |
                              ((uint32_t)in[i + k + 2] << 16)) << HSHIFT;
                prev[i + k] = head[h & (HSIZE - 1)];
                head[h & (HSIZE - 1)] = (int32_t)(i + k);
            }
            i += (size_t)best_len;
        } else {
            if (bw_fixed_sym(&w, in[i])) goto fail;
            if (i + MINMATCH <= n) {
                uint32_t h = ((uint32_t)in[i] | ((uint32_t)in[i + 1] << 8) |
                              ((uint32_t)in[i + 2] << 16)) << HSHIFT;
                prev[i] = head[h & (HSIZE - 1)];
                head[h & (HSIZE - 1)] = (int32_t)i;
            }
            i++;
        }
    }
    /* end-of-block symbol 256 */
    if (bw_fixed_sym(&w, 256) || bw_flush(&w)) goto fail;

    free(head);
    free(prev);
    *out = w.buf ? w.buf : malloc(1);
    if (!*out) { free(w.buf); return -1; }
    if (!w.buf) (*out)[0] = 0;
    *out_n = w.len;
    return 0;
fail:
    free(head); free(prev); free(w.buf);
    return -1;
}

/* ================= decompressor: full inflate ================= */

static int inflate_block(br_t *r, const huff_t *lt, const huff_t *dt,
                         uint8_t **out, size_t *len, size_t *cap) {
    for (;;) {
        int sym = huff_decode(r, lt);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (*len == *cap) { *cap = *cap ? *cap * 2 : 4096; *out = realloc(*out, *cap); if (!*out) return -1; }
            (*out)[(*len)++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym > 28) return -1;
            uint32_t extra = 0;
            if (LEN_EXTRA[sym] && br_bits(r, LEN_EXTRA[sym], &extra)) return -1;
            size_t l = LEN_BASE[sym] + extra;
            int dsym = huff_decode(r, dt);
            if (dsym < 0 || dsym > 29) return -1;
            extra = 0;
            if (DIST_EXTRA[dsym] && br_bits(r, DIST_EXTRA[dsym], &extra)) return -1;
            size_t d = DIST_BASE[dsym] + extra;
            if (d > *len) return -1;   /* distance before start */
            for (size_t k = 0; k < l; k++) {
                if (*len == *cap) { *cap = *cap ? *cap * 2 : 4096; *out = realloc(*out, *cap); if (!*out) return -1; }
                (*out)[*len] = (*out)[*len - d];
                (*len)++;
            }
        }
    }
}

static int read_dynamic_tables(br_t *r, huff_t *lt, huff_t *dt) {
    static const uint8_t ORD[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
    uint32_t v;
    if (br_bits(r, 5, &v)) return -1;
    int hlit = (int)v + 257;
    if (br_bits(r, 5, &v)) return -1;
    int hdist = (int)v + 1;
    if (br_bits(r, 4, &v)) return -1;
    int hclen = (int)v + 4;
    uint8_t clen[19];
    memset(clen, 0, sizeof(clen));
    for (int i = 0; i < hclen; i++) {
        if (br_bits(r, 3, &v)) return -1;
        clen[ORD[i]] = (uint8_t)v;
    }
    huff_t cl;
    huff_build(&cl, clen, 19);
    uint8_t lens[288 + 32];
    memset(lens, 0, sizeof(lens));
    int i = 0;
    while (i < hlit + hdist) {
        int sym = huff_decode(r, &cl);
        if (sym < 0) return -1;
        if (sym < 16) { lens[i++] = (uint8_t)sym; continue; }
        int rep = 0;
        uint8_t val = 0;
        if (sym == 16) {
            if (i == 0) return -1;
            val = lens[i - 1];
            if (br_bits(r, 2, &v)) return -1;
            rep = 3 + (int)v;
        } else if (sym == 17) {
            if (br_bits(r, 3, &v)) return -1;
            rep = 3 + (int)v;
        } else {
            if (br_bits(r, 7, &v)) return -1;
            rep = 11 + (int)v;
        }
        if (i + rep > hlit + hdist) return -1;
        while (rep-- > 0) lens[i++] = val;
    }
    huff_build(lt, lens, hlit);
    huff_build(dt, lens + hlit, hdist);
    return 0;
}

int sxl_inflate(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n) {
    br_t r = { in, n, 0, 0, 0 };
    uint8_t *buf = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        uint32_t final = 0, type = 0;
        if (br_bits(&r, 1, &final) || br_bits(&r, 2, &type)) goto fail;
        if (type == 0) {
            /* stored: skip to byte boundary, read LEN/NLEN, copy */
            r.acc = 0; r.nbits = 0;
            uint32_t l = 0, nl = 0;
            if (br_bits(&r, 16, &l) || br_bits(&r, 16, &nl)) goto fail;
            if ((l ^ 0xFFFF) != nl) goto fail;
            if (r.pos + l > r.n) goto fail;
            for (uint32_t k = 0; k < l; k++) {
                if (len == cap) { cap = cap ? cap * 2 : 4096; buf = realloc(buf, cap); if (!buf) goto fail; }
                buf[len++] = in[r.pos + k];
            }
            r.pos += l;
        } else if (type == 1) {
            huff_t lt, dt;
            fix_lit_init();
            huff_build(&lt, FIX_LIT, 288);
            huff_build(&dt, FIX_DIST, 30);
            if (inflate_block(&r, &lt, &dt, &buf, &len, &cap)) goto fail;
        } else if (type == 2) {
            huff_t lt, dt;
            if (read_dynamic_tables(&r, &lt, &dt)) goto fail;
            if (inflate_block(&r, &lt, &dt, &buf, &len, &cap)) goto fail;
        } else {
            goto fail;
        }
        if (final) break;
    }
    *out = buf ? buf : malloc(1);
    if (!*out) goto fail;
    if (!buf) (*out)[0] = 0;
    *out_n = len;
    return 0;
fail:
    free(buf);
    return -1;
}

/* ================= gzip container (RFC 1952) ================= */

uint32_t sxl_crc32(const uint8_t *p, size_t n) {
    static uint32_t table[256];
    static int built = 0;
    if (!built) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        built = 1;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

int sxl_gzip_compress(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n) {
    uint8_t *body = NULL;
    size_t body_n = 0;
    if (sxl_deflate(in, n, &body, &body_n)) return -1;
    size_t total = 10 + body_n + 8;
    uint8_t *o = malloc(total);
    if (!o) { free(body); return -1; }
    o[0] = 0x1F; o[1] = 0x8B; o[2] = 8; o[3] = 0;   /* magic, deflate, no flags */
    o[4] = o[5] = o[6] = o[7] = 0;                   /* MTIME = 0 (deterministic) */
    o[8] = 0; o[9] = 255;                            /* XFL, OS = unknown */
    memcpy(o + 10, body, body_n);
    uint32_t crc = sxl_crc32(in, n);
    uint32_t isize = (uint32_t)n;
    memcpy(o + 10 + body_n, &crc, 4);
    memcpy(o + 10 + body_n + 4, &isize, 4);
    free(body);
    *out = o;
    *out_n = total;
    return 0;
}

int sxl_gzip_decompress(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n) {
    if (n < 18 || in[0] != 0x1F || in[1] != 0x8B || in[2] != 8) return -1;
    uint8_t flg = in[3];
    size_t pos = 10;
    if (flg & 0x04) {   /* FEXTRA */
        if (pos + 2 > n) return -1;
        uint16_t xlen = (uint16_t)(in[pos] | (in[pos + 1] << 8));
        pos += 2 + xlen;
    }
    if (flg & 0x08) { while (pos < n && in[pos]) pos++; pos++; }   /* FNAME */
    if (flg & 0x10) { while (pos < n && in[pos]) pos++; pos++; }   /* FCOMMENT */
    if (flg & 0x02) pos += 2;                                      /* FHCRC */
    if (pos >= n) return -1;
    uint8_t *body = NULL;
    size_t body_n = 0;
    if (sxl_inflate(in + pos, n - pos - 8, &body, &body_n)) return -1;
    uint32_t crc, isize;
    memcpy(&crc, in + n - 8, 4);
    memcpy(&isize, in + n - 4, 4);
    if (sxl_crc32(body, body_n) != crc || (uint32_t)body_n != isize) {
        free(body);
        return -1;   /* corrupt stream */
    }
    *out = body;
    *out_n = body_n;
    return 0;
}
