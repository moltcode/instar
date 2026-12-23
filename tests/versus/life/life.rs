const SIZE: usize = 128;

fn next(cells: &[i64], x: usize, y: usize) -> i64 {
    let near: i64 = (0..9)
        .map(|i| cells[(y + SIZE + i / 3 - 1) % SIZE * SIZE + (x + SIZE + i % 3 - 1) % SIZE])
        .sum();
    (near == 3 || near == 4 && cells[y * SIZE + x] == 1) as i64
}

fn main() {
    let mut cells: Vec<i64> = (0..SIZE * SIZE).map(|i| (i * i % 7 < 3) as i64).collect();
    for _ in 0..100 {
        cells = (0..cells.len())
            .map(|i| next(&cells, i % SIZE, i / SIZE))
            .collect();
    }
    println!("{}", cells.iter().sum::<i64>());
}
