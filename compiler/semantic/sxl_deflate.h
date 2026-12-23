/*
 * SXL - DEFLATE / gzip codec (v1.30.0). RFC 1950/1951/1952, no deps.
 *
 * Compressor: greedy LZ77 (32 KiB window, hash chains over 3-byte
 * prefixes) emitting fixed-Huffman blocks - simple, deterministic and
 * good enough for source/code payloads.
 * Decompressor: full inflate - stored, fixed-Huffman and dynamic-Huffman
 * blocks, so any real gzip file decodes.
 *
 * All functions return 0 on success. Byte buffers are caller-owned.
 */
#ifndef SXL_DEFLATE_H
#define SXL_DEFLATE_H

#include <stddef.h>
#include <stdint.h>

/* gzip container (RFC 1952): deflate with CRC32 + ISIZE trailer */
int sxl_gzip_compress(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n);
int sxl_gzip_decompress(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n);

/* raw DEFLATE streams (RFC 1951) */
int sxl_deflate(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n);
int sxl_inflate(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n);

/* CRC32 (polynomial 0xEDB88320) */
uint32_t sxl_crc32(const uint8_t *p, size_t n);

#endif /* SXL_DEFLATE_H */
