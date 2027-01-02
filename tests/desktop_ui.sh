#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tool="$PWD/instar"
work=$(mktemp -d "$PWD/bin/desktop-ui.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

"$tool" pkg sync examples/desktop_app
"$tool" test examples/desktop_app
"$tool" build examples/desktop_app -o "$work/app"
"$work/app" --capture "$work/light.png"
"$work/app" --capture "$work/repeat.png"
"$work/app" --capture-demo "$work/dark.png"
"$work/app" --capture-2x "$work/retina.png"

fixture="$work/fixture"
mkdir -p "$fixture/src"
cat > "$fixture/instar.toml" <<'TOML'
[dependencies]
ui = { path = "../../../libraries/packages/ui" }
TOML
cat > "$fixture/src/main.ins" <<'INS'
import ui

fn main() -> Unit
  let picture = ui::col([
    ui::col([]).h(28).bg(ui::rgb(242, 221, 178)).radius(8)
      .border(2, ui::rgb(164, 45, 49)).shadow(6, ui::rgba(0, 0, 0, 128)),
    ui::scroll("clip", ui::col([
      ui::text("Glyph").h(24).p(2).fg(ui::rgb(23, 33, 53)),
      ui::col([]).h(50).bg(ui::rgb(40, 155, 87)),
    ])).h(32),
  ]).p(12).gap(14).bg(ui::rgb(255, 255, 255))
  let drawn = ui::frame(picture, 96, 100, ui::interaction())
  match ui::capture(args()[1], 96, 100, 1, drawn)
    Ok(_) => ()
    Err(message) => panic(message)
INS
"$tool" pkg sync "$fixture"
"$tool" build "$fixture" -o "$work/fixture-app"
"$work/fixture-app" "$work/shapes.png"

python3 - "$work" <<'PY'
from pathlib import Path
from struct import unpack
import sys
import zlib

root = Path(sys.argv[1])


def read(name, width, height):
    data = (root / (name + ".png")).read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    at = 8
    chunks = []
    while at < len(data):
        size, kind = unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + size]
        crc, = unpack(">I", data[at + 8 + size:at + 12 + size])
        assert crc == zlib.crc32(kind + body)
        at += size + 12
        if kind == b"IHDR":
            assert unpack(">IIBBBBB", body) == (width, height, 8, 6, 0, 0, 0)
        if kind == b"IDAT":
            chunks.append(body)
        if kind == b"IEND":
            assert at == len(data)
            break
    raw = zlib.decompress(b"".join(chunks))
    stride = width * 4 + 1
    assert len(raw) == stride * height
    assert all(raw[y * stride] == 0 for y in range(height))

    def pixel(x, y):
        i = y * stride + 1 + 4 * x
        return tuple(raw[i:i + 4])

    return raw, pixel


raw, light = read("light", 980, 640)
repeat, _ = read("repeat", 980, 640)
dark_raw, dark = read("dark", 980, 640)
_, retina = read("retina", 1960, 1280)
_, shapes = read("shapes", 96, 100)
assert raw == repeat
assert light(10, 620) == (236, 239, 248, 255)
assert dark(10, 620) == (27, 32, 46, 255)
assert retina(20, 1240) == light(10, 620)
assert light(700, 175) == (255, 255, 255, 255)
assert dark(700, 175) == (32, 38, 55, 255)
assert sum(raw[i:i + 4] != dark_raw[i:i + 4] for i in range(0, len(raw), 4)) > 450_000
assert shapes(40, 12) == (164, 45, 49, 255)
assert shapes(40, 20) == (242, 221, 178, 255)
assert shapes(12, 12) != shapes(40, 12)
assert 150 < shapes(40, 44)[0] < 251
assert shapes(40, 43)[0] < shapes(40, 44)[0] < shapes(40, 46)[0] < 255
assert shapes(32, 82) == (40, 155, 87, 255)
assert shapes(32, 86) == (255, 255, 255, 255)
assert sum(shapes(x, y)[0] < 128 for x in range(13, 57) for y in range(55, 77)) > 45
print("PASS desktop PNG pixels, deterministic capture, HiDPI, SDF shapes, clip and glyphs")
PY
