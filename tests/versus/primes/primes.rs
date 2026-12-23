fn is_prime(n: i64) -> bool {
    if n < 2 || n % 2 == 0 {
        return n == 2;
    }
    let mut d = 3;
    while d * d <= n {
        if n % d == 0 {
            return false;
        }
        d += 2;
    }
    true
}

fn main() {
    println!("{}", (0..500000).filter(|&n| is_prime(n)).count());
}
