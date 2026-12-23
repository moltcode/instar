package main

import (
	"fmt"
	"sync"
)

type request struct {
	amount int
	reply  chan int
}

func bank(requests <-chan request) {
	balance := 0
	for r := range requests {
		balance += r.amount
		r.reply <- balance
	}
}

func deposit(account chan<- request, amount int) int {
	reply := make(chan int)
	account <- request{amount, reply}
	return <-reply
}

func main() {
	account := make(chan request)
	go bank(account)
	var visits sync.WaitGroup
	for range 4 {
		visits.Go(func() {
			for range 25000 {
				deposit(account, 1)
			}
		})
	}
	visits.Wait()
	fmt.Println(deposit(account, 0))
}
