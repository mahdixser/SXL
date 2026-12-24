// speedtest (C++) dispatch: run one benchmark by name.
#include "bench.hpp"
#include <cstring>
#include <vector>
#include <utility>

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: bench <name>\n");
        return 2;
    }
    const std::vector<std::pair<const char *, long long (*)()>> TAB = {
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
    for (const auto &e : TAB)
        if (strcmp(argv[1], e.first) == 0) {
            printf("CHECKSUM %lld\n", e.second());
            return 0;
        }
    fprintf(stderr, "unknown bench: %s\n", argv[1]);
    return 2;
}
