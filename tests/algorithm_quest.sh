#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
root=$PWD
baseline=${1:-795fc54}
rows=${2:-2048}
samples=${3:-41}
work=$(mktemp -d "$root/bin/algorithm-quest.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

mkdir -p "$work/before/tests"
git archive "$baseline" libraries | tar -x -C "$work/before"
cp -R tests/algorithm_quest "$work/before/tests/"
"$root/instar" pkg sync "$work/before/tests/algorithm_quest"
"$root/instar" build --release "$work/before/tests/algorithm_quest" -o "$work/before/scene"
"$root/instar" pkg sync tests/algorithm_quest
"$root/instar" build --release tests/algorithm_quest -o "$work/after-scene"

case "$(uname -s)" in
    Darwin) time_flag=-l ;;
    Linux) time_flag=-v ;;
    *) echo "No peak RSS reader for $(uname -s)" >&2; exit 1 ;;
esac
printf 'GPUI before (%s)\n' "$baseline"
/usr/bin/time "$time_flag" "$work/before/scene" "$rows" "$samples"
printf 'GPUI after\n'
/usr/bin/time "$time_flag" "$work/after-scene" "$rows" "$samples"

cat libraries/packages/gpui/src/row_heights.ins tests/algorithm_quest/heights.ins > "$work/heights.ins"
"$root/instar" build --release "$work/heights.ins" -o "$work/heights"
for mode in before after; do
    printf 'Variable row heights %s\n' "$mode"
    /usr/bin/time "$time_flag" "$work/heights" "$mode"
done

"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -pthread tests/algorithm_quest/kernels.c -o "$work/kernels"
"$work/kernels" check
for test in atlas-mixed atlas-uniform clip-stream ipc postings-dense postings-skewed; do
    "$work/kernels" "$test" before
    "$work/kernels" "$test" after
done
