import { readFileSync } from "node:fs"

function post(totals: Map<string, number>, line: string): boolean {
  const parts = line.split(",")
  if (parts.length !== 2 || !/^[+-]?\d+$/.test(parts[1].trim())) return false
  const [account, amount] = parts
  totals.set(account, (totals.get(account) ?? 0) + Number(amount))
  return true
}

const totals = new Map<string, number>()
let bad = 0
for (const line of readFileSync(process.argv[2], "utf8").replace(/\r?\n$/, "").split(/\r?\n/)) {
  if (!post(totals, line)) bad++
}
const [account, total] = [...totals].reduce((top, entry) => entry[1] > top[1] ? entry : top)
console.log(account, total)
console.log(bad, "bad lines")
