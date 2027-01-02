#!/bin/sh
set -eu

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/modes/nested" "$tmp/modes/.hidden" "$tmp/modes/bin"
fixtures=tests/fmt

for name in layout braced; do
    input="$fixtures/$name.ins"
    expected="$fixtures/$name.expected"
    ./instar fmt "$input" > "$tmp/$name.ins"
    cmp "$expected" "$tmp/$name.ins"
    ./instar fmt --stdin < "$tmp/$name.ins" > "$tmp/stdout"
    cmp "$expected" "$tmp/stdout"
    ./instar fmt --stdin --check < "$expected"
    ./instar check "$input" "$tmp/$name.ins"
done
./instar fmt tests/dense_syntax.ins > "$tmp/dense_syntax.ins"
./instar fmt --check "$tmp/dense_syntax.ins"
./instar test "$tmp/dense_syntax.ins"

# Keep observable values, including whitespace inside multiline strings.
./instar run "$fixtures/layout.ins" > "$tmp/original.out"
./instar run "$tmp/layout.ins" > "$tmp/formatted.out"
cmp "$tmp/original.out" "$tmp/formatted.out"

printf '\r\n\r\nfn main( )->Unit\t  \r\n\tprint("λ") \r\n\r\n' | ./instar fmt --stdin > "$tmp/stdout"
printf 'fn main() -> Unit\n  print("λ")\n' > "$tmp/expected"
cmp "$tmp/expected" "$tmp/stdout"
./instar fmt --stdin < /dev/null > "$tmp/stdout"
printf '\n' > "$tmp/expected"
cmp "$tmp/expected" "$tmp/stdout"

cp "$fixtures/layout.ins" "$tmp/modes/nested/z.ins"
cp "$fixtures/braced.ins" "$tmp/modes/a.ins"
printf '   // skip me\n' > "$tmp/skip"
for path in .hidden/skip.ins .hidden.ins bin/skip.ins nested/skip.txt; do
    cp "$tmp/skip" "$tmp/modes/$path"
done
ln -s "$tmp/modes" "$tmp/modes/nested/loop"
chmod 640 "$tmp/modes/a.ins"
exec 3< "$tmp/modes/a.ins"
result=0
./instar fmt --check "$tmp/modes" > "$tmp/stdout" || result=$?
test "$result" -eq 1
printf '%s\n' "$tmp/modes/a.ins" "$tmp/modes/nested/z.ins" > "$tmp/expected"
cmp "$tmp/expected" "$tmp/stdout"
cmp "$fixtures/braced.ins" "$tmp/modes/a.ins"
cat "$fixtures/braced.expected" "$fixtures/layout.expected" > "$tmp/expected"
./instar fmt "$tmp/modes" > "$tmp/stdout"
cmp "$tmp/expected" "$tmp/stdout"
./instar fmt --write "$tmp/modes"
cat <&3 > "$tmp/stdout"
exec 3<&-
cmp "$fixtures/braced.ins" "$tmp/stdout"
./instar fmt --check "$tmp/modes" > "$tmp/stdout"
test ! -s "$tmp/stdout"
cmp "$fixtures/braced.expected" "$tmp/modes/a.ins"
cmp "$fixtures/layout.expected" "$tmp/modes/nested/z.ins"
test "$(find "$tmp/modes/a.ins" -perm 640 -print)" = "$tmp/modes/a.ins"
for path in .hidden/skip.ins .hidden.ins bin/skip.ins nested/skip.txt; do
    cmp "$tmp/skip" "$tmp/modes/$path"
done

result=0
./instar fmt --check --stdin < "$fixtures/layout.ins" > "$tmp/stdout" || result=$?
test "$result" -eq 1
test "$(cat "$tmp/stdout")" = '<stdin>'
for flags in '--check --write' '--stdin -w' '--unknown'; do
    result=0
    # The cases above intentionally hold multiple argv words.
    ./instar fmt $flags < /dev/null > "$tmp/stdout" 2> "$tmp/stderr" || result=$?
    test "$result" -eq 2
done
printf 'fn broken() -> String { "unterminated\n' > "$tmp/broken.ins"
result=0
./instar fmt -w "$tmp/broken.ins" 2> "$tmp/stderr" || result=$?
test "$result" -eq 2
printf 'fn broken() -> String { "unterminated\n' > "$tmp/expected"
cmp "$tmp/expected" "$tmp/broken.ins"

# Preserve the workspace layout so local imports still resolve. Point the
# compiler at the formatted stdlib for transitive imports as well.
mkdir -p "$tmp/corpus/tasks" "$tmp/corpus/bin"
cp -R stdlib examples libraries "$tmp/corpus/"
for reference in tests/agent_eval/tasks/*/reference.ins; do
    task=${reference%/*}
    cp "$reference" "$tmp/corpus/tasks/${task##*/}.ins"
done
./instar fmt -w "$tmp/corpus"
./instar fmt --check "$tmp/corpus"
for support in entry.h compiler runtime value.o bin/instarc; do
    ln -s "$(pwd)/$support" "$tmp/corpus/$support"
done
set --
for module in "$tmp/corpus"/stdlib/*.ins; do
    [ "${module##*/}" = prelude.ins ] || set -- "$@" "$module"
done
INSTAR_HOME="$tmp/corpus" ./instar check "$@" "$tmp/corpus"/tasks/*.ins \
    "$tmp/corpus"/examples/*.ins "$tmp/corpus/examples/workspace_gateway" "$tmp/corpus/libraries"

# prelude.ins uses compiler-only builtins and is checked in its bootstrap context.
cat compiler/*.ins "$tmp/corpus/stdlib/prelude.ins" > "$tmp/compiler.ins"
./instar tool "$tmp/compiler.ins" > "$tmp/compiler.c"
cmp bin/stage2.c "$tmp/compiler.c"
echo "PASS fmt modes, idempotence and compiler round-trips"

cat > "$tmp/canonical.ins" <<'INSTAR'
fn main() -> Unit
  3.times { |i| print(i) }
  print(3.sum { -it })
  3.times { print("item {it}") }
  3.times { print(7) }
INSTAR
cat > "$tmp/expected" <<'INSTAR'
fn main
  3.times(print(_))
  print(3.sum(-_))
  3.times(print("item {_}"))
  3.times(print(7))
INSTAR
./instar fmt --canonical "$tmp/canonical.ins" > "$tmp/compact.ins"
cmp "$tmp/expected" "$tmp/compact.ins"
./instar fmt --canonical --check "$tmp/compact.ins" tests/token_density
./instar run "$tmp/canonical.ins" > "$tmp/original.out"
./instar run "$tmp/compact.ins" > "$tmp/formatted.out"
cmp "$tmp/original.out" "$tmp/formatted.out"
echo "PASS canonical callback and entry point spellings"
