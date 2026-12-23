use std::cmp::Reverse;
use std::collections::HashMap;
use std::{env, fs, io};

fn main() -> io::Result<()> {
    let text = fs::read_to_string(env::args().nth(1).unwrap())?;
    let mut counts: HashMap<&str, i64> = HashMap::new();
    for word in text.split_whitespace() {
        *counts.entry(word).or_default() += 1;
    }
    let mut words: Vec<_> = counts.into_iter().collect();
    words.sort_by_key(|&(word, n)| (Reverse(n), word));
    for (word, n) in words.iter().take(10) {
        println!("{word} {n}");
    }
    Ok(())
}
