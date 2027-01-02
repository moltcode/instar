function isPrime(n: number): boolean {
  if (n < 2 || n % 2 === 0) return n === 2
  for (let d = 3; d * d <= n; d += 2) {
    if (n % d === 0) return false
  }
  return true
}

let count = 0
for (let n = 0; n < 500000; n++) {
  if (isPrime(n)) count++
}
console.log(count)
