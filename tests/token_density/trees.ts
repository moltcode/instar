type Tree = [Tree, Tree] | null

function grow(depth: number): Tree {
  return depth === 0 ? null : [grow(depth - 1), grow(depth - 1)]
}

function count(tree: Tree): number {
  return tree === null ? 1 : 1 + count(tree[0]) + count(tree[1])
}

let total = 0
for (let copy = 0; copy < 20; copy++) total += count(grow(16))
console.log(total)
