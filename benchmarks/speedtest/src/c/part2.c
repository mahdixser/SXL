/* speedtest part 2: stats..pingpong (analysis, memory, text, network). */
#include "bench.h"
#include <pthread.h>
#include <semaphore.h>
#include <zlib.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

long long bench_stats(void) {
    long long n = 5000000;
    double *xs = malloc(n * sizeof(double));
    lcg_seed();
    for (long long i = 0; i < n; i++)
        xs[i] = (double)(lcg_next() % 2000000) / 1000.0 - 1000.0;
    double s = 0.0;
    for (long long i = 0; i < n; i++)
        s = s + xs[i];
    double mean = s / n;
    double v = 0.0, mn = xs[0], mx = xs[0];
    for (long long i = 0; i < n; i++) {
        double x = xs[i];
        double d = x - mean;
        v = v + d * d;
        if (x < mn) mn = x;
        if (x > mx) mx = x;
    }
    double var = v / n;
    long long a = safe_mod((long long)(mean * 1000000.0));
    long long b = safe_mod((long long)(var * 1000000.0));
    free(xs);
    return a ^ b;
}

long long bench_linreg(void) {
    long long n = 4000000;
    lcg_seed();
    double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    for (long long i = 0; i < n; i++) {
        double x = (double)(i % 100000) * 0.001;
        double y = 2.0 * x + ((double)(lcg_next() % 2000) / 1000.0 - 1.0);
        sx = sx + x;
        sy = sy + y;
        sxx = sxx + x * x;
        sxy = sxy + x * y;
    }
    double fn = (double)n;
    double slope = (fn * sxy - sx * sy) / (fn * sxx - sx * sx);
    double intercept = (sy - slope * sx) / fn;
    long long a = safe_mod((long long)(slope * 1000000000.0));
    long long b = safe_mod((long long)(intercept * 1000000.0));
    return a ^ b;
}

long long bench_histogram(void) {
    long long bins[64];
    memset(bins, 0, sizeof(bins));
    lcg_seed();
    for (long long i = 0; i < 6000000; i++) {
        long long v = (long long)(lcg_next() % 1000000);
        bins[v % 64]++;
    }
    long long total = 0;
    for (int i = 0; i < 64; i++)
        total += bins[i] * (i * i + 3);
    return total;
}

long long bench_kmeans(void) {
    long long pts = 20000, k = 8, iters = 10;
    double *px = malloc(pts * sizeof(double));
    double *py = malloc(pts * sizeof(double));
    lcg_seed();
    for (long long i = 0; i < pts; i++) {
        px[i] = (double)(lcg_next() % 100000) / 100.0 - 500.0;
        py[i] = (double)(lcg_next() % 100000) / 100.0 - 500.0;
    }
    double cx[8], cy[8];
    for (long long j = 0; j < k; j++) {
        cx[j] = px[j * 10];
        cy[j] = py[j * 10];
    }
    double sx[8], sy[8];
    long long sn[8];
    for (long long it = 0; it < iters; it++) {
        for (long long j = 0; j < k; j++) {
            sx[j] = 0.0; sy[j] = 0.0; sn[j] = 0;
        }
        for (long long i = 0; i < pts; i++) {
            double xi = px[i], yi = py[i];
            long long best = 0;
            double bd = (xi - cx[0]) * (xi - cx[0]) + (yi - cy[0]) * (yi - cy[0]);
            for (long long j = 1; j < k; j++) {
                double dx = xi - cx[j];
                double dy = yi - cy[j];
                double d = dx * dx + dy * dy;
                if (d < bd) {
                    bd = d;
                    best = j;
                }
            }
            sx[best] += xi;
            sy[best] += yi;
            sn[best]++;
        }
        for (long long j = 0; j < k; j++)
            if (sn[j] > 0) {
                cx[j] = sx[j] / sn[j];
                cy[j] = sy[j] / sn[j];
            }
    }
    double tx = 0.0, ty = 0.0;
    for (long long j = 0; j < k; j++) {
        tx = tx + cx[j];
        ty = ty + cy[j];
    }
    long long a = safe_mod((long long)(tx * 1000000.0));
    long long b = safe_mod((long long)(ty * 1000000.0));
    free(px); free(py);
    return a ^ b;
}

long long bench_fft(void) {
    long long n = 262144;
    double *re = malloc(n * sizeof(double));
    double *im = malloc(n * sizeof(double));
    for (long long i = 0; i < n; i++) {
        re[i] = ((double)(i % 1024) + 1.0) / 1024.0;
        im[i] = 0.0;
    }
    long long j = 0;
    for (long long i = 1; i < n; i++) {
        long long bit = n >> 1;
        while ((j & bit) != 0) {
            j = j ^ bit;
            bit = bit >> 1;
        }
        j = j ^ bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    long long ln = 2;
    while (ln <= n) {
        double ang = -2.0 * 3.141592653589793 / ln;
        double wlr = cos(ang), wli = sin(ang);
        long long half = ln >> 1;
        for (long long i = 0; i < n; i += ln) {
            double wr = 1.0, wi = 0.0;
            for (long long jj = 0; jj < half; jj++) {
                long long k2 = i + jj + half;
                double ur = re[i + jj], ui = im[i + jj];
                double vr = re[k2] * wr - im[k2] * wi;
                double vi = re[k2] * wi + im[k2] * wr;
                re[i + jj] = ur + vr;
                im[i + jj] = ui + vi;
                re[k2] = ur - vr;
                im[k2] = ui - vi;
                double nwr = wr * wlr - wi * wli;
                wi = wr * wli + wi * wlr;
                wr = nwr;
            }
        }
        ln = ln << 1;
    }
    double sr = 0.0, si = 0.0;
    for (long long i = 0; i < n; i++) {
        sr = sr + re[i];
        si = si + im[i];
    }
    long long a = safe_mod((long long)(sr * 1000000.0));
    long long b = safe_mod((long long)(si * 1000000.0));
    free(re); free(im);
    return a ^ b;
}

long long bench_blur(void) {
    long long w = 600, h = 600;
    double *src = malloc(w * h * sizeof(double));
    double *dst = malloc(w * h * sizeof(double));
    lcg_seed();
    for (long long i = 0; i < w * h; i++) {
        src[i] = (double)(lcg_next() % 2000000) / 1000.0 - 1000.0;
        dst[i] = 0.0;
    }
    for (long long i = 1; i < h - 1; i++)
        for (long long j = 1; j < w - 1; j++) {
            long long idx = i * w + j;
            double s = src[idx - w - 1] + src[idx - w] + src[idx - w + 1];
            s = s + src[idx - 1] + src[idx] + src[idx + 1];
            s = s + src[idx + w - 1] + src[idx + w] + src[idx + w + 1];
            dst[idx] = s / 9.0;
        }
    double total = 0.0;
    for (long long i = 0; i < w * h; i++)
        total = total + dst[i];
    free(src); free(dst);
    return safe_mod((long long)(total * 1000000.0));
}

long long bench_movavg(void) {
    long long n = 3000000, w = 16;
    double *xs = malloc(n * sizeof(double));
    lcg_seed();
    for (long long i = 0; i < n; i++)
        xs[i] = (double)(lcg_next() % 2000000) / 1000.0 - 1000.0;
    double acc = 0.0;
    double fw = (double)w;
    for (long long i = w; i < n; i++) {
        double s = 0.0;
        for (long long kk = i - w; kk < i; kk++)
            s = s + xs[kk];
        acc = acc + s / fw;
    }
    free(xs);
    return safe_mod((long long)(acc * 1000.0));
}

long long bench_arrayops(void) {
    long long n = 2000000;
    long long *xs = malloc(n * sizeof(long long));
    long long *ys = malloc(n * sizeof(long long));
    lcg_seed();
    for (long long i = 0; i < n; i++)
        xs[i] = (long long)(lcg_next() % 1000000);
    for (long long i = 0; i < n; i++)
        ys[i] = xs[i];
    long long half = n / 2;
    for (long long i = 0; i < half; i++) {
        long long t = xs[i];
        xs[i] = xs[n - 1 - i];
        xs[n - 1 - i] = t;
    }
    long long total = 0;
    for (long long i = 0; i < n; i++)
        total = total + xs[i];
    long long cs = total % BM + ys[0] % 1000 + xs[0] % 1000;
    free(xs); free(ys);
    return cs;
}

/* open addressing, capacity 2^20, linear probe */
#define HCAP 1048576LL
static int64_t hm_keys[HCAP];
static int64_t hm_vals[HCAP];

static uint64_t hm_hash(int64_t k) {
    return (uint64_t)k * 2654435761u & (uint64_t)(HCAP - 1);
}

long long bench_hashmap(void) {
    long long n = 500000, lookups = 1000000;
    for (long long i = 0; i < HCAP; i++) hm_keys[i] = -1;
    long long distinct = 0;
    lcg_seed();
    for (long long i = 0; i < n; i++) {
        int64_t k = (int64_t)(lcg_next() % (uint64_t)n);
        uint64_t h = hm_hash(k);
        while (hm_keys[h] != -1 && hm_keys[h] != k) h = (h + 1) & (HCAP - 1);
        if (hm_keys[h] == -1) {
            hm_keys[h] = k;
            distinct++;
        }
        hm_vals[h] = k * 3;
    }
    long long total = 0;
    for (long long i = 0; i < lookups; i++) {
        int64_t k = (int64_t)(lcg_next() % (uint64_t)n);
        uint64_t h = hm_hash(k);
        while (hm_keys[h] != -1 && hm_keys[h] != k) h = (h + 1) & (HCAP - 1);
        if (hm_keys[h] == k)
            total += hm_vals[h];
    }
    long long cs = total % BM + distinct;
    return cs;
}

long long bench_strbuild(void) {
    long long nwords = 2000000;
    uint8_t *picks = malloc(nwords);
    lcg_seed();
    for (long long i = 0; i < nwords; i++)
        picks[i] = (uint8_t)(lcg_next() % 20);
    size_t cap = 0;
    for (long long i = 0; i < nwords; i++)
        cap += strlen(WORDS[picks[i]]) + 1;
    char *buf = malloc(cap);
    size_t off = 0;
    for (long long i = 0; i < nwords; i++) {
        size_t wl = strlen(WORDS[picks[i]]);
        memcpy(buf + off, WORDS[picks[i]], wl);
        off += wl;
        buf[off] = ' ';
        off++;
    }
    buf[off - 1] = 0;
    size_t len = off - 1;
    long long cs = (long long)len + (long long)buf[0] + (long long)(unsigned char)buf[len - 1];
    free(picks); free(buf);
    return cs;
}

typedef struct BTNode {
    struct BTNode *l, *r;
} BTNode;

static BTNode *bt_make(long long d) {
    if (d == 0) return NULL;
    BTNode *node = malloc(sizeof(BTNode));
    node->l = bt_make(d - 1);
    node->r = bt_make(d - 1);
    return node;
}

static long long bt_check(const BTNode *t) {
    if (t == NULL) return 1;
    return 1 + bt_check(t->l) + bt_check(t->r);
}

long long bench_bintree(void) {
    BTNode *t1 = bt_make(18);
    long long c1 = bt_check(t1);
    BTNode *t2 = bt_make(18);
    long long c2 = bt_check(t2);
    return c1 * 1000003 + c2;
}

long long bench_kvparse(void) {
    long long n = 500000;
    /* lines: "k100..k149" + "=" + 10-digit + "\n" -> 16 bytes each */
    char *text = malloc(n * 16 + 1);
    size_t off = 0;
    for (long long i = 0; i < n; i++) {
        int wl = sprintf(text + off, "k%lld=%010lld\n", (long long)(100 + i % 50),
                         (long long)(1000000000 + i));
        off += wl;
    }
    long long i = 0, total = 0, lines = 0;
    long long m = (long long)off;
    while (i < m) {
        while (text[i] != '=') i++;
        i++;
        long long v = 0;
        while (text[i] != '\n') {
            v = v * 10 + (text[i] - '0');
            i++;
        }
        i++;
        total = total + v;
        lines++;
    }
    free(text);
    return total % BM + lines;
}

static const char B64T[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

long long bench_base64(void) {
    static unsigned char block[4096];
    lcg_seed();
    for (int i = 0; i < 4096; i++)
        block[i] = (unsigned char)(32 + lcg_next() % 96);
    size_t dlen = 4096 * 1536; /* 6MB */
    unsigned char *data = malloc(dlen);
    for (size_t off = 0; off < dlen; off += 4096)
        memcpy(data + off, block, 4096);
    size_t elen = 4 * ((dlen + 2) / 3);
    unsigned char *enc = malloc(elen + 1);
    unsigned char *dec = malloc(dlen + 1);
    long long total = 0;
    for (int p = 0; p < 2; p++) {
        size_t o = 0, di = 0;
        while (di + 3 <= dlen) {
            uint32_t v = ((uint32_t)data[di] << 16) | ((uint32_t)data[di + 1] << 8) | data[di + 2];
            enc[o++] = B64T[(v >> 18) & 63];
            enc[o++] = B64T[(v >> 12) & 63];
            enc[o++] = B64T[(v >> 6) & 63];
            enc[o++] = B64T[v & 63];
            di += 3;
        }
        size_t rem = dlen - di;
        if (rem == 1) {
            uint32_t v = (uint32_t)data[di] << 16;
            enc[o++] = B64T[(v >> 18) & 63];
            enc[o++] = B64T[(v >> 12) & 63];
            enc[o++] = '=';
            enc[o++] = '=';
        } else if (rem == 2) {
            uint32_t v = ((uint32_t)data[di] << 16) | ((uint32_t)data[di + 1] << 8);
            enc[o++] = B64T[(v >> 18) & 63];
            enc[o++] = B64T[(v >> 12) & 63];
            enc[o++] = B64T[(v >> 6) & 63];
            enc[o++] = '=';
        }
        size_t enclen = o;
        /* decode */
        static int8_t rev[256];
        static int rev_init = 0;
        if (!rev_init) {
            for (int i = 0; i < 256; i++) rev[i] = -1;
            for (int i = 0; i < 64; i++) rev[(unsigned char)B64T[i]] = (int8_t)i;
            rev_init = 1;
        }
        size_t ro = 0;
        for (size_t x = 0; x + 4 <= enclen; x += 4) {
            uint32_t v = ((uint32_t)rev[enc[x]] << 18) | ((uint32_t)rev[enc[x + 1]] << 12) |
                         ((uint32_t)rev[enc[x + 2]] << 6) | (uint32_t)rev[enc[x + 3]];
            dec[ro++] = (unsigned char)(v >> 16);
            if (enc[x + 2] != '=') dec[ro++] = (unsigned char)(v >> 8);
            if (enc[x + 3] != '=') dec[ro++] = (unsigned char)v;
        }
        if (ro == dlen && memcmp(dec, data, dlen) == 0)
            total += 1;
        total += (long long)enclen;
    }
    free(data); free(enc); free(dec);
    return total;
}

long long bench_gzip(void) {
    static const char *GW[16] = {
        "the", "quick", "brown", "fox", "jumps", "over", "lazy", "dog",
        "sxl", "bench", "press", "flow", "data", "text", "fast", "core"
    };
    char block[2048];
    size_t boff = 0;
    lcg_seed();
    for (int i = 0; i < 150; i++) {
        const char *w = GW[lcg_next() % 16];
        size_t wl = strlen(w);
        memcpy(block + boff, w, wl);
        boff += wl;
        block[boff++] = ' ';
    }
    block[boff - 1] = '\n';
    size_t dlen = boff * 11700; /* ~4MB */
    char *data = malloc(dlen);
    for (size_t off = 0; off < dlen; off += boff)
        memcpy(data + off, block, boff);
    uLongf clen = compressBound(dlen) + 64;
    char *comp = malloc(clen);
    uLongf clen2 = clen;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY);
    zs.next_in = (Bytef *)data;
    zs.avail_in = dlen;
    zs.next_out = (Bytef *)comp;
    zs.avail_out = clen2;
    deflate(&zs, Z_FINISH);
    uLong glen = clen2 - zs.avail_out;
    deflateEnd(&zs);
    char *back = malloc(dlen);
    uLongf dlen2 = dlen;
    z_stream zi;
    memset(&zi, 0, sizeof(zi));
    inflateInit2(&zi, 15 + 16);
    zi.next_in = (Bytef *)comp;
    zi.avail_in = glen;
    zi.next_out = (Bytef *)back;
    zi.avail_out = dlen2;
    inflate(&zi, Z_FINISH);
    uLong backlen = dlen2 - zi.avail_out;
    inflateEnd(&zi);
    long long total = (long long)glen;
    if (backlen == dlen && memcmp(back, data, dlen) == 0)
        total += 1;
    free(data); free(comp); free(back);
    return total;
}

static long long http_fetch_once(void) {
    static char rbuf[8192];
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(8975);
    sa.sin_addr.s_addr = htonl(0x7F000001u);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return 0;
    }
    const char *req = "GET /bench HTTP/1.0\r\nHost: localhost\r\n\r\n";
    size_t rl = strlen(req);
    size_t sent = 0;
    while (sent < rl) {
        ssize_t w = write(fd, req + sent, rl - sent);
        if (w <= 0) break;
        sent += (size_t)w;
    }
    size_t rn = 0;
    ssize_t k;
    while (rn < sizeof(rbuf) && (k = read(fd, rbuf + rn, sizeof(rbuf) - rn)) > 0)
        rn += (size_t)k;
    close(fd);
    char *p = strstr(rbuf, "\r\n\r\n");
    if (!p) return 0;
    return (long long)(rn - (size_t)(p - rbuf + 4));
}

long long bench_httpget(void) {
    long long total = 0;
    for (int i = 0; i < 400; i++)
        total += http_fetch_once();
    return total + 88;
}

long long bench_httpparse(void) {
    long long n = 80000;
    size_t cap = (size_t)n * 160 + 16;
    char *text = malloc(cap);
    size_t off = 0;
    for (long long i = 0; i < n; i++) {
        int wl = sprintf(text + off,
                         "GET /api/v1/item/%lld HTTP/1.1\r\n"
                         "Host: localhost\r\n"
                         "User-Agent: bench/1.0\r\n"
                         "Accept: */*\r\n"
                         "X-Request-Id: %lld\r\n"
                         "\r\n",
                         (long long)(1000000 + i % 900000),
                         (long long)(1000000000 + i));
        off += wl;
    }
    long long i = 0, paths_len = 0, names_len = 0, reqs = 0;
    long long m = (long long)off;
    while (i < m) {
        while (text[i] != ' ') i++;
        i++;
        long long pl = 0;
        while (text[i] != ' ') {
            pl++;
            i++;
        }
        i++;
        paths_len += pl;
        reqs++;
        while (text[i] != '\n') i++;
        i++;
        while (text[i] != '\r') {
            long long nl = 0;
            while (text[i] != ':') {
                nl++;
                i++;
            }
            i++;
            names_len += nl;
            while (text[i] != '\n') i++;
            i++;
        }
        i += 2;
    }
    free(text);
    long long cs = paths_len * 3 + names_len * 7 + reqs * 1000003;
    return cs % BM;
}

static sem_t semA, semB;
static long long ctrA, ctrB;

static void *ping_a(void *arg) {
    (void)arg;
    for (int i = 0; i < 100000; i++) {
        sem_wait(&semA);
        ctrA++;
        sem_post(&semB);
    }
    return NULL;
}

static void *ping_b(void *arg) {
    (void)arg;
    for (int i = 0; i < 100000; i++) {
        sem_wait(&semB);
        ctrB++;
        sem_post(&semA);
    }
    return NULL;
}

long long bench_pingpong(void) {
    sem_init(&semA, 0, 1);
    sem_init(&semB, 0, 0);
    ctrA = 0;
    ctrB = 0;
    pthread_t t1, t2;
    pthread_create(&t1, NULL, ping_a, NULL);
    pthread_create(&t2, NULL, ping_b, NULL);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    sem_destroy(&semA);
    sem_destroy(&semB);
    return ctrA + ctrB;
}
