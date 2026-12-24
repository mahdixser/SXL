// speedtest (C++) part 2: stats..pingpong - idiomatic C++.
#include "bench.hpp"
#include <vector>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <thread>
#include <semaphore>
#include <cmath>
#include <zlib.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

long long bench_stats() {
    long long n = 5000000;
    std::vector<double> xs(n);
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
    return a ^ b;
}

long long bench_linreg() {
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

long long bench_histogram() {
    long long bins[64] = {0};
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

long long bench_kmeans() {
    long long pts = 20000, k = 8, iters = 10;
    std::vector<double> px(pts), py(pts);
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
    return a ^ b;
}

long long bench_fft() {
    long long n = 262144;
    std::vector<double> re(n), im(n);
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
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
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
    return a ^ b;
}

long long bench_blur() {
    long long w = 600, h = 600;
    std::vector<double> src(w * h), dst(w * h, 0.0);
    lcg_seed();
    for (long long i = 0; i < w * h; i++)
        src[i] = (double)(lcg_next() % 2000000) / 1000.0 - 1000.0;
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
    return safe_mod((long long)(total * 1000000.0));
}

long long bench_movavg() {
    long long n = 3000000, w = 16;
    std::vector<double> xs(n);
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
    return safe_mod((long long)(acc * 1000.0));
}

long long bench_arrayops() {
    long long n = 2000000;
    std::vector<long long> xs(n), ys(n);
    lcg_seed();
    for (long long i = 0; i < n; i++)
        xs[i] = (long long)(lcg_next() % 1000000);
    for (long long i = 0; i < n; i++)
        ys[i] = xs[i];
    long long half = n / 2;
    for (long long i = 0; i < half; i++) {
        std::swap(xs[i], xs[n - 1 - i]);
    }
    long long total = 0;
    for (long long i = 0; i < n; i++)
        total = total + xs[i];
    return total % BM + ys[0] % 1000 + xs[0] % 1000;
}

long long bench_hashmap() {
    long long n = 500000, lookups = 1000000;
    std::unordered_map<int64_t, int64_t> d;
    d.reserve(2 * n);
    lcg_seed();
    for (long long i = 0; i < n; i++) {
        int64_t k = (int64_t)(lcg_next() % (uint64_t)n);
        d[k] = k * 3;
    }
    long long total = 0;
    for (long long i = 0; i < lookups; i++) {
        int64_t k = (int64_t)(lcg_next() % (uint64_t)n);
        auto it = d.find(k);
        if (it != d.end())
            total += it->second;
    }
    return total % BM + (long long)d.size();
}

long long bench_strbuild() {
    long long nwords = 2000000;
    std::vector<uint8_t> picks(nwords);
    lcg_seed();
    for (long long i = 0; i < nwords; i++)
        picks[i] = (uint8_t)(lcg_next() % 20);
    std::string text;
    text.reserve(nwords * 8);
    for (long long i = 0; i < nwords; i++) {
        text.append(WORDS[picks[i]]);
        text.push_back(' ');
    }
    text.pop_back();
    long long len = (long long)text.size();
    return len + (long long)text[0] + (long long)(unsigned char)text[len - 1];
}

struct BTNode {
    BTNode *l, *r;
};

static BTNode *bt_make(long long d) {
    if (d == 0) return nullptr;
    BTNode *node = new BTNode();
    node->l = bt_make(d - 1);
    node->r = bt_make(d - 1);
    return node;
}

static long long bt_check(const BTNode *t) {
    if (t == nullptr) return 1;
    return 1 + bt_check(t->l) + bt_check(t->r);
}

long long bench_bintree() {
    BTNode *t1 = bt_make(18);
    long long c1 = bt_check(t1);
    BTNode *t2 = bt_make(18);
    long long c2 = bt_check(t2);
    return c1 * 1000003 + c2;
}

long long bench_kvparse() {
    long long n = 500000;
    std::string text;
    text.reserve(n * 16 + 1);
    char tmp[32];
    for (long long i = 0; i < n; i++) {
        snprintf(tmp, sizeof(tmp), "k%lld=%010lld\n",
                 (long long)(100 + i % 50), (long long)(1000000000 + i));
        text.append(tmp);
    }
    long long i = 0, total = 0, lines = 0;
    long long m = (long long)text.size();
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
    return total % BM + lines;
}

static const char B64T[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

long long bench_base64() {
    std::vector<unsigned char> block(4096);
    lcg_seed();
    for (int i = 0; i < 4096; i++)
        block[i] = (unsigned char)(32 + lcg_next() % 96);
    size_t dlen = 4096 * 1536;
    std::vector<unsigned char> data(dlen);
    for (size_t off = 0; off < dlen; off += 4096)
        memcpy(data.data() + off, block.data(), 4096);
    size_t elen = 4 * ((dlen + 2) / 3);
    std::vector<unsigned char> enc(elen + 1), dec(dlen + 1);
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
        static signed char rev[256];
        static bool rev_init = false;
        if (!rev_init) {
            memset(rev, -1, sizeof(rev));
            for (int i = 0; i < 64; i++) rev[(unsigned char)B64T[i]] = (signed char)i;
            rev_init = true;
        }
        size_t ro = 0;
        for (size_t x = 0; x + 4 <= enclen; x += 4) {
            uint32_t v = ((uint32_t)rev[enc[x]] << 18) | ((uint32_t)rev[enc[x + 1]] << 12) |
                         ((uint32_t)rev[enc[x + 2]] << 6) | (uint32_t)rev[enc[x + 3]];
            dec[ro++] = (unsigned char)(v >> 16);
            if (enc[x + 2] != '=') dec[ro++] = (unsigned char)(v >> 8);
            if (enc[x + 3] != '=') dec[ro++] = (unsigned char)v;
        }
        if (ro == dlen && memcmp(dec.data(), data.data(), dlen) == 0)
            total += 1;
        total += (long long)enclen;
    }
    return total;
}

long long bench_gzip() {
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
    size_t dlen = boff * 11700;
    std::vector<char> data(dlen);
    for (size_t off = 0; off < dlen; off += boff)
        memcpy(data.data() + off, block, boff);
    uLongf cap = compressBound(dlen) + 64;
    std::vector<char> comp(cap);
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY);
    zs.next_in = (Bytef *)data.data();
    zs.avail_in = dlen;
    zs.next_out = (Bytef *)comp.data();
    zs.avail_out = cap;
    deflate(&zs, Z_FINISH);
    uLong glen = cap - zs.avail_out;
    deflateEnd(&zs);
    std::vector<char> back(dlen);
    z_stream zi;
    memset(&zi, 0, sizeof(zi));
    inflateInit2(&zi, 15 + 16);
    zi.next_in = (Bytef *)comp.data();
    zi.avail_in = glen;
    zi.next_out = (Bytef *)back.data();
    zi.avail_out = dlen;
    inflate(&zi, Z_FINISH);
    uLong backlen = dlen - zi.avail_out;
    inflateEnd(&zi);
    long long total = (long long)glen;
    if (backlen == dlen && memcmp(back.data(), data.data(), dlen) == 0)
        total += 1;
    return total;
}

static long long http_fetch_once() {
    static char rbuf[8192];
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(8975);
    sa.sin_addr.s_addr = htonl(0x7F000001u);
    if (connect(fd, (sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return 0;
    }
    const char *req = "GET /bench HTTP/1.0\r\nHost: localhost\r\n\r\n";
    size_t rl = strlen(req), sent = 0;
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

long long bench_httpget() {
    long long total = 0;
    for (int i = 0; i < 400; i++)
        total += http_fetch_once();
    return total + 88;
}

long long bench_httpparse() {
    long long n = 80000;
    std::string text;
    text.reserve((size_t)n * 160 + 16);
    char tmp[256];
    for (long long i = 0; i < n; i++) {
        int wl = snprintf(tmp, sizeof(tmp),
                          "GET /api/v1/item/%lld HTTP/1.1\r\n"
                          "Host: localhost\r\n"
                          "User-Agent: bench/1.0\r\n"
                          "Accept: */*\r\n"
                          "X-Request-Id: %lld\r\n"
                          "\r\n",
                          (long long)(1000000 + i % 900000),
                          (long long)(1000000000 + i));
        text.append(tmp, wl);
    }
    long long i = 0, paths_len = 0, names_len = 0, reqs = 0;
    long long m = (long long)text.size();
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
    long long cs = paths_len * 3 + names_len * 7 + reqs * 1000003;
    return cs % BM;
}

static std::counting_semaphore<> *semA, *semB;
static long long ctrA, ctrB;

static void ping_a() {
    for (int i = 0; i < 100000; i++) {
        semA->acquire();
        ctrA++;
        semB->release();
    }
}

static void ping_b() {
    for (int i = 0; i < 100000; i++) {
        semB->acquire();
        ctrB++;
        semA->release();
    }
}

long long bench_pingpong() {
    std::counting_semaphore<> a(1), b(0);
    semA = &a;
    semB = &b;
    ctrA = 0;
    ctrB = 0;
    std::thread t1(ping_a);
    std::thread t2(ping_b);
    t1.join();
    t2.join();
    return ctrA + ctrB;
}
