#!/bin/sh
set -eu
work=$1
node=$2

# Generate enough distinct arms to exhaust both kinds of slot in the old emitter.
{
    cat <<'INSTAR'
struct Row { label: String, total: Int }

fn dispatch(k: Int, label: String, scale: Float) -> Int {
  let chosen = match k {
    _ if label == "ignored" => -5,
INSTAR
    awk 'BEGIN {
        for (i = 0; i < 250; i++) {
            printf "    %d => {\n", i
            if (i >= 4) {
                print "      k + 1 + 2 + 3 + 4 - 5"
                print "    },"
                continue
            }
            print "      let bound = label"
            print "      var total = k"
            print "      for step in 0..4 {"
            print "        if step == 1 { continue; }"
            print "        total = total + step"
            print "      }"
            print "      let row = Row { label: if scale > 1.0 { bound + \"!\" } else { bound + \"?\" }, total: total }"
            print "      let format = |n| row.label + \":\" + text(row.total + n)"
            print "      let expected = if scale > 1.0 { bound + \"!\" } else { bound + \"?\" }"
            print "      assert(format(1) == expected + \":\" + text(k + 6))"
            print "      row.total"
            print "    },"
        }
    }'
    cat <<'INSTAR'
    _ => -1,
  }
  let scrambled = { let label = label + "/"; label + label }
  assert(scrambled.len() > label.len())
  chosen
}

fn sibling_scopes(label: String) -> String {
  var total = 0
INSTAR
    awk 'BEGIN {
        for (i = 0; i < 250; i++)
            print "  { let copy = label; let length = copy.len(); total = total + length - 4; };"
    }'
    cat <<'INSTAR'
  label + text(total)
}

fn alternative(input: (Int, String)) -> String {
  let chosen: fn() -> String = match input {
    (0, bound) | (1, bound) if bound != "skip" => || bound + "!",
    (2, "only") => || "other",
    _ => || "fallback",
  }
  assert({ let scratch = "some" + "thing"; scratch } == "something")
  chosen()
}

fn main() -> Unit {
  for k in 0..250 {
    assert(dispatch(k, "label", 2.0) == k + 5)
  }
  assert(dispatch(3, "label", 0.5) == 8)
  assert(dispatch(250, "label", 0.5) == -1)
  assert(dispatch(0, "ignored", 2.0) == -5)
  assert(sibling_scopes("outer") == "outer250")
  assert(alternative((1, "kept")) == "kept!")
  assert(alternative((0, "skip")) == "fallback")
  assert(alternative((2, "only")) == "other")
}
INSTAR
} > "$work/wave64q.ins"

./instar run "$work/wave64q.ins"
./instar build --target js "$work/wave64q.ins" -o "$work/wave64q.mjs"
"$node" "$work/wave64q.mjs"
./instar emit "$work/wave64q.ins" > "$work/wave64q.c"
"${CC:-cc}" -std=c11 -I. -O0 -Werror -Wframe-larger-than=49151 -c "$work/wave64q.c" -o "$work/wave64q.o"
# Require actual reuse even on compilers that can optimize away some frame storage.
awk '
    match($0, /V v\[[0-9]+\]/) {
        found = 1
        if (substr($0, RSTART + 4, RLENGTH - 5) + 0 > 64) exit 1
    }
    END { if (!found) exit 1 }
' "$work/wave64q.c"
echo 'PASS 250-arm match and sibling scopes on native and JS with small C frames'
