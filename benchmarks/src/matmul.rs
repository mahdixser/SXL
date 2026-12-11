fn main() {
    let n: usize = 512;
    let mut a = vec![vec![0i64; n]; n];
    let mut b = vec![vec![0i64; n]; n];
    for i in 0..n {
        for j in 0..n {
            a[i][j] = ((i * 7 + j * 13) % 1000) as i64 - 500;
            b[i][j] = ((i * 11 + j * 3) % 1000) as i64 - 500;
        }
    }
    let mut c = vec![0i64; n * n];
    for i in 0..n {
        for j in 0..n {
            let mut s: i64 = 0;
            for k in 0..n {
                s += a[i][k] * b[k][j];
            }
            c[i * n + j] = s;
        }
    }
    let mut total: i64 = 0;
    for v in &c { total += *v; }
    println!("{}\n{}", c[0], total);
}
