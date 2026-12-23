def grow(depth):
    return None if depth == 0 else (grow(depth - 1), grow(depth - 1))


def count(tree):
    return 1 if tree is None else 1 + count(tree[0]) + count(tree[1])


print(sum(count(grow(16)) for _ in range(20)))
