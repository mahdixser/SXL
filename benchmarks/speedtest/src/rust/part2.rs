// speedtest (Rust) part 2: stats..pingpong.
use crate::common::{safe_mod, Lcg, WORDS, BM};
use std::collections::HashMap;
use std::sync::{Arc, Condvar, Mutex};
use std::net::TcpStream;
use std::io::{Read, Write};

pub fn bench_stats() -> i64 {
    let n = 5000000i64;
    let mut rng = Lcg::new();
    let mut xs = vec![0.0f64; n as usize];
    for i in 0..n as usize {
        xs[i] = (rng.next() % 2000000) as f64 / 1000.0 - 1000.0;
    }
    let mut s = 0.0f64;
    for i in 0..n as usize {
        s = s + xs[i];
    }
    let mean = s / n as f64;
    let mut v = 0.0f64;
    let mut mn = xs[0];
    let mut mx = xs[0];
    for i in 0..n as usize {
        let x = xs[i];
        let d = x - mean;
        v = v + d * d;
        if x < mn { mn = x; }
        if x > mx { mx = x; }
    }
    let var = v / n as f64;
    let a = safe_mod((mean * 1000000.0) as i64);
    let b = safe_mod((var * 1000000.0) as i64);
    a ^ b
}

pub fn bench_linreg() -> i64 {
    let n = 4000000i64;
    let mut rng = Lcg::new();
    let (mut sx, mut sy, mut sxx, mut sxy) = (0.0f64, 0.0f64, 0.0f64, 0.0f64);
    for i in 0..n {
        let x = (i % 100000) as f64 * 0.001;
        let y = 2.0 * x + ((rng.next() % 2000) as f64 / 1000.0 - 1.0);
        sx = sx + x;
        sy = sy + y;
        sxx = sxx + x * x;
        sxy = sxy + x * y;
    }
    let fn_ = n as f64;
    let slope = (fn_ * sxy - sx * sy) / (fn_ * sxx - sx * sx);
    let intercept = (sy - slope * sx) / fn_;
    let a = safe_mod((slope * 1000000000.0) as i64);
    let b = safe_mod((intercept * 1000000.0) as i64);
    a ^ b
}

pub fn bench_histogram() -> i64 {
    let mut bins = [0i64; 64];
    let mut rng = Lcg::new();
    for _i in 0..6000000 {
        let v = (rng.next() % 1000000) as i64;
        bins[(v % 64) as usize] += 1;
    }
    let mut total: i64 = 0;
    for i in 0..64usize {
        total += bins[i] * (i as i64 * i as i64 + 3);
    }
    total
}

pub fn bench_kmeans() -> i64 {
    let (pts, k, iters) = (20000i64, 8i64, 10i64);
    let mut rng = Lcg::new();
    let mut px = vec![0.0f64; pts as usize];
    let mut py = vec![0.0f64; pts as usize];
    for i in 0..pts as usize {
        px[i] = (rng.next() % 100000) as f64 / 100.0 - 500.0;
        py[i] = (rng.next() % 100000) as f64 / 100.0 - 500.0;
    }
    let mut cx = [0.0f64; 8];
    let mut cy = [0.0f64; 8];
    for j in 0..k as usize {
        cx[j] = px[j * 10];
        cy[j] = py[j * 10];
    }
    let mut sx = [0.0f64; 8];
    let mut sy = [0.0f64; 8];
    let mut sn = [0i64; 8];
    for _it in 0..iters {
        for j in 0..k as usize {
            sx[j] = 0.0;
            sy[j] = 0.0;
            sn[j] = 0;
        }
        for i in 0..pts as usize {
            let xi = px[i];
            let yi = py[i];
            let mut best: usize = 0;
            let mut bd = (xi - cx[0]) * (xi - cx[0]) + (yi - cy[0]) * (yi - cy[0]);
            for j in 1..k as usize {
                let dx = xi - cx[j];
                let dy = yi - cy[j];
                let d = dx * dx + dy * dy;
                if d < bd {
                    bd = d;
                    best = j;
                }
            }
            sx[best] += xi;
            sy[best] += yi;
            sn[best] += 1;
        }
        for j in 0..k as usize {
            if sn[j] > 0 {
                cx[j] = sx[j] / sn[j] as f64;
                cy[j] = sy[j] / sn[j] as f64;
            }
        }
    }
    let mut tx = 0.0f64;
    let mut ty = 0.0f64;
    for j in 0..k as usize {
        tx = tx + cx[j];
        ty = ty + cy[j];
    }
    let a = safe_mod((tx * 1000000.0) as i64);
    let b = safe_mod((ty * 1000000.0) as i64);
    a ^ b
}

pub fn bench_fft() -> i64 {
    let n = 262144i64;
    let mut re = vec![0.0f64; n as usize];
    let mut im = vec![0.0f64; n as usize];
    for i in 0..n as usize {
        re[i] = ((i % 1024) as f64 + 1.0) / 1024.0;
        im[i] = 0.0;
    }
    let mut j: i64 = 0;
    for i in 1..n {
        let mut bit = n >> 1;
        while (j & bit) != 0 {
            j = j ^ bit;
            bit = bit >> 1;
        }
        j = j ^ bit;
        if i < j {
            re.swap(i as usize, j as usize);
            im.swap(i as usize, j as usize);
        }
    }
    let mut ln: i64 = 2;
    while ln <= n {
        let ang = -2.0 * 3.141592653589793f64 / ln as f64;
        let wlr = ang.cos();
        let wli = ang.sin();
        let half = (ln >> 1) as usize;
        let mut i: usize = 0;
        while i < n as usize {
            let mut wr = 1.0f64;
            let mut wi = 0.0f64;
            for jj in 0..half {
                let k2 = i + jj + half;
                let ur = re[i + jj];
                let ui = im[i + jj];
                let vr = re[k2] * wr - im[k2] * wi;
                let vi = re[k2] * wi + im[k2] * wr;
                re[i + jj] = ur + vr;
                im[i + jj] = ui + vi;
                re[k2] = ur - vr;
                im[k2] = ui - vi;
                let nwr = wr * wlr - wi * wli;
                wi = wr * wli + wi * wlr;
                wr = nwr;
            }
            i += ln as usize;
        }
        ln = ln << 1;
    }
    let mut sr = 0.0f64;
    let mut si = 0.0f64;
    for i in 0..n as usize {
        sr = sr + re[i];
        si = si + im[i];
    }
    let a = safe_mod((sr * 1000000.0) as i64);
    let b = safe_mod((si * 1000000.0) as i64);
    a ^ b
}

pub fn bench_blur() -> i64 {
    let (w, h) = (600i64, 600i64);
    let mut rng = Lcg::new();
    let mut src = vec![0.0f64; (w * h) as usize];
    let mut dst = vec![0.0f64; (w * h) as usize];
    for i in 0..(w * h) as usize {
        src[i] = (rng.next() % 2000000) as f64 / 1000.0 - 1000.0;
    }
    for i in 1..h - 1 {
        for j in 1..w - 1 {
            let idx = (i * w + j) as usize;
            let mut s = src[idx - w as usize - 1] + src[idx - w as usize] + src[idx - w as usize + 1];
            s = s + src[idx - 1] + src[idx] + src[idx + 1];
            s = s + src[idx + w as usize - 1] + src[idx + w as usize] + src[idx + w as usize + 1];
            dst[idx] = s / 9.0;
        }
    }
    let mut total = 0.0f64;
    for i in 0..(w * h) as usize {
        total = total + dst[i];
    }
    safe_mod((total * 1000000.0) as i64)
}

pub fn bench_movavg() -> i64 {
    let (n, w) = (3000000i64, 16i64);
    let mut rng = Lcg::new();
    let mut xs = vec![0.0f64; n as usize];
    for i in 0..n as usize {
        xs[i] = (rng.next() % 2000000) as f64 / 1000.0 - 1000.0;
    }
    let mut acc = 0.0f64;
    let fw = w as f64;
    for i in w..n {
        let mut s = 0.0f64;
        for kk in (i - w)..i {
            s = s + xs[kk as usize];
        }
        acc = acc + s / fw;
    }
    safe_mod((acc * 1000.0) as i64)
}

pub fn bench_arrayops() -> i64 {
    let n = 2000000i64;
    let mut rng = Lcg::new();
    let mut xs = vec![0i64; n as usize];
    let mut ys = vec![0i64; n as usize];
    for i in 0..n as usize {
        xs[i] = (rng.next() % 1000000) as i64;
    }
    for i in 0..n as usize {
        ys[i] = xs[i];
    }
    let half = n / 2;
    for i in 0..half as usize {
        xs.swap(i, n as usize - 1 - i);
    }
    let mut total: i64 = 0;
    for i in 0..n as usize {
        total = total + xs[i];
    }
    total % BM + ys[0] % 1000 + xs[0] % 1000
}

pub fn bench_hashmap() -> i64 {
    let (n, lookups) = (500000i64, 1000000i64);
    let mut d: HashMap<i64, i64> = HashMap::with_capacity((2 * n) as usize);
    let mut rng = Lcg::new();
    for _i in 0..n {
        let k = (rng.next() % n as u64) as i64;
        d.insert(k, k * 3);
    }
    let mut total: i64 = 0;
    for _i in 0..lookups {
        let k = (rng.next() % n as u64) as i64;
        if let Some(&v) = d.get(&k) {
            total += v;
        }
    }
    total % BM + d.len() as i64
}

pub fn bench_strbuild() -> i64 {
    let nwords = 2000000usize;
    let mut rng = Lcg::new();
    let mut text = String::with_capacity(nwords * 8);
    for _i in 0..nwords {
        text.push_str(WORDS[(rng.next() % 20) as usize]);
        text.push(' ');
    }
    text.pop();
    let len = text.len() as i64;
    let b = text.as_bytes();
    len + b[0] as i64 + b[(len - 1) as usize] as i64
}

struct BTNode {
    l: Option<Box<BTNode>>,
    r: Option<Box<BTNode>>,
}

fn bt_make(d: i64) -> Option<Box<BTNode>> {
    if d == 0 {
        return None;
    }
    Some(Box::new(BTNode {
        l: bt_make(d - 1),
        r: bt_make(d - 1),
    }))
}

fn bt_check(t: &Option<Box<BTNode>>) -> i64 {
    match t {
        None => 1,
        Some(node) => 1 + bt_check(&node.l) + bt_check(&node.r),
    }
}

pub fn bench_bintree() -> i64 {
    let t1 = bt_make(18);
    let c1 = bt_check(&t1);
    let t2 = bt_make(18);
    let c2 = bt_check(&t2);
    c1 * 1000003 + c2
}

pub fn bench_kvparse() -> i64 {
    let n = 500000i64;
    let mut text = String::with_capacity((n * 16 + 1) as usize);
    for i in 0..n {
        text.push_str(&format!("k{}={:010}\n", 100 + i % 50, 1000000000i64 + i));
    }
    let bytes = text.as_bytes();
    let m = bytes.len();
    let mut i = 0usize;
    let mut total: i64 = 0;
    let mut lines: i64 = 0;
    while i < m {
        while bytes[i] != b'=' {
            i += 1;
        }
        i += 1;
        let mut v: i64 = 0;
        while bytes[i] != b'\n' {
            v = v * 10 + (bytes[i] - b'0') as i64;
            i += 1;
        }
        i += 1;
        total += v;
        lines += 1;
    }
    total % BM + lines
}

const B64T: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

pub fn bench_base64() -> i64 {
    let mut block = [0u8; 4096];
    let mut rng = Lcg::new();
    for i in 0..4096 {
        block[i] = (32 + (rng.next() % 96) as usize) as u8;
    }
    let dlen = 4096usize * 1536;
    let mut data = vec![0u8; dlen];
    let mut off = 0;
    while off < dlen {
        data[off..off + 4096].copy_from_slice(&block);
        off += 4096;
    }
    let elen = 4 * ((dlen + 2) / 3);
    let mut enc = vec![0u8; elen];
    let mut dec = vec![0u8; dlen];
    let mut total: i64 = 0;
    for _p in 0..2 {
        let mut o = 0usize;
        let mut di = 0usize;
        while di + 3 <= dlen {
            let v = ((data[di] as u32) << 16) | ((data[di + 1] as u32) << 8) | data[di + 2] as u32;
            enc[o] = B64T[((v >> 18) & 63) as usize];
            enc[o + 1] = B64T[((v >> 12) & 63) as usize];
            enc[o + 2] = B64T[((v >> 6) & 63) as usize];
            enc[o + 3] = B64T[(v & 63) as usize];
            o += 4;
            di += 3;
        }
        let rem = dlen - di;
        if rem == 1 {
            let v = (data[di] as u32) << 16;
            enc[o] = B64T[((v >> 18) & 63) as usize];
            enc[o + 1] = B64T[((v >> 12) & 63) as usize];
            enc[o + 2] = b'=';
            enc[o + 3] = b'=';
            o += 4;
        } else if rem == 2 {
            let v = ((data[di] as u32) << 16) | ((data[di + 1] as u32) << 8);
            enc[o] = B64T[((v >> 18) & 63) as usize];
            enc[o + 1] = B64T[((v >> 12) & 63) as usize];
            enc[o + 2] = B64T[((v >> 6) & 63) as usize];
            enc[o + 3] = b'=';
            o += 4;
        }
        let enclen = o;
        let mut rev = [-1i8; 256];
        for (i, &c) in B64T.iter().enumerate() {
            rev[c as usize] = i as i8;
        }
        let mut ro = 0usize;
        let mut x = 0usize;
        while x + 4 <= enclen {
            let v = ((rev[enc[x] as usize] as u32) << 18)
                | ((rev[enc[x + 1] as usize] as u32) << 12)
                | ((rev[enc[x + 2] as usize] as u32) << 6)
                | (rev[enc[x + 3] as usize] as u32);
            dec[ro] = (v >> 16) as u8;
            ro += 1;
            if enc[x + 2] != b'=' {
                dec[ro] = (v >> 8) as u8;
                ro += 1;
            }
            if enc[x + 3] != b'=' {
                dec[ro] = v as u8;
                ro += 1;
            }
            x += 4;
        }
        if ro == dlen && dec[..dlen] == data[..dlen] {
            total += 1;
        }
        total += enclen as i64;
    }
    total
}

pub fn bench_httpget() -> i64 {
    let mut total: i64 = 0;
    for _i in 0..400 {
        let mut stream = TcpStream::connect("127.0.0.1:8975").expect("connect");
        stream
            .write_all(b"GET /bench HTTP/1.0\r\nHost: localhost\r\n\r\n")
            .expect("write");
        let mut buf = Vec::new();
        stream.read_to_end(&mut buf).expect("read");
        let mut idx = None;
        let mut k = 0usize;
        while k + 4 <= buf.len() {
            if &buf[k..k + 4] == b"\r\n\r\n" {
                idx = Some(k);
                break;
            }
            k += 1;
        }
        if let Some(k) = idx {
            total += (buf.len() - k - 4) as i64;
        }
    }
    total + 88
}

pub fn bench_httpparse() -> i64 {
    let n = 80000i64;
    let mut text = String::with_capacity((n * 160 + 16) as usize);
    for i in 0..n {
        text.push_str(&format!(
            "GET /api/v1/item/{} HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench/1.0\r\nAccept: */*\r\nX-Request-Id: {}\r\n\r\n",
            1000000i64 + i % 900000,
            1000000000i64 + i
        ));
    }
    let bytes = text.as_bytes();
    let m = bytes.len();
    let mut i = 0usize;
    let mut paths_len: i64 = 0;
    let mut names_len: i64 = 0;
    let mut reqs: i64 = 0;
    while i < m {
        while bytes[i] != b' ' {
            i += 1;
        }
        i += 1;
        let mut pl: i64 = 0;
        while bytes[i] != b' ' {
            pl += 1;
            i += 1;
        }
        i += 1;
        paths_len += pl;
        reqs += 1;
        while bytes[i] != b'\n' {
            i += 1;
        }
        i += 1;
        while bytes[i] != b'\r' {
            let mut nl: i64 = 0;
            while bytes[i] != b':' {
                nl += 1;
                i += 1;
            }
            i += 1;
            names_len += nl;
            while bytes[i] != b'\n' {
                i += 1;
            }
            i += 1;
        }
        i += 2;
    }
    let cs = paths_len * 3 + names_len * 7 + reqs * 1000003;
    cs % BM
}

pub fn bench_pingpong() -> i64 {
    let pair = Arc::new((Mutex::new(0u64), Condvar::new()));
    let p1 = Arc::clone(&pair);
    let p2 = Arc::clone(&pair);
    let h1 = std::thread::spawn(move || {
        let mut ctr: i64 = 0;
        for _ in 0..100000 {
            let (lock, cvar) = &*p1;
            let mut s = lock.lock().unwrap();
            while *s % 2 != 0 {
                s = cvar.wait(s).unwrap();
            }
            ctr += 1;
            *s += 1;
            cvar.notify_one();
        }
        ctr
    });
    let h2 = std::thread::spawn(move || {
        let mut ctr: i64 = 0;
        for _ in 0..100000 {
            let (lock, cvar) = &*p2;
            let mut s = lock.lock().unwrap();
            while *s % 2 != 1 {
                s = cvar.wait(s).unwrap();
            }
            ctr += 1;
            *s += 1;
            cvar.notify_one();
        }
        ctr
    });
    let a = h1.join().unwrap();
    let b = h2.join().unwrap();
    a + b
}
