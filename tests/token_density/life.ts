const size = 128

function next(cells: number[], x: number, y: number): number {
  let near = 0
  for (let i = 0; i < 9; i++) {
    const row = (y + size + Math.floor(i / 3) - 1) % size
    const col = (x + size + i % 3 - 1) % size
    near += cells[row * size + col]
  }
  return Number(near === 3 || near === 4 && cells[y * size + x] === 1)
}

let cells = Array.from({ length: size * size }, (_, i) => Number(i * i % 7 < 3))
for (let step = 0; step < 100; step++) {
  cells = cells.map((_, i) => next(cells, i % size, Math.floor(i / size)))
}
console.log(cells.reduce((sum, cell) => sum + cell, 0))
