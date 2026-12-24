// speedtest (Rust) dispatch: run one benchmark by name.
mod common;
mod part1;
mod part2;

fn main() {
    let name = match std::env::args().nth(1) {
        Some(n) => n,
        None => {
            eprintln!("usage: bench <name>");
            std::process::exit(2);
        }
    };
    let cs: i64 = match name.as_str() {
        "fib" => part1::bench_fib(),
        "loop_lcg" => part1::bench_loop_lcg(),
        "primes_sieve" => part1::bench_primes_sieve(),
        "primes_trial" => part1::bench_primes_trial(),
        "nbody" => part1::bench_nbody(),
        "mandel" => part1::bench_mandel(),
        "matmul" => part1::bench_matmul(),
        "dot_f64" => part1::bench_dot_f64(),
        "trig" => part1::bench_trig(),
        "crc32" => part1::bench_crc32(),
        "sha256" => part1::bench_sha256(),
        "wordcount" => part1::bench_wordcount(),
        "charfreq" => part1::bench_charfreq(),
        "digitsum" => part1::bench_digitsum(),
        "popcount" => part1::bench_popcount(),
        "sortuniq" => part1::bench_sortuniq(),
        "stats" => part2::bench_stats(),
        "linreg" => part2::bench_linreg(),
        "histogram" => part2::bench_histogram(),
        "kmeans" => part2::bench_kmeans(),
        "fft" => part2::bench_fft(),
        "blur" => part2::bench_blur(),
        "movavg" => part2::bench_movavg(),
        "arrayops" => part2::bench_arrayops(),
        "hashmap" => part2::bench_hashmap(),
        "strbuild" => part2::bench_strbuild(),
        "bintree" => part2::bench_bintree(),
        "kvparse" => part2::bench_kvparse(),
        "base64" => part2::bench_base64(),
        "httpget" => part2::bench_httpget(),
        "httpparse" => part2::bench_httpparse(),
        "pingpong" => part2::bench_pingpong(),
        _ => {
            eprintln!("unknown bench: {}", name);
            std::process::exit(2);
        }
    };
    println!("CHECKSUM {}", cs);
}
