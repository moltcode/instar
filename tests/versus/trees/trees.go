package main

import "fmt"

type Tree struct {
	left, right *Tree
}

func grow(depth int) *Tree {
	if depth == 0 {
		return nil
	}
	return &Tree{grow(depth - 1), grow(depth - 1)}
}

func (t *Tree) count() int {
	if t == nil {
		return 1
	}
	return 1 + t.left.count() + t.right.count()
}

func main() {
	total := 0
	for range 20 {
		total += grow(16).count()
	}
	fmt.Println(total)
}
