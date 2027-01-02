import { readFileSync } from "node:fs"

const counts = new Map<string, number>()
for (const word of readFileSync(process.argv[2], "utf8").trim().split(/\s+/)) {
  counts.set(word, (counts.get(word) ?? 0) + 1)
}
const words = [...counts].sort(([a, x], [b, y]) => y - x || (a < b ? -1 : a > b ? 1 : 0))
for (const [word, count] of words.slice(0, 10)) console.log(word, count)
