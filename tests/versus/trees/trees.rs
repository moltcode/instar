enum Tree {
    Leaf,
    Node(Box<Tree>, Box<Tree>),
}

fn grow(depth: i64) -> Tree {
    if depth == 0 {
        Tree::Leaf
    } else {
        Tree::Node(Box::new(grow(depth - 1)), Box::new(grow(depth - 1)))
    }
}

fn count(tree: &Tree) -> i64 {
    match tree {
        Tree::Leaf => 1,
        Tree::Node(left, right) => 1 + count(left) + count(right),
    }
}

fn main() {
    println!("{}", (0..20).map(|_| count(&grow(16))).sum::<i64>());
}
