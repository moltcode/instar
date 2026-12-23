package main

import "fmt"

func isPrime(n int) bool {
	if n < 2 || n%2 == 0 {
		return n == 2
	}
	for d := 3; d*d <= n; d += 2 {
		if n%d == 0 {
			return false
		}
	}
	return true
}

func main() {
	count := 0
	for n := range 500000 {
		if isPrime(n) {
			count++
		}
	}
	fmt.Println(count)
}
