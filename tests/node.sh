# Shared Node.js discovery for the browser target tests.
find_node() {
  if [ -n "${NODE:-}" ] && "$NODE" -v >/dev/null 2>&1; then
    printf '%s\n' "$NODE"
    return 0
  fi
  if command -v node >/dev/null 2>&1 && node -v >/dev/null 2>&1; then
    command -v node
    return 0
  fi
  old_ifs=$IFS
  IFS=:
  for dir in $PATH; do
    [ -n "$dir" ] || dir=.
    if [ -x "$dir/node" ] && "$dir/node" -v >/dev/null 2>&1; then
      IFS=$old_ifs
      printf '%s\n' "$dir/node"
      return 0
    fi
  done
  IFS=$old_ifs
  return 1
}
