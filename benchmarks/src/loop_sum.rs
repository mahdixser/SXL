fn main() {
    let mut state: u64 = 88172645463325252;
    let mut total: u64 = 0;
    for _ in 0..100000000 {
        state = state
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407)
            & 9223372036854775807;
        total += (state >> 33) & 127;
    }
    println!("{}\n{}", total, state);
}
