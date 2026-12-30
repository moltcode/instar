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

mkdir -p "$work/paint/src"
cat > "$work/paint/instar.toml" <<'MANIFEST'
[package]
name = "gpui_paint"
version = "0.1.0"

[dependencies]
gpui = { path = "../../../libraries/packages/gpui" }
ui = { path = "../../../libraries/packages/ui" }
MANIFEST
cat > "$work/paint/src/main.ins" <<'INSTAR'
import gpui

struct Sample {}

impl gpui::Render for Sample
  fn render(self, cx: gpui::Context) -> gpui::AnyElement
    let red = gpui::linear_color_stop(gpui::hsla(0.0, 1.0, 0.5, 1.0), 0.25)
    let blue = gpui::linear_color_stop(gpui::hsla(2.0 / 3.0, 1.0, 0.5, 1.0), 0.75)
    let gradient = gpui::div().absolute().left_0().top_0().size(40.0).rounded_t(gpui::px(10.0))
      .bg(gpui::linear_gradient(90.0, red, blue))
    let clip = gpui::div().absolute().right_0().top_0().size(40.0).rounded_clip(gpui::px(10.0))
      .child(gpui::div().size_full().bg(gpui::rgb(0, 255, 0)))
    gpui::div().bg(gpui::Rgba::black()).child(gradient).child(clip).into_any_element()

fn main() -> Unit
  match gpui::app(Sample {}).run(gpui::window_options("Paint", 80, 40))
    Ok(_) => ()
    Err(reason) => panic(reason)
INSTAR
"$tool" pkg sync "$work/paint"
"$tool" build "$work/paint" -o "$work/paint-demo"
"$tool" ui shot "$work/paint-demo" --out "$work/paint.png"

python3 - "$work" <<'PY'
import json
from pathlib import Path
import struct
import sys
import zlib

root = Path(sys.argv[1])


def capture(name, width=720, height=356):
    data = (root / (name + ".png")).read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    at, chunks = 8, []
    while at < len(data):
        size, tag = struct.unpack_from(">I4s", data, at)
        body = data[at + 8:at + 8 + size]
        if tag == b"IHDR":
            assert struct.unpack(">IIBBBBB", body) == (width, height, 8, 6, 0, 0, 0)
        elif tag == b"IDAT":
            chunks.append(body)
        at += 12 + size
    raw = zlib.decompress(b"".join(chunks))
    stride = width * 4 + 1
    assert len(raw) == stride * height
    assert all(raw[y * stride] == 0 for y in range(height))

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
_, paint = capture("paint", 80, 40)
assert paint(0, 0) == (0, 0, 0, 255)
assert paint(0, 39) == (255, 0, 0, 255)
assert paint(4, 20) == (255, 0, 0, 255)
r, g, b, a = paint(20, 20)
assert 115 <= r <= 132 and g == 0 and 123 <= b <= 140 and a == 255
assert paint(35, 20) == (0, 0, 255, 255)
assert paint(40, 0) == (0, 0, 0, 255)
assert paint(60, 20) == (0, 255, 0, 255)
print("PASS GPUI pixel goldens, glyphs, clipping, focus, shortcut actions, theme and gradients")
PY
