package main

import "fmt"

const size = 128

func next(cells []int, x, y int) int {
	near := 0
	for i := range 9 {
		near += cells[(y+size+i/3-1)%size*size+(x+size+i%3-1)%size]
	}
	if near == 3 || near == 4 && cells[y*size+x] == 1 {
		return 1
	}
	return 0
}

func main() {
	cells := make([]int, size*size)
	for i := range cells {
		if i*i%7 < 3 {
			cells[i] = 1
		}
	}
	for range 100 {
		after := make([]int, len(cells))
		for i := range after {
			after[i] = next(cells, i%size, i/size)
		}
		cells = after
	}
	total := 0
	for _, cell := range cells {
		total += cell
	}
	fmt.Println(total)
}
