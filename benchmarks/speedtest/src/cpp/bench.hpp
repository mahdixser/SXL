// speedtest shared helpers (C++) - mirrors src/c/bench.h.
#ifndef SPEEDTEST_BENCH_HPP
#define SPEEDTEST_BENCH_HPP

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>

#define BM 1000000007LL

static inline long long safe_mod(long long v) {
    return ((v % BM) + BM) % BM;
}

extern const char *WORDS[20];

extern uint64_t g_lcg_state;
void lcg_seed();
uint64_t lcg_next();

long long bench_fib();
long long bench_loop_lcg();
long long bench_primes_sieve();
long long bench_primes_trial();
long long bench_nbody();
long long bench_mandel();
long long bench_matmul();
long long bench_dot_f64();
long long bench_trig();
long long bench_crc32();
long long bench_sha256();
long long bench_wordcount();
long long bench_charfreq();
long long bench_digitsum();
long long bench_popcount();
long long bench_sortuniq();
long long bench_stats();
long long bench_linreg();
long long bench_histogram();
long long bench_kmeans();
long long bench_fft();
long long bench_blur();
long long bench_movavg();
long long bench_arrayops();
long long bench_hashmap();
long long bench_strbuild();
long long bench_bintree();
long long bench_kvparse();
long long bench_base64();
long long bench_gzip();
long long bench_httpget();
long long bench_httpparse();
long long bench_pingpong();

#endif
