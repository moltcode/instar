package main

import (
	"fmt"
	"log"
	"os"
	"strconv"
	"strings"
)

func post(totals map[string]int, line string) error {
	account, amount, ok := strings.Cut(line, ",")
	if !ok {
		return fmt.Errorf("no amount: %q", line)
	}
	cents, err := strconv.Atoi(amount)
	if err != nil {
		return err
	}
	totals[account] += cents
	return nil
}

func main() {
	text, err := os.ReadFile(os.Args[1])
	if err != nil {
		log.Fatal(err)
	}
	totals := map[string]int{}
	bad := 0
	for line := range strings.Lines(string(text)) {
		if post(totals, strings.TrimSpace(line)) != nil {
			bad++
		}
	}
	top := ""
	for account, total := range totals {
		if top == "" || total > totals[top] {
			top = account
		}
	}
	fmt.Println(top, totals[top])
	fmt.Println(bad, "bad lines")
}
