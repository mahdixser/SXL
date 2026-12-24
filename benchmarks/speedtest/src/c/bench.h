/* speedtest shared helpers - identical algorithms across languages.
   No -march=native, no -ffast-math anywhere: float results must be
   bit-identical across C, C++, Rust, Python and SXL. */
#ifndef SPEEDTEST_BENCH_H
#define SPEEDTEST_BENCH_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#define BM 1000000007LL

extern const char *WORDS[20];

static inline long long safe_mod(long long v) {
    return ((v % BM) + BM) % BM;
}

static uint64_t lcg_state;

static inline void lcg_seed(void) {
    lcg_state = 88172645463325252ULL;
}

static inline uint64_t lcg_next(void) {
    lcg_state = lcg_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return lcg_state & 0x7FFFFFFFFFFFFFFFULL;
}

long long bench_fib(void);
long long bench_loop_lcg(void);
long long bench_primes_sieve(void);
long long bench_primes_trial(void);
long long bench_nbody(void);
long long bench_mandel(void);
long long bench_matmul(void);
long long bench_dot_f64(void);
long long bench_trig(void);
long long bench_crc32(void);
long long bench_sha256(void);
long long bench_wordcount(void);
long long bench_charfreq(void);
long long bench_digitsum(void);
long long bench_popcount(void);
long long bench_sortuniq(void);
long long bench_stats(void);
long long bench_linreg(void);
long long bench_histogram(void);
long long bench_kmeans(void);
long long bench_fft(void);
long long bench_blur(void);
long long bench_movavg(void);
long long bench_arrayops(void);
long long bench_hashmap(void);
long long bench_strbuild(void);
long long bench_bintree(void);
long long bench_kvparse(void);
long long bench_base64(void);
long long bench_gzip(void);
long long bench_httpget(void);
long long bench_httpparse(void);
long long bench_pingpong(void);

#endif
