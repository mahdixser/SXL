/* speedtest part 1: fib..sortuniq (compute + counting). */
#include "bench.h"

static long long fibrec(long long n) {
    if (n < 2) return n;
    return fibrec(n - 1) + fibrec(n - 2);
}

long long bench_fib(void) {
    return fibrec(35);
}

long long bench_loop_lcg(void) {
    lcg_seed();
    uint64_t total = 0;
    for (long long i = 0; i < 30000000; i++) {
        uint64_t s = lcg_next();
        total += (s >> 33) & 127;
    }
    return (long long)total;
}

static long long sieve_count(long long n) {
    char *marks = calloc((size_t)n + 1, 1);
    long long count = 0;
    for (long long i = 2; i <= n; i++) {
        if (marks[i] == 0) {
            count++;
            for (long long j = i * i; j <= n; j += i) marks[j] = 1;
        }
    }
    free(marks);
    return count;
}

long long bench_primes_sieve(void) {
    return sieve_count(4000000) + sieve_count(4000000);
}

static int is_prime_ll(long long n) {
    if (n < 2) return 0;
    if (n % 2 == 0) return n == 2;
    if (n % 3 == 0) return n == 3;
    long long d = 5;
    while (d * d <= n) {
        if (n % d == 0) return 0;
        d += 2;
        if (n % d == 0) return 0;
        d += 4;
    }
    return 1;
}

long long bench_primes_trial(void) {
    long long count = 0;
    for (long long i = 0; i < 250000; i++)
        if (is_prime_ll(i)) count++;
    return count;
}

long long bench_nbody(void) {
    double m[3] = {1.0, 2.0, 3.0};
    double px[3] = {1.0, 2.0, 3.0};
    double py[3] = {4.0, 5.0, 6.0};
    double pz[3] = {7.0, 8.0, 9.0};
    double vx[3] = {0.1, 0.2, 0.3};
    double vy[3] = {0.4, 0.5, 0.6};
    double vz[3] = {0.7, 0.8, 0.9};
    double dt = 0.01;
    for (long long s = 0; s < 400000; s++) {
        for (int a = 0; a < 3; a++) {
            int b = a + 1;
            while (b < 3) {
                double dx = px[b] - px[a];
                double dy = py[b] - py[a];
                double dz = pz[b] - pz[a];
                double d2 = dx * dx + dy * dy + dz * dz;
                double dist = sqrt(d2);
                double f = dt / (d2 * dist);
                double fa = f * m[b];
                double fb = f * m[a];
                vx[a] = vx[a] + dx * fa;
                vy[a] = vy[a] + dy * fa;
                vz[a] = vz[a] + dz * fa;
                vx[b] = vx[b] - dx * fb;
                vy[b] = vy[b] - dy * fb;
                vz[b] = vz[b] - dz * fb;
                b++;
            }
        }
        for (int a = 0; a < 3; a++) {
            px[a] = px[a] + vx[a] * dt;
            py[a] = py[a] + vy[a] * dt;
            pz[a] = pz[a] + vz[a] * dt;
        }
    }
    double total = px[0] + px[1] + px[2] + py[0] + py[1] + py[2];
    return safe_mod((long long)(total * 1000000.0));
}

long long bench_mandel(void) {
    long long w = 500, h = 400, maxit = 100;
    long long total = 0;
    for (long long py = 0; py < h; py++) {
        double y0 = (double)py * 4.0 / h - 2.0;
        for (long long px = 0; px < w; px++) {
            double x0 = (double)px * 7.0 / w - 3.5;
            double x = 0.0, y = 0.0;
            long long it = 0;
            while (it < maxit && x * x + y * y <= 4.0) {
                double xt = x * x - y * y + x0;
                y = 2.0 * x * y + y0;
                x = xt;
                it++;
            }
            total += it;
        }
    }
    return total;
}

long long bench_matmul(void) {
    long long n = 200;
    static int64_t a[200][200], b[200][200], c[200][200];
    for (long long i = 0; i < n; i++)
        for (long long j = 0; j < n; j++) {
            a[i][j] = (i * 7 + j * 13) % 1000 - 500;
            b[i][j] = (i * 11 + j * 3) % 1000 - 500;
        }
    for (long long i = 0; i < n; i++)
        for (long long j = 0; j < n; j++) {
            int64_t s = 0;
            for (long long k = 0; k < n; k++)
                s = s + a[i][k] * b[k][j];
            c[i][j] = s;
        }
    int64_t total = 0;
    for (long long i = 0; i < n; i++)
        for (long long j = 0; j < n; j++)
            total = total + c[i][j];
    return safe_mod((long long)total);
}

long long bench_dot_f64(void) {
    long long n = 1000000, p = 50;
    double *xs = malloc(n * sizeof(double));
    double *ys = malloc(n * sizeof(double));
    lcg_seed();
    for (long long i = 0; i < n; i++) {
        xs[i] = (double)(lcg_next() % 2000000) / 1000.0 - 1000.0;
        ys[i] = (double)(lcg_next() % 2000000) / 1000.0 - 1000.0;
    }
    double acc = 0.0;
    for (long long pp = 0; pp < p; pp++) {
        double dot = 0.0;
        for (long long i = 0; i < n; i++)
            dot = dot + xs[i] * ys[i];
        acc = acc + dot;
    }
    free(xs); free(ys);
    return safe_mod((long long)(acc * 1000.0));
}

long long bench_trig(void) {
    long long n = 4000000;
    double acc = 0.0;
    for (long long i = 0; i < n; i++) {
        double x = (double)(i % 8192) * 0.001;
        acc = acc + sin(x) + cos(x) + sqrt(x + 1.0);
    }
    return safe_mod((long long)(acc * 1000.0));
}

static uint32_t crc_table[256];

static void crc_table_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}

static uint32_t crc32_buf(const unsigned char *buf, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
        crc = crc_table[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

static void lcg_block4096(unsigned char *out) {
    lcg_seed();
    for (int i = 0; i < 4096; i++)
        out[i] = (unsigned char)(lcg_next() % 256);
}

long long bench_crc32(void) {
    crc_table_init();
    static unsigned char block[4096];
    lcg_block4096(block);
    size_t n = 4096 * 8192; /* 32MB */
    unsigned char *data = malloc(n);
    for (size_t off = 0; off < n; off += 4096)
        memcpy(data + off, block, 4096);
    uint32_t crc = crc32_buf(data, n);
    free(data);
    return (long long)crc;
}

/* ---- compact SHA-256 (same standard implementation as C++/Rust) ---- */
static const uint32_t K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t ror32(uint32_t x, int r) {
    return (x >> r) | (x << (32 - r));
}

static void sha256(const uint8_t *msg, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    size_t total = ((len + 9 + 63) / 64) * 64;
    uint8_t *buf = calloc(total, 1);
    memcpy(buf, msg, len);
    buf[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++)
        buf[total - 1 - i] = (uint8_t)(bits >> (8 * i));
    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)buf[off + 4 * i] << 24) |
                   ((uint32_t)buf[off + 4 * i + 1] << 16) |
                   ((uint32_t)buf[off + 4 * i + 2] << 8) |
                   (uint32_t)buf[off + 4 * i + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
            uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(h[i] >> 8);
        out[4 * i + 3] = (uint8_t)h[i];
    }
    free(buf);
}

static void sha_hex32(const uint8_t dg[32], char *out /* 65 bytes */) {
    static const char hexd[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hexd[dg[i] >> 4];
        out[2 * i + 1] = hexd[dg[i] & 15];
    }
    out[64] = 0;
}

static long long hex_head_val(const char *h) {
    long long v = 0;
    for (int i = 0; i < 8; i++) {
        char c = h[i];
        if (c >= '0' && c <= '9') v = v * 16 + (c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (c - 'a' + 10);
        else v = v * 16 + (c - 'A' + 10);
    }
    return v;
}

long long bench_sha256(void) {
    static unsigned char block[4096];
    lcg_block4096(block);
    size_t dlen = 4096 * 2048; /* 8MB */
    uint8_t *input = malloc(dlen + 64);
    for (size_t off = 0; off < dlen; off += 4096)
        memcpy(input + off, block, 4096);
    char hex[65];
    strcpy(hex, "seed");
    for (int p = 0; p < 3; p++) {
        size_t hlen = strlen(hex);
        memcpy(input + dlen, hex, hlen);
        uint8_t dg[32];
        sha256(input, dlen + hlen, dg);
        sha_hex32(dg, hex);
    }
    free(input);
    return hex_head_val(hex);
}

const char *WORDS[20] = {
    "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta",
    "theta", "iota", "kappa", "lambda", "mu", "nu", "xi",
    "omicron", "pi", "rho", "sigma", "tau", "upsilon"
};

long long bench_wordcount(void) {
    long long nwords = 2500000;
    uint8_t *picks = malloc(nwords);
    lcg_seed();
    for (long long i = 0; i < nwords; i++)
        picks[i] = (uint8_t)(lcg_next() % 20);
    size_t cap = 0;
    for (long long i = 0; i < nwords; i++)
        cap += strlen(WORDS[picks[i]]) + 1;
    char *text = malloc(cap);
    size_t off = 0;
    for (long long i = 0; i < nwords; i++) {
        size_t wl = strlen(WORDS[picks[i]]);
        memcpy(text + off, WORDS[picks[i]], wl);
        off += wl;
        text[off] = ' ';
        off++;
    }
    text[off - 1] = 0;
    free(picks);
    long long n_tokens = 0, n_chars = 0, longest = 0, cur = 0;
    long long m = (long long)strlen(text);
    for (long long i = 0; i < m; i++) {
        char ch = text[i];
        if (ch == ' ') {
            if (cur > 0) {
                n_tokens++;
                n_chars += cur;
                if (cur > longest) longest = cur;
                cur = 0;
            }
        } else {
            cur++;
        }
    }
    if (cur > 0) {
        n_tokens++;
        n_chars += cur;
        if (cur > longest) longest = cur;
    }
    free(text);
    return n_tokens * 1000003 + n_chars + longest;
}

long long bench_charfreq(void) {
    static unsigned char block[4096];
    lcg_seed();
    for (int i = 0; i < 4096; i++)
        block[i] = (unsigned char)(32 + lcg_next() % 96);
    size_t n = 4096 * 5120; /* 20MB */
    unsigned char *text = malloc(n);
    for (size_t off = 0; off < n; off += 4096)
        memcpy(text + off, block, 4096);
    long long bins[128];
    memset(bins, 0, sizeof(bins));
    for (size_t i = 0; i < n; i++)
        bins[text[i]]++;
    long long total = 0;
    for (int i = 0; i < 128; i++)
        total += bins[i] * (i * i + 3);
    free(text);
    return total;
}

long long bench_digitsum(void) {
    long long n = 2000000, total = 0;
    for (long long i = 1; i <= n; i++) {
        long long m = i;
        while (m > 0) {
            total += m % 10;
            m /= 10;
        }
    }
    return total;
}

long long bench_popcount(void) {
    long long total = 0;
    lcg_seed();
    for (long long i = 0; i < 5000000; i++) {
        uint64_t v = lcg_next();
        v = v - ((v >> 1) & 6148914691236517205ULL);
        v = (v & 3689348814741910323ULL) + ((v >> 2) & 3689348814741910323ULL);
        v = (v + (v >> 4)) & 1085102592524099072ULL;
        long long c = (long long)(v & 255) + (long long)((v >> 8) & 255) +
                      (long long)((v >> 16) & 255) + (long long)((v >> 24) & 255);
        c += (long long)((v >> 32) & 255) + (long long)((v >> 40) & 255) +
             (long long)((v >> 48) & 255) + (long long)((v >> 56) & 255);
        total += c;
    }
    return total;
}

static int cmp_ll(const void *x, const void *y) {
    long long a = *(const long long *)x, b = *(const long long *)y;
    return (a > b) - (a < b);
}

long long bench_sortuniq(void) {
    long long n = 200000;
    long long *xs = malloc(n * sizeof(long long));
    lcg_seed();
    for (long long i = 0; i < n; i++)
        xs[i] = (long long)(lcg_next() % 1000000000);
    qsort(xs, n, sizeof(long long), cmp_ll);
    long long distinct = 1;
    for (long long i = 1; i < n; i++)
        if (xs[i] != xs[i - 1]) distinct++;
    long long cs = distinct + xs[0] % 1000 + xs[n - 1] % 1000;
    free(xs);
    return cs;
}
