fn main() {
    let words = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta",
                 "theta", "iota", "kappa", "lambda", "mu", "nu", "xi",
                 "omicron", "pi", "rho", "sigma", "tau", "upsilon"];
    let mut state: u64 = 123456789;
    let mut parts: Vec<&str> = Vec::with_capacity(300000);
    for _ in 0..300000 {
        state = (state.wrapping_mul(1103515245).wrapping_add(12345)) % 2147483648;
        parts.push(words[(state % 20) as usize]);
    }
    let text = parts.join(" ");
    let bytes = text.as_bytes();
    let (mut n_tokens, mut total_chars, mut longest, mut cur) = (0i64, 0i64, 0i64, 0i64);
    for &b in bytes {
        if b == b' ' {
            if cur > 0 {
                n_tokens += 1; total_chars += cur;
                if cur > longest { longest = cur; }
                cur = 0;
            }
        } else { cur += 1; }
    }
    if cur > 0 { n_tokens += 1; total_chars += cur; if cur > longest { longest = cur; } }
    println!("{}\n{}\n{}", n_tokens, total_chars, longest);
}
