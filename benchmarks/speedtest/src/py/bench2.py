# speedtest (CPython) part 2: stats..pingpong.
import math
import json
import base64
import zlib
import asyncio
import http.client

BM = 1000000007
SEED = 88172645463325252
A = 6364136223846793005
C = 1442695040888963407
MASK = 9223372036854775807

_state = SEED

def lcg_seed():
    global _state
    _state = SEED

def lcg_next():
    global _state
    _state = (_state * A + C) & MASK
    return _state

def safe_mod(v):
    return ((v % BM) + BM) % BM


def bench_stats():
    n = 5000000
    lcg_seed()
    xs = []
    for i in range(0, n):
        xs.append(lcg_next() % 2000000 / 1000.0 - 1000.0)
    s = 0.0
    for i in range(0, n):
        s = s + xs[i]
    mean = s / n
    v = 0.0
    mn = xs[0]
    mx = xs[0]
    for i in range(0, n):
        x = xs[i]
        d = x - mean
        v = v + d * d
        if x < mn:
            mn = x
        if x > mx:
            mx = x
    var = v / n
    a = safe_mod(int(mean * 1000000.0))
    b = safe_mod(int(var * 1000000.0))
    return a ^ b

def bench_linreg():
    n = 4000000
    lcg_seed()
    sx = 0.0
    sy = 0.0
    sxx = 0.0
    sxy = 0.0
    for i in range(0, n):
        x = i % 100000 * 0.001
        y = 2.0 * x + (lcg_next() % 2000 / 1000.0 - 1.0)
        sx = sx + x
        sy = sy + y
        sxx = sxx + x * x
        sxy = sxy + x * y
    fn = float(n)
    slope = (fn * sxy - sx * sy) / (fn * sxx - sx * sx)
    intercept = (sy - slope * sx) / fn
    a = safe_mod(int(slope * 1000000000.0))
    b = safe_mod(int(intercept * 1000000.0))
    return a ^ b

def bench_histogram():
    bins = [0] * 64
    lcg_seed()
    for i in range(0, 6000000):
        v = lcg_next() % 1000000
        b = v % 64
        bins[b] = bins[b] + 1
    total = 0
    for i in range(0, 64):
        total = total + bins[i] * (i * i + 3)
    return total

def bench_kmeans():
    pts = 20000
    k = 8
    iters = 10
    lcg_seed()
    px = []
    py = []
    for i in range(0, pts):
        px.append(lcg_next() % 100000 / 100.0 - 500.0)
        py.append(lcg_next() % 100000 / 100.0 - 500.0)
    cx = []
    cy = []
    for j in range(0, k):
        cx.append(px[j * 10])
        cy.append(py[j * 10])
    for it in range(0, iters):
        sx = [0.0] * k
        sy = [0.0] * k
        sn = [0] * k
        for i in range(0, pts):
            xi = px[i]
            yi = py[i]
            best = 0
            bd = (xi - cx[0]) * (xi - cx[0]) + (yi - cy[0]) * (yi - cy[0])
            for j in range(1, k):
                dx = xi - cx[j]
                dy = yi - cy[j]
                d = dx * dx + dy * dy
                if d < bd:
                    bd = d
                    best = j
            sx[best] = sx[best] + xi
            sy[best] = sy[best] + yi
            sn[best] = sn[best] + 1
        for j in range(0, k):
            if sn[j] > 0:
                cx[j] = sx[j] / sn[j]
                cy[j] = sy[j] / sn[j]
    tx = 0.0
    ty = 0.0
    for j in range(0, k):
        tx = tx + cx[j]
        ty = ty + cy[j]
    a = safe_mod(int(tx * 1000000.0))
    b = safe_mod(int(ty * 1000000.0))
    return a ^ b

def bench_fft():
    n = 262144
    re = []
    im = []
    for i in range(0, n):
        re.append((i % 1024 + 1) / 1024.0)
        im.append(0.0)
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while (j & bit) != 0:
            j = j ^ bit
            bit = bit >> 1
        j = j ^ bit
        if i < j:
            tr = re[i]
            re[i] = re[j]
            re[j] = tr
            ti = im[i]
            im[i] = im[j]
            im[j] = ti
    ln = 2
    while ln <= n:
        ang = -2.0 * 3.141592653589793 / ln
        wlr = math.cos(ang)
        wli = math.sin(ang)
        half = ln >> 1
        i = 0
        while i < n:
            wr = 1.0
            wi = 0.0
            for jj in range(0, half):
                k2 = i + jj + half
                ur = re[i + jj]
                ui = im[i + jj]
                vr = re[k2] * wr - im[k2] * wi
                vi = re[k2] * wi + im[k2] * wr
                re[i + jj] = ur + vr
                im[i + jj] = ui + vi
                re[k2] = ur - vr
                im[k2] = ui - vi
                nwr = wr * wlr - wi * wli
                wi = wr * wli + wi * wlr
                wr = nwr
            i = i + ln
        ln = ln << 1
    sr = 0.0
    si = 0.0
    for i in range(0, n):
        sr = sr + re[i]
        si = si + im[i]
    a = safe_mod(int(sr * 1000000.0))
    b = safe_mod(int(si * 1000000.0))
    return a ^ b

def bench_blur():
    w = 600
    h = 600
    lcg_seed()
    src = []
    for i in range(0, w * h):
        src.append(lcg_next() % 2000000 / 1000.0 - 1000.0)
    dst = [0.0] * (w * h)
    for i in range(1, h - 1):
        for j in range(1, w - 1):
            idx = i * w + j
            s = src[idx - w - 1] + src[idx - w] + src[idx - w + 1]
            s = s + src[idx - 1] + src[idx] + src[idx + 1]
            s = s + src[idx + w - 1] + src[idx + w] + src[idx + w + 1]
            dst[idx] = s / 9.0
    total = 0.0
    for i in range(0, w * h):
        total = total + dst[i]
    return safe_mod(int(total * 1000000.0))

def bench_movavg():
    n = 3000000
    w = 16
    lcg_seed()
    xs = []
    for i in range(0, n):
        xs.append(lcg_next() % 2000000 / 1000.0 - 1000.0)
    acc = 0.0
    fw = float(w)
    for i in range(w, n):
        s = 0.0
        for kk in range(i - w, i):
            s = s + xs[kk]
        acc = acc + s / fw
    return safe_mod(int(acc * 1000.0))

def bench_arrayops():
    n = 2000000
    lcg_seed()
    xs = []
    for i in range(0, n):
        xs.append(lcg_next() % 1000000)
    ys = []
    for i in range(0, n):
        ys.append(xs[i])
    half = n // 2
    for i in range(0, half):
        t = xs[i]
        xs[i] = xs[n - 1 - i]
        xs[n - 1 - i] = t
    total = 0
    for i in range(0, n):
        total = total + xs[i]
    return total % BM + ys[0] % 1000 + xs[0] % 1000

def bench_hashmap():
    n = 500000
    lookups = 1000000
    d = {}
    lcg_seed()
    for i in range(0, n):
        k = lcg_next() % n
        d[k] = k * 3
    total = 0
    for i in range(0, lookups):
        k = lcg_next() % n
        if k in d:
            total = total + d[k]
    return total % BM + len(d)

WORDS = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta",
         "theta", "iota", "kappa", "lambda", "mu", "nu", "xi",
         "omicron", "pi", "rho", "sigma", "tau", "upsilon"]

def bench_strbuild():
    nwords = 2000000
    lcg_seed()
    parts = []
    for i in range(0, nwords):
        parts.append(WORDS[lcg_next() % 20])
    text = " ".join(parts)
    return len(text) + ord(text[0]) + ord(text[len(text) - 1])

def bench_bintree():
    def make(d):
        if d == 0:
            return 0
        left = make(d - 1)
        right = make(d - 1)
        return [left, right]
    def check(t):
        if t == 0:
            return 1
        return 1 + check(t[0]) + check(t[1])
    t1 = make(18)
    c1 = check(t1)
    t2 = make(18)
    c2 = check(t2)
    return c1 * 1000003 + c2

def bench_kvparse():
    n = 500000
    parts = []
    for i in range(0, n):
        parts.append("k" + str(100 + i % 50) + "=" + str(1000000000 + i) + "\n")
    text = "".join(parts)
    m = len(text)
    i = 0
    total = 0
    lines = 0
    while i < m:
        while text[i] != "=":
            i = i + 1
        i = i + 1
        v = 0
        while text[i] != "\n":
            v = v * 10 + (ord(text[i]) - 48)
            i = i + 1
        i = i + 1
        total = total + v
        lines = lines + 1
    return total % BM + lines

def bench_base64():
    lcg_seed()
    parts = []
    for i in range(0, 4096):
        parts.append(chr(32 + lcg_next() % 96))
    block = "".join(parts)
    data = (block * 1536).encode("latin-1")
    total = 0
    for p in range(0, 2):
        enc = base64.b64encode(data)
        dec = base64.b64decode(enc)
        if dec == data:
            total = total + 1
        total = total + len(enc)
    return total

def bench_gzip():
    words = ["the", "quick", "brown", "fox", "jumps", "over", "lazy", "dog",
             "sxl", "bench", "press", "flow", "data", "text", "fast", "core"]
    lcg_seed()
    para = []
    for i in range(0, 150):
        para.append(words[lcg_next() % 16])
    block = " ".join(para) + "\n"
    data = (block * 11700).encode("latin-1")
    g = zlib.compress(data, 6)
    back = zlib.decompress(g)
    total = len(g)
    if back == data:
        total = total + 1
    return total

def bench_jsonparse():
    rec = 20000
    parts = []
    for i in range(0, rec):
        vs = []
        for j in range(0, 8):
            vs.append(str((i * 7 + j * 11) % 1000))
        row = ",".join(vs)
        flag = "true"
        if i % 2 == 1:
            flag = "false"
        parts.append('{"id":' + str(i) + ',"w":' + str((i * 7) % 10000)
                     + ',"vals":[' + row + '],"ok":' + flag + '}')
    doc = "[" + ",".join(parts) + "]"
    v = json.loads(doc)
    total = 0
    for i in range(0, rec):
        r = v[i]
        total = total + r["id"] + r["w"]
        vals = r["vals"]
        for j in range(0, 8):
            total = total + vals[j]
    return total % BM

def bench_httpget():
    total = 0
    for i in range(0, 400):
        c = http.client.HTTPConnection("127.0.0.1", 8975)
        c.request("GET", "/bench")
        r = c.getresponse()
        body = r.read()
        c.close()
        total = total + len(body)
    return total + 88

def bench_httpparse():
    n = 80000
    parts = []
    for i in range(0, n):
        parts.append("GET /api/v1/item/" + str(1000000 + i % 900000)
                     + " HTTP/1.1\r\n"
                     + "Host: localhost\r\n"
                     + "User-Agent: bench/1.0\r\n"
                     + "Accept: */*\r\n"
                     + "X-Request-Id: " + str(1000000000 + i) + "\r\n"
                     + "\r\n")
    text = "".join(parts)
    m = len(text)
    i = 0
    paths_len = 0
    names_len = 0
    reqs = 0
    while i < m:
        while text[i] != " ":
            i = i + 1
        i = i + 1
        pl = 0
        while text[i] != " ":
            pl = pl + 1
            i = i + 1
        i = i + 1
        paths_len = paths_len + pl
        reqs = reqs + 1
        while text[i] != "\n":
            i = i + 1
        i = i + 1
        while text[i] != "\r":
            nl = 0
            while text[i] != ":":
                nl = nl + 1
                i = i + 1
            i = i + 1
            names_len = names_len + nl
            while text[i] != "\n":
                i = i + 1
            i = i + 1
        i = i + 2
    cs = paths_len * 3 + names_len * 7 + reqs * 1000003
    return cs % BM

async def _pp_work(n):
    c = 0
    for i in range(0, n):
        await asyncio.sleep(0)
        c = c + 1
    return c

def bench_pingpong():
    async def main_coro():
        r = await asyncio.gather(_pp_work(100000), _pp_work(100000))
        return r[0] + r[1]
    return asyncio.run(main_coro())


BENCHES2 = {
    "stats": bench_stats,
    "linreg": bench_linreg,
    "histogram": bench_histogram,
    "kmeans": bench_kmeans,
    "fft": bench_fft,
    "blur": bench_blur,
    "movavg": bench_movavg,
    "arrayops": bench_arrayops,
    "hashmap": bench_hashmap,
    "strbuild": bench_strbuild,
    "bintree": bench_bintree,
    "kvparse": bench_kvparse,
    "base64": bench_base64,
    "gzip": bench_gzip,
    "jsonparse": bench_jsonparse,
    "httpget": bench_httpget,
    "httpparse": bench_httpparse,
    "pingpong": bench_pingpong,
}
