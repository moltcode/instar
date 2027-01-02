#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
if [ "$(uname -s)" != Darwin ]; then
    echo "The GPUI scrolling benchmark requires macOS" >&2
    exit 1
fi
work=$(mktemp -d "${TMPDIR:-/tmp}/instar-scroll.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
./instar pkg sync tests/gpui_scroll
./instar build --release tests/gpui_scroll -o "$work/scroll"
INSTAR_UI_BENCH=1 caffeinate -dimsu "$work/scroll"
