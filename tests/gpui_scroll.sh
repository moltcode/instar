#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d "${TMPDIR:-/tmp}/instar-scroll.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
./instar pkg sync tests/gpui_scroll
./instar build --release tests/gpui_scroll -o "$work/scroll"
case "$(uname -s)" in
    Darwin) INSTAR_UI_BENCH=1 caffeinate -dimsu "$work/scroll" ;;
    Linux)
        export INSTAR_UI_BENCH=1 INSTAR_UI_PROFILE=1
        if [ -n "${DISPLAY:-}" ]; then
            timeout 45s "$work/scroll"
        else
            xvfb-run -a -s '-screen 0 1024x768x24' timeout 45s "$work/scroll"
        fi
        ;;
    *) echo "The GPUI scrolling benchmark requires macOS or Linux" >&2; exit 1 ;;
esac
