SIZE = 128


def next_cell(cells, x, y):
    near = sum(
        cells[(y + i // 3 - 1) % SIZE * SIZE + (x + i % 3 - 1) % SIZE] for i in range(9)
    )
    return int(near == 3 or near == 4 and cells[y * SIZE + x] == 1)


cells = [int(i * i % 7 < 3) for i in range(SIZE * SIZE)]
for _ in range(100):
    cells = [next_cell(cells, i % SIZE, i // SIZE) for i in range(len(cells))]
print(sum(cells))
