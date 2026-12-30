#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tool="$PWD/instar"
demo=examples/gpui_demo
work=$(mktemp -d "$PWD/bin/gpui-core.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

"$tool" pkg sync "$demo"
"$tool" test "$demo"
"$tool" build "$demo" -o "$work/demo"
"$tool" ui shot "$work/demo" --out "$work/light.png" --layout "$work/light.json"
"$tool" ui shot "$work/demo" --out "$work/repeat.png"
"$tool" ui shot "$work/demo" --input counter=return --out "$work/count.png" --layout "$work/count.json"
"$tool" ui shot "$work/demo" --input counter=return --click activity --input activity=return --click theme \
    --out "$work/dark.png" --layout "$work/dark.json"

python3 - "$work" <<'PY'
import json
from pathlib import Path
import struct
import sys
import zlib

root = Path(sys.argv[1])


def capture(name):
    data = (root / (name + ".png")).read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    at, chunks = 8, []
    while at < len(data):
        size, tag = struct.unpack_from(">I4s", data, at)
        body = data[at + 8:at + 8 + size]
        if tag == b"IHDR":
            assert struct.unpack(">IIBBBBB", body) == (720, 356, 8, 6, 0, 0, 0)
        elif tag == b"IDAT":
            chunks.append(body)
        at += 12 + size
    raw = zlib.decompress(b"".join(chunks))
    stride = 720 * 4 + 1
    assert len(raw) == stride * 356
    assert all(raw[y * stride] == 0 for y in range(356))

    def pixel(x, y):
        i = y * stride + 1 + x * 4
        return tuple(raw[i:i + 4])

    return raw, pixel


def layout(name, focus, revision, count, theme):
    value = json.loads((root / (name + ".json")).read_text())
    assert (value["width"], value["height"], value["focus"], value["revision"]) == (720, 356, focus, revision)
    text = {node["text"] for node in value["nodes"]}
    assert {str(count), f"{count} recorded", theme} <= text
    boxes = {node["id"]: node for node in value["nodes"] if node["id"]}
    assert boxes["counter"]["w"] == boxes["activity"]["w"] == 245
    assert boxes["activity-log"]["y"] + boxes["activity-log"]["h"] == 201


layout("light", "", 0, 0, "Use dark theme")
layout("count", "counter", 2, 1, "Use dark theme")
layout("dark", "activity", 5, 0, "Use light theme")

light_raw, light = capture("light")
repeat_raw, _ = capture("repeat")
_, count = capture("count")
_, dark = capture("dark")
assert light_raw == repeat_raw
# Flat fills and the center of each focus border are stable across Metal and Cairo.
assert light(2, 2) == (233, 238, 247, 255)
assert dark(2, 2) == (21, 27, 41, 255)
assert light(100, 320) == (248, 250, 254, 255)
assert dark(100, 320) == (29, 37, 54, 255)
assert light(240, 69) == (190, 203, 224, 255)
assert count(240, 69) == (35, 99, 211, 255)
assert dark(240, 69) == (69, 84, 113, 255)
assert dark(520, 69) == (125, 179, 255, 255)
# The SVG and the canvas both reach the native target, with distinct pixels.
assert light(204, 313) == (50, 107, 199, 255)
assert light(246, 320) == (35, 99, 211, 255)
assert dark(246, 320) == (125, 179, 255, 255)
# The colored rectangle inside the scroll view continues up to its clip edge.
assert light(520, 200) == (35, 99, 211, 255)
assert light(520, 201) == (255, 255, 255, 255)
assert dark(520, 200) == (125, 179, 255, 255)
assert dark(520, 201) == (35, 45, 65, 255)
# Text rasterizers can disagree on antialiasing. Require glyph ink and a visible count change.
counter = [(x, y) for x in range(215, 250) for y in range(130, 166)]
assert sum(light(x, y)[0] < 128 for x, y in counter) > 40
assert sum(light(x, y) != count(x, y) for x, y in counter) > 40
print("PASS GPUI pixel goldens, glyphs, clipping, focus, shortcut actions and theme")
PY
