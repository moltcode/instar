const BASE: i64 = 2 * 3;

struct Report {
    count: usize,
    ratio: f64,
    label: String,
    values: Vec<i64>,
}

enum First {
    Done,
    Value(i64),
}

enum Second {
    Done,
}

fn first(ok: bool) -> First {
    if ok {
        First::Value(BASE)
    } else {
        First::Done
    }
}

fn second() -> Second {
    Second::Done
}

fn classify(choice: &First) -> i64 {
    match choice {
        First::Value(x) if *x > 5 => *x,
        First::Value(_) => 1,
        First::Done => 0,
    }
}

fn pick(values: &[i64]) -> Option<i64> {
    if values.is_empty() {
        return None;
    }
    Some(values[0])
}

fn select(values: &[i64]) -> Option<i64> {
    let n = pick(values)?;
    Some(n + 1)
}

fn check(n: i64) -> Result<i64, String> {
    if n == 0 {
        return Err(String::from("zero"));
    }
    Ok(n)
}

fn result(n: i64) -> Result<i64, String> {
    let valid = check(n)?;
    Ok(valid + 1)
}

fn report(label: &str, n: i64) -> Report {
    let mut total: i64 = 1;
    total *= 3 + 2;
    total += match result(n) {
        Ok(x) if x > 1 => x,
        _ => 0,
    };
    let ratio = if total > 0 { 2.5e0f64 } else { 0.0 };
    let count = (0..n).filter(|&x| x % 2 == 0).count();
    let values = (0..n).map(|x| x + total).filter(|x| *x > 12).collect::<Vec<_>>();
    Report { count, ratio, label: label.to_string(), values }
}

fn main() {
    let vec: Vec<i64> = vec![10, 20];
    let filtered: Vec<i64> = (0..4).filter(|n| *n < 2).collect::<Vec<i64>>();
    let data = report("λ", 6);
    let picked = match select(&vec) { Some(x) => x, None => 0 };
    let picked = picked + match second() { Second::Done => 1 };
    let sum = (0..4).filter(|n| *n > 1).sum::<usize>();
    let count = (0..4).map(|_| 7).count();
    let mut observed = 1i64;
    observed += {
        observed *= 5;
        9
    };
    println!("{{{}}}: {} {} {} {} {} {} {} {}", data.label, data.count, data.ratio,
             picked, classify(&first(true)), data.values[0], filtered.len(), sum + count, observed);
}
