/* speedtest dispatch: run one benchmark by name, print "CHECKSUM <n>". */
#include "bench.h"

struct entry {
    const char *name;
    long long (*fn)(void);
};

static const struct entry TAB[] = {
    {"fib", bench_fib},
    {"loop_lcg", bench_loop_lcg},
    {"primes_sieve", bench_primes_sieve},
    {"primes_trial", bench_primes_trial},
    {"nbody", bench_nbody},
    {"mandel", bench_mandel},
    {"matmul", bench_matmul},
    {"dot_f64", bench_dot_f64},
    {"trig", bench_trig},
    {"crc32", bench_crc32},
    {"sha256", bench_sha256},
    {"wordcount", bench_wordcount},
    {"charfreq", bench_charfreq},
    {"digitsum", bench_digitsum},
    {"popcount", bench_popcount},
    {"sortuniq", bench_sortuniq},
    {"stats", bench_stats},
    {"linreg", bench_linreg},
    {"histogram", bench_histogram},
    {"kmeans", bench_kmeans},
    {"fft", bench_fft},
    {"blur", bench_blur},
    {"movavg", bench_movavg},
    {"arrayops", bench_arrayops},
    {"hashmap", bench_hashmap},
    {"strbuild", bench_strbuild},
    {"bintree", bench_bintree},
    {"kvparse", bench_kvparse},
    {"base64", bench_base64},
    {"gzip", bench_gzip},
    {"httpget", bench_httpget},
    {"httpparse", bench_httpparse},
    {"pingpong", bench_pingpong},
};

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: bench <name>\n");
        return 2;
    }
    for (size_t i = 0; i < sizeof(TAB) / sizeof(TAB[0]); i++)
        if (strcmp(argv[1], TAB[i].name) == 0) {
            printf("CHECKSUM %lld\n", TAB[i].fn());
            return 0;
        }
    fprintf(stderr, "unknown bench: %s\n", argv[1]);
    return 2;
}
