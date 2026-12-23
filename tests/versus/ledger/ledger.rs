use std::collections::HashMap;
use std::{env, fs, io};

fn parse(line: &str) -> Option<(&str, i64)> {
    let (account, amount) = line.split_once(',')?;
    Some((account, amount.parse().ok()?))
}

fn main() -> io::Result<()> {
    let text = fs::read_to_string(env::args().nth(1).unwrap())?;
    let mut totals: HashMap<&str, i64> = HashMap::new();
    let mut bad = 0;
    for line in text.lines() {
        match parse(line) {
            Some((account, cents)) => *totals.entry(account).or_default() += cents,
            None => bad += 1,
        }
    }
    if let Some((account, total)) = totals.iter().max_by_key(|(_, total)| **total) {
        println!("{account} {total}");
    }
    println!("{bad} bad lines");
    Ok(())
}
