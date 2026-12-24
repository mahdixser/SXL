# speedtest (CPython) part 1: fib..sortuniq + dispatch.
import math
import sys
import zlib

BM = 1000000007
SEED = 88172645463325252
A = 6364136223846793005
C = 1442695040888963407
MASK = 9223372036854775807

WORDS = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta",
         "theta", "iota", "kappa", "lambda", "mu", "nu", "xi",
         "omicron", "pi", "rho", "sigma", "tau", "upsilon"]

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


def bench_fib():
    def fibrec(n):
        if n < 2:
            return n
        return fibrec(n - 1) + fibrec(n - 2)
    return fibrec(35)

def bench_loop_lcg():
    lcg_seed()
    total = 0
    for i in range(0, 30000000):
        s = lcg_next()
        total = total + ((s >> 33) & 127)
    return total

def bench_primes_sieve():
    def sieve_count(n):
        marks = [0] * (n + 1)
        count = 0
        i = 2
        while i <= n:
            if marks[i] == 0:
                count = count + 1
                j = i * i
                while j <= n:
                    marks[j] = 1
                    j = j + i
            i = i + 1
        return count
    return sieve_count(4000000) + sieve_count(4000000)

def bench_primes_trial():
    def is_prime(n):
        if n < 2:
            return False
        if n % 2 == 0:
            return n == 2
        if n % 3 == 0:
            return n == 3
        d = 5
        while d * d <= n:
            if n % d == 0:
                return False
            d = d + 2
            if n % d == 0:
                return False
            d = d + 4
        return True
    count = 0
    for i in range(0, 250000):
        if is_prime(i):
            count = count + 1
    return count

def bench_nbody():
    m = [1.0, 2.0, 3.0]
    px = [1.0, 2.0, 3.0]
    py = [4.0, 5.0, 6.0]
    pz = [7.0, 8.0, 9.0]
    vx = [0.1, 0.2, 0.3]
    vy = [0.4, 0.5, 0.6]
    vz = [0.7, 0.8, 0.9]
    dt = 0.01
    for s in range(0, 400000):
        for a in range(0, 3):
            b = a + 1
            while b < 3:
                dx = px[b] - px[a]
                dy = py[b] - py[a]
                dz = pz[b] - pz[a]
                d2 = dx * dx + dy * dy + dz * dz
                dist = math.sqrt(d2)
                f = dt / (d2 * dist)
                fa = f * m[b]
                fb = f * m[a]
                vx[a] = vx[a] + dx * fa
                vy[a] = vy[a] + dy * fa
                vz[a] = vz[a] + dz * fa
                vx[b] = vx[b] - dx * fb
                vy[b] = vy[b] - dy * fb
                vz[b] = vz[b] - dz * fb
                b = b + 1
        for a in range(0, 3):
            px[a] = px[a] + vx[a] * dt
            py[a] = py[a] + vy[a] * dt
            pz[a] = pz[a] + vz[a] * dt
    total = px[0] + px[1] + px[2] + py[0] + py[1] + py[2]
    return safe_mod(int(total * 1000000.0))

def bench_mandel():
    w = 500
    h = 400
    maxit = 100
    total = 0
    for py in range(0, h):
        y0 = py * 4.0 / h - 2.0
        for px in range(0, w):
            x0 = px * 7.0 / w - 3.5
            x = 0.0
            y = 0.0
            it = 0
            while it < maxit and x * x + y * y <= 4.0:
                xt = x * x - y * y + x0
                y = 2.0 * x * y + y0
                x = xt
                it = it + 1
            total = total + it
    return total

def bench_matmul():
    n = 200
    a = []
    b = []
    for i in range(0, n):
        ra = []
        rb = []
        for j in range(0, n):
            ra.append((i * 7 + j * 13) % 1000 - 500)
            rb.append((i * 11 + j * 3) % 1000 - 500)
        a.append(ra)
        b.append(rb)
    c = []
    for i in range(0, n):
        ai = a[i]
        rc = []
        for j in range(0, n):
            s = 0
            for k in range(0, n):
                bk = b[k]
                s = s + ai[k] * bk[j]
            rc.append(s)
        c.append(rc)
    total = 0
    for i in range(0, n):
        ci = c[i]
        for j in range(0, n):
            total = total + ci[j]
    return safe_mod(total)

def bench_dot_f64():
    n = 1000000
    p = 50
    lcg_seed()
    xs = []
    ys = []
    for i in range(0, n):
        xs.append(lcg_next() % 2000000 / 1000.0 - 1000.0)
        ys.append(lcg_next() % 2000000 / 1000.0 - 1000.0)
    acc = 0.0
    for pp in range(0, p):
        dot = 0.0
        for i in range(0, n):
            dot = dot + xs[i] * ys[i]
        acc = acc + dot
    return safe_mod(int(acc * 1000.0))

def bench_trig():
    n = 4000000
    acc = 0.0
    for i in range(0, n):
        x = i % 8192 * 0.001
        acc = acc + math.sin(x) + math.cos(x) + math.sqrt(x + 1.0)
    return safe_mod(int(acc * 1000.0))

_crc_table = []

def crc_table_init():
    global _crc_table
    _crc_table = []
    for i in range(0, 256):
        c = i
        for k in range(0, 8):
            c = (0xEDB88320 ^ (c >> 1)) if (c & 1) else (c >> 1)
        _crc_table.append(c)

def crc32_buf(buf):
    crc = 0xFFFFFFFF
    for b in buf:
        crc = _crc_table[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return crc ^ 0xFFFFFFFF

def lcg_block4096():
    lcg_seed()
    out = []
    for i in range(0, 4096):
        out.append(lcg_next() % 256)
    return out

def bench_crc32():
    crc_table_init()
    block = lcg_block4096()
    data = block * 8192
    return crc32_buf(data)

# NOTE: Python's real CRC32 route uses stdlib zlib (platform-tuned C):
def bench_crc32_stdlib():
    block = lcg_block4096()
    data = bytes(block) * 8192
    return zlib.crc32(data)

_K256 = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2]

def _ror32(x, r):
    return ((x >> r) | (x << (32 - r))) & 0xFFFFFFFF

def _sha256(msg):
    h = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19]
    ln = len(msg)
    total = ((ln + 9 + 63) // 64) * 64
    buf = bytearray(total)
    buf[0:ln] = msg
    buf[ln] = 0x80
    bits = ln * 8
    for i in range(0, 8):
        buf[total - 1 - i] = (bits >> (8 * i)) & 255
    M32 = 0xFFFFFFFF
    for off in range(0, total, 64):
        w = [0] * 64
        for i in range(0, 16):
            j = off + 4 * i
            w[i] = (buf[j] << 24) | (buf[j + 1] << 16) | (buf[j + 2] << 8) | buf[j + 3]
        for i in range(16, 64):
            s0 = _ror32(w[i - 15], 7) ^ _ror32(w[i - 15], 18) ^ (w[i - 15] >> 3)
            s1 = _ror32(w[i - 2], 17) ^ _ror32(w[i - 2], 19) ^ (w[i - 2] >> 10)
            w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & M32
        a, b, c, d = h[0], h[1], h[2], h[3]
        e, f, g, hh = h[4], h[5], h[6], h[7]
        for i in range(0, 64):
            S1 = _ror32(e, 6) ^ _ror32(e, 11) ^ _ror32(e, 25)
            ch = (e & f) ^ (~e & g)
            t1 = (hh + S1 + ch + _K256[i] + w[i]) & M32
            S0 = _ror32(a, 2) ^ _ror32(a, 13) ^ _ror32(a, 22)
            maj = (a & b) ^ (a & c) ^ (b & c)
            t2 = (S0 + maj) & M32
            hh = g
            g = f
            f = e
            e = (d + t1) & M32
            d = c
            c = b
            b = a
            a = (t1 + t2) & M32
        h[0] = (h[0] + a) & M32
        h[1] = (h[1] + b) & M32
        h[2] = (h[2] + c) & M32
        h[3] = (h[3] + d) & M32
        h[4] = (h[4] + e) & M32
        h[5] = (h[5] + f) & M32
        h[6] = (h[6] + g) & M32
        h[7] = (h[7] + hh) & M32
    out = bytearray(32)
    for i in range(0, 8):
        out[4 * i] = (h[i] >> 24) & 255
        out[4 * i + 1] = (h[i] >> 16) & 255
        out[4 * i + 2] = (h[i] >> 8) & 255
        out[4 * i + 3] = h[i] & 255
    return bytes(out)

def _sha_hex32(dg):
    return dg.hex()

def _hex_head_val(h):
    v = 0
    for i in range(0, 8):
        o = ord(h[i])
        if o >= 48 and o <= 57:
            v = v * 16 + (o - 48)
        elif o >= 97 and o <= 102:
            v = v * 16 + (o - 87)
        else:
            v = v * 16 + (o - 55)
    return v

def bench_sha256():
    block = lcg_block4096()
    data = block * 2048
    h = "seed"
    for p in range(0, 3):
        h = _sha_hex32(_sha256(data + h.encode("latin-1")))
    return _hex_head_val(h)

def bench_wordcount():
    nwords = 2500000
    lcg_seed()
    parts = []
    for i in range(0, nwords):
        parts.append(WORDS[lcg_next() % 20])
    text = " ".join(parts)
    n_tokens = 0
    n_chars = 0
    longest = 0
    cur = 0
    m = len(text)
    for i in range(0, m):
        ch = text[i]
        if ch == " ":
            if cur > 0:
                n_tokens = n_tokens + 1
                n_chars = n_chars + cur
                if cur > longest:
                    longest = cur
                cur = 0
        else:
            cur = cur + 1
    if cur > 0:
        n_tokens = n_tokens + 1
        n_chars = n_chars + cur
        if cur > longest:
            longest = cur
    return n_tokens * 1000003 + n_chars + longest

def bench_charfreq():
    lcg_seed()
    parts = []
    for i in range(0, 4096):
        parts.append(chr(32 + lcg_next() % 96))
    block = "".join(parts)
    text = block * 5120
    bins = [0] * 128
    m = len(text)
    for i in range(0, m):
        c = ord(text[i])
        bins[c] = bins[c] + 1
    total = 0
    for i in range(0, 128):
        total = total + bins[i] * (i * i + 3)
    return total

def bench_digitsum():
    n = 2000000
    total = 0
    for i in range(1, n + 1):
        m = i
        while m > 0:
            total = total + m % 10
            m = m // 10
    return total

def bench_popcount():
    lcg_seed()
    total = 0
    for i in range(0, 5000000):
        v = lcg_next()
        v = v - ((v >> 1) & 6148914691236517205)
        v = (v & 3689348814741910323) + ((v >> 2) & 3689348814741910323)
        v = (v + (v >> 4)) & 1085102592524099072
        c = (v & 255) + ((v >> 8) & 255) + ((v >> 16) & 255) + ((v >> 24) & 255)
        c = c + ((v >> 32) & 255) + ((v >> 40) & 255) + ((v >> 48) & 255) + ((v >> 56) & 255)
        total = total + c
    return total

def bench_sortuniq():
    n = 200000
    lcg_seed()
    xs = []
    for i in range(0, n):
        xs.append(lcg_next() % 1000000000)
    sxs = sorted(xs)
    distinct = 1
    for i in range(1, n):
        if sxs[i] != sxs[i - 1]:
            distinct = distinct + 1
    return distinct + sxs[0] % 1000 + sxs[n - 1] % 1000


BENCHES = {
    "fib": bench_fib,
    "loop_lcg": bench_loop_lcg,
    "primes_sieve": bench_primes_sieve,
    "primes_trial": bench_primes_trial,
    "nbody": bench_nbody,
    "mandel": bench_mandel,
    "matmul": bench_matmul,
    "dot_f64": bench_dot_f64,
    "trig": bench_trig,
    "crc32": bench_crc32_stdlib,
    "sha256": bench_sha256,
    "wordcount": bench_wordcount,
    "charfreq": bench_charfreq,
    "digitsum": bench_digitsum,
    "popcount": bench_popcount,
    "sortuniq": bench_sortuniq,
}

def main():
    import bench2
    BENCHES.update(bench2.BENCHES2)
    if len(sys.argv) < 2:
        print("usage: bench.py <name>", file=sys.stderr)
        sys.exit(2)
    name = sys.argv[1]
    if name not in BENCHES:
        print("unknown bench: " + name, file=sys.stderr)
        sys.exit(2)
    print("CHECKSUM " + str(BENCHES[name]()))

if __name__ == "__main__":
    main()
