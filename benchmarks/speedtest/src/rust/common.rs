// speedtest shared helpers (Rust) - mirrors src/c/bench.h.
// No fast-math, baseline x86-64 target: float results are bit-identical
// to the C/C++/Python/SXL implementations.
pub const BM: i64 = 1000000007;

pub fn safe_mod(v: i64) -> i64 {
    ((v % BM) + BM) % BM
}

pub const WORDS: [&str; 20] = [
    "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta",
    "iota", "kappa", "lambda", "mu", "nu", "xi", "omicron", "pi", "rho",
    "sigma", "tau", "upsilon",
];

pub struct Lcg {
    pub state: u64,
}

impl Lcg {
    pub fn new() -> Lcg {
        Lcg { state: 88172645463325252 }
    }
    pub fn next(&mut self) -> u64 {
        self.state = self
            .state
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        self.state & 0x7FFFFFFFFFFFFFFF
    }
}
