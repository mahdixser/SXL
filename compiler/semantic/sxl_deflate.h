#ifndef SXL_DEFLATE_H
#define SXL_DEFLATE_H

#include <stddef.h>
#include <stdint.h>

int sxl_gzip_compress(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n);
int sxl_gzip_decompress(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n);

int sxl_deflate(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n);
int sxl_inflate(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n);

uint32_t sxl_crc32(const uint8_t *p, size_t n);

#endif
