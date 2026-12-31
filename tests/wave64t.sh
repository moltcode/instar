#!/bin/sh
set -eu
work=$1
node=$2

./instar test tests/wave64t.ins
cat tests/wave64t.ins > "$work/wave64t.ins"
printf '\nfn main() -> Unit { exercise_wave64t_try_closures(); }\n' >> "$work/wave64t.ins"
./instar build --target js "$work/wave64t.ins" -o "$work/wave64t.mjs"
"$node" "$work/wave64t.mjs"
./instar emit "$work/wave64t.ins" > "$work/wave64t.c"
"${CC:-cc}" -std=c11 -I. -O0 -Werror -Wframe-larger-than=49151 -c "$work/wave64t.c" -o "$work/wave64t.o"

cat > "$work/wave64t-not-wrapper.ins" <<'INSTAR'
fn main() -> Unit
  let g = || { let x = 1?; Some(x) }
  let _ = g()
INSTAR
cat > "$work/wave64t-mixed.ins" <<'INSTAR'
fn main() -> Unit
  let g = || {
    let x = Some(1)?
    let res: Result<Int, String> = Ok(x)
    res
  }
  let _ = g()
INSTAR
cat > "$work/wave64t-mixed-operand.ins" <<'INSTAR'
fn main() -> Unit
  let g = || {
    let x = Some(1)?
    let res: Result<Int, String> = Ok(x)
    let y = res?
    Some(y)
  }
  let _ = g()
INSTAR
cat > "$work/wave64t-error-type.ins" <<'INSTAR'
fn main() -> Unit
  let a: Result<Int, String> = Err("first")
  let b: Result<Int, Bool> = Err(false)
  let g = || { let x = a?; let y = b?; Ok(x + y) }
  let _ = g()
INSTAR
cat > "$work/wave64t-guard.ins" <<'INSTAR'
type Message { Item(Option<Int>) }
actor wait_item() receives Message {
  receive { Item(opt) if opt? == 1 => stop, _ => wait_item() }
}
fn main() -> Unit { () }
INSTAR
for name in not-wrapper mixed mixed-operand error-type guard; do
  case "$name" in
    not-wrapper|mixed-operand) diagnostic='L003 ? requires a matching Option or Result function' ;;
    mixed) diagnostic='L100 expected Option<' ;;
    error-type) diagnostic='L100 expected String, found Bool' ;;
    guard) diagnostic='L003 ? is not a guard' ;;
  esac
  source="$work/wave64t-$name.ins"
  if ./instar check "$source" > "$work/wave64t-error" 2>&1; then
    echo "expected native compilation to reject $name" >&2
    exit 1
  fi
  grep -F "$diagnostic" "$work/wave64t-error"
  if ./instar build --target js "$source" -o "$work/wave64t-invalid.mjs" > "$work/wave64t-error" 2>&1; then
    echo "expected JS compilation to reject $name" >&2
    exit 1
  fi
  grep -F "$diagnostic" "$work/wave64t-error"
done
echo 'PASS ? in inferred closures on native and JS with C frames below 48 KiB'
