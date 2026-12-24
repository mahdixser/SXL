// speedtest (Rust) part 1: fib..sortuniq.
use crate::common::{safe_mod, Lcg, WORDS};

pub fn bench_fib() -> i64 {
    fn fibrec(n: i64) -> i64 {
        if n < 2 { return n; }
        fibrec(n - 1) + fibrec(n - 2)
    }
    fibrec(35)
}

pub fn bench_loop_lcg() -> i64 {
    let mut rng = Lcg::new();
    let mut total: u64 = 0;
    for _ in 0..30000000 {
        let s = rng.next();
        total += (s >> 33) & 127;
    }
    total as i64
}

fn sieve_count(n: i64) -> i64 {
    let mut marks = vec![0u8; (n + 1) as usize];
    let mut count: i64 = 0;
    let mut i: i64 = 2;
    while i <= n {
        if marks[i as usize] == 0 {
            count += 1;
            let mut j = i * i;
            while j <= n {
                marks[j as usize] = 1;
                j += i;
            }
        }
        i += 1;
    }
    count
}

pub fn bench_primes_sieve() -> i64 {
    sieve_count(4000000) + sieve_count(4000000)
}

fn is_prime(n: i64) -> bool {
    if n < 2 { return false; }
    if n % 2 == 0 { return n == 2; }
    if n % 3 == 0 { return n == 3; }
    let mut d: i64 = 5;
    while d * d <= n {
        if n % d == 0 { return false; }
        d += 2;
        if n % d == 0 { return false; }
        d += 4;
    }
    true
}

pub fn bench_primes_trial() -> i64 {
    let mut count: i64 = 0;
    for i in 0..250000 {
        if is_prime(i) { count += 1; }
    }
    count
}

pub fn bench_nbody() -> i64 {
    let m: [f64; 3] = [1.0, 2.0, 3.0];
    let mut px: [f64; 3] = [1.0, 2.0, 3.0];
    let mut py: [f64; 3] = [4.0, 5.0, 6.0];
    let mut pz: [f64; 3] = [7.0, 8.0, 9.0];
    let mut vx: [f64; 3] = [0.1, 0.2, 0.3];
    let mut vy: [f64; 3] = [0.4, 0.5, 0.6];
    let mut vz: [f64; 3] = [0.7, 0.8, 0.9];
    let dt = 0.01f64;
    for _s in 0..400000 {
        for a in 0..3usize {
            let mut b = a + 1;
            while b < 3 {
                let dx = px[b] - px[a];
                let dy = py[b] - py[a];
                let dz = pz[b] - pz[a];
                let d2 = dx * dx + dy * dy + dz * dz;
                let dist = d2.sqrt();
                let f = dt / (d2 * dist);
                let fa = f * m[b];
                let fb = f * m[a];
                vx[a] = vx[a] + dx * fa;
                vy[a] = vy[a] + dy * fa;
                vz[a] = vz[a] + dz * fa;
                vx[b] = vx[b] - dx * fb;
                vy[b] = vy[b] - dy * fb;
                vz[b] = vz[b] - dz * fb;
                b += 1;
            }
        }
        for a in 0..3usize {
            px[a] = px[a] + vx[a] * dt;
            py[a] = py[a] + vy[a] * dt;
            pz[a] = pz[a] + vz[a] * dt;
        }
    }
    let total = px[0] + px[1] + px[2] + py[0] + py[1] + py[2];
    safe_mod((total * 1000000.0) as i64)
}

pub fn bench_mandel() -> i64 {
    let (w, h, maxit) = (500i64, 400i64, 100i64);
    let mut total: i64 = 0;
    for py in 0..h {
        let y0 = py as f64 * 4.0 / h as f64 - 2.0;
        for px in 0..w {
            let x0 = px as f64 * 7.0 / w as f64 - 3.5;
            let mut x = 0.0f64;
            let mut y = 0.0f64;
            let mut it: i64 = 0;
            while it < maxit && x * x + y * y <= 4.0 {
                let xt = x * x - y * y + x0;
                y = 2.0 * x * y + y0;
                x = xt;
                it += 1;
            }
            total += it;
        }
    }
    total
}

pub fn bench_matmul() -> i64 {
    let n = 200i64;
    let mut a = vec![vec![0i64; n as usize]; n as usize];
    let mut b = vec![vec![0i64; n as usize]; n as usize];
    for i in 0..n {
        for j in 0..n {
            a[i as usize][j as usize] = (i * 7 + j * 13) % 1000 - 500;
            b[i as usize][j as usize] = (i * 11 + j * 3) % 1000 - 500;
        }
    }
    let mut c = vec![vec![0i64; n as usize]; n as usize];
    for i in 0..n {
        for j in 0..n {
            let mut s: i64 = 0;
            for k in 0..n {
                s = s + a[i as usize][k as usize] * b[k as usize][j as usize];
            }
            c[i as usize][j as usize] = s;
        }
    }
    let mut total: i64 = 0;
    for i in 0..n {
        for j in 0..n {
            total = total + c[i as usize][j as usize];
        }
    }
    safe_mod(total)
}

pub fn bench_dot_f64() -> i64 {
    let n = 1000000i64;
    let p = 50i64;
    let mut rng = Lcg::new();
    let mut xs = vec![0.0f64; n as usize];
    let mut ys = vec![0.0f64; n as usize];
    for i in 0..n as usize {
        xs[i] = (rng.next() % 2000000) as f64 / 1000.0 - 1000.0;
        ys[i] = (rng.next() % 2000000) as f64 / 1000.0 - 1000.0;
    }
    let mut acc = 0.0f64;
    for _pp in 0..p {
        let mut dot = 0.0f64;
        for i in 0..n as usize {
            dot = dot + xs[i] * ys[i];
        }
        acc = acc + dot;
    }
    safe_mod((acc * 1000.0) as i64)
}

pub fn bench_trig() -> i64 {
    let n = 4000000i64;
    let mut acc = 0.0f64;
    for i in 0..n {
        let x = (i % 8192) as f64 * 0.001;
        acc = acc + x.sin() + x.cos() + (x + 1.0).sqrt();
    }
    safe_mod((acc * 1000.0) as i64)
}

fn crc_table_init() -> [u32; 256] {
    let mut table = [0u32; 256];
    for (i, t) in table.iter_mut().enumerate() {
        let mut c = i as u32;
        for _ in 0..8 {
            c = if c & 1 != 0 { 0xEDB88320u32 ^ (c >> 1) } else { c >> 1 };
        }
        *t = c;
    }
    table
}

fn crc32_buf(table: &[u32; 256], buf: &[u8]) -> u32 {
    let mut crc: u32 = 0xFFFFFFFF;
    for &b in buf {
        crc = table[((crc ^ b as u32) & 0xFF) as usize] ^ (crc >> 8);
    }
    crc ^ 0xFFFFFFFF
}

fn lcg_block4096() -> [u8; 4096] {
    let mut out = [0u8; 4096];
    let mut rng = Lcg::new();
    for i in 0..4096 {
        out[i] = (rng.next() % 256) as u8;
    }
    out
}

pub fn bench_crc32() -> i64 {
    let table = crc_table_init();
    let block = lcg_block4096();
    let n = 4096usize * 8192;
    let mut data = vec![0u8; n];
    let mut off = 0;
    while off < n {
        data[off..off + 4096].copy_from_slice(&block);
        off += 4096;
    }
    crc32_buf(&table, &data) as i64
}

const K256: [u32; 64] = [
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
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
];

fn ror32(x: u32, r: u32) -> u32 {
    x.rotate_right(r)
}

fn sha256(msg: &[u8]) -> [u8; 32] {
    let mut h: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    ];
    let len = msg.len();
    let total = ((len + 9 + 63) / 64) * 64;
    let mut buf = vec![0u8; total];
    buf[..len].copy_from_slice(msg);
    buf[len] = 0x80;
    let bits = (len as u64) * 8;
    for i in 0..8 {
        buf[total - 1 - i] = (bits >> (8 * i)) as u8;
    }
    let mut off = 0;
    while off < total {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = ((buf[off + 4 * i] as u32) << 24)
                | ((buf[off + 4 * i + 1] as u32) << 16)
                | ((buf[off + 4 * i + 2] as u32) << 8)
                | (buf[off + 4 * i + 3] as u32);
        }
        for i in 16..64 {
            let s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            let s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16]
                .wrapping_add(s0)
                .wrapping_add(w[i - 7])
                .wrapping_add(s1);
        }
        let (mut a, mut b, mut c, mut d) = (h[0], h[1], h[2], h[3]);
        let (mut e, mut f, mut g, mut hh) = (h[4], h[5], h[6], h[7]);
        for i in 0..64 {
            let s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
            let ch = (e & f) ^ (!e & g);
            let t1 = hh
                .wrapping_add(s1)
                .wrapping_add(ch)
                .wrapping_add(K256[i])
                .wrapping_add(w[i]);
            let s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g; g = f; f = e; e = d.wrapping_add(t1);
            d = c; c = b; b = a; a = t1.wrapping_add(t2);
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
        h[5] = h[5].wrapping_add(f);
        h[6] = h[6].wrapping_add(g);
        h[7] = h[7].wrapping_add(hh);
        off += 64;
    }
    let mut out = [0u8; 32];
    for i in 0..8 {
        out[4 * i] = (h[i] >> 24) as u8;
        out[4 * i + 1] = (h[i] >> 16) as u8;
        out[4 * i + 2] = (h[i] >> 8) as u8;
        out[4 * i + 3] = h[i] as u8;
    }
    out
}

fn sha_hex32(dg: &[u8; 32]) -> String {
    const HEXD: &[u8] = b"0123456789abcdef";
    let mut out = String::with_capacity(64);
    for i in 0..32 {
        out.push(HEXD[(dg[i] >> 4) as usize] as char);
        out.push(HEXD[(dg[i] & 15) as usize] as char);
    }
    out
}

fn hex_head_val(h: &str) -> i64 {
    let mut v: i64 = 0;
    for c in h[0..8].chars() {
        let o = c as i64;
        if o >= 48 && o <= 57 { v = v * 16 + (o - 48); }
        else if o >= 97 && o <= 102 { v = v * 16 + (o - 87); }
        else { v = v * 16 + (o - 55); }
    }
    v
}

pub fn bench_sha256() -> i64 {
    let block = lcg_block4096();
    let dlen = 4096usize * 2048;
    let mut input = vec![0u8; dlen + 64];
    let mut off = 0;
    while off < dlen {
        input[off..off + 4096].copy_from_slice(&block);
        off += 4096;
    }
    let mut hex = String::from("seed");
    for _p in 0..3 {
        let hlen = hex.len();
        input[dlen..dlen + hlen].copy_from_slice(hex.as_bytes());
        let dg = sha256(&input[..dlen + hlen]);
        hex = sha_hex32(&dg);
    }
    hex_head_val(&hex)
}

pub fn bench_wordcount() -> i64 {
    let nwords = 2500000usize;
    let mut rng = Lcg::new();
    let mut text = String::with_capacity(nwords * 8);
    for _i in 0..nwords {
        text.push_str(WORDS[(rng.next() % 20) as usize]);
        text.push(' ');
    }
    text.pop();
    let mut n_tokens: i64 = 0;
    let mut n_chars: i64 = 0;
    let mut longest: i64 = 0;
    let mut cur: i64 = 0;
    let m = text.len() as i64;
    let bytes = text.as_bytes();
    for i in 0..m as usize {
        let ch = bytes[i] as char;
        if ch == ' ' {
            if cur > 0 {
                n_tokens += 1;
                n_chars += cur;
                if cur > longest { longest = cur; }
                cur = 0;
            }
        } else {
            cur += 1;
        }
    }
    if cur > 0 {
        n_tokens += 1;
        n_chars += cur;
        if cur > longest { longest = cur; }
    }
    n_tokens * 1000003 + n_chars + longest
}

pub fn bench_charfreq() -> i64 {
    let mut block = [0u8; 4096];
    let mut rng = Lcg::new();
    for i in 0..4096 {
        block[i] = (32 + (rng.next() % 96) as usize) as u8;
    }
    let n = 4096usize * 5120;
    let mut text = vec![0u8; n];
    let mut off = 0;
    while off < n {
        text[off..off + 4096].copy_from_slice(&block);
        off += 4096;
    }
    let mut bins = [0i64; 128];
    for &b in &text {
        bins[b as usize] += 1;
    }
    let mut total: i64 = 0;
    for i in 0..128usize {
        total += bins[i] * (i as i64 * i as i64 + 3);
    }
    total
}

pub fn bench_digitsum() -> i64 {
    let n = 2000000i64;
    let mut total: i64 = 0;
    for i in 1..=n {
        let mut m = i;
        while m > 0 {
            total += m % 10;
            m /= 10;
        }
    }
    total
}

pub fn bench_popcount() -> i64 {
    let mut rng = Lcg::new();
    let mut total: i64 = 0;
    for _i in 0..5000000 {
        let mut v = rng.next();
        v = v.wrapping_sub((v >> 1) & 6148914691236517205);
        v = (v & 3689348814741910323).wrapping_add((v >> 2) & 3689348814741910323);
        v = v.wrapping_add(v >> 4) & 1085102592524099072;
        let mut c: i64 = (v & 255) as i64
            + ((v >> 8) & 255) as i64
            + ((v >> 16) & 255) as i64
            + ((v >> 24) & 255) as i64;
        c += ((v >> 32) & 255) as i64
            + ((v >> 40) & 255) as i64
            + ((v >> 48) & 255) as i64
            + ((v >> 56) & 255) as i64;
        total += c;
    }
    total
}

pub fn bench_sortuniq() -> i64 {
    let n = 200000usize;
    let mut rng = Lcg::new();
    let mut xs = vec![0i64; n];
    for i in 0..n {
        xs[i] = (rng.next() % 1000000000) as i64;
    }
    xs.sort_unstable();
    let mut distinct: i64 = 1;
    for i in 1..n {
        if xs[i] != xs[i - 1] { distinct += 1; }
    }
    distinct + xs[0] % 1000 + xs[n - 1] % 1000
}
