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
"$tool" test libraries/packages/gpui --filter audit_div_scroll
"$tool" test libraries/packages/gpui --filter audit_wave15_2b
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
import std::encoding

struct Sample {}

impl gpui::Render for Sample
  fn render(self, cx: gpui::Context) -> gpui::AnyElement
    let red = gpui::linear_color_stop(gpui::hsla(0.0, 1.0, 0.5, 1.0), 0.25)
    let blue = gpui::linear_color_stop(gpui::hsla(2.0 / 3.0, 1.0, 0.5, 1.0), 0.75)
    let gradient = gpui::div().absolute().left_0().top_0().size(40.0).rounded_t(gpui::px(10.0))
      .bg(gpui::linear_gradient(90.0, red, blue))
    let under = gpui::div().absolute().left(gpui::px(5.0)).top(gpui::px(6.0)).size(10.0).bg(gpui::rgb(255, 0, 0))
    let nested = gpui::div().absolute().right_0().top_0().size(12.0).rounded_clip(gpui::px(5.0))
      .child(gpui::div().size_full().bg(gpui::rgb(0, 0, 255)))
    let over = gpui::div().absolute().right_0().bottom_0().size(10.0).bg(gpui::rgb(255, 0, 0))
    let clip = gpui::div().absolute().right_0().top_0().size(40.0).rounded_clip(gpui::px(10.0)).squircle(gpui::px(10.0))
      .child(gpui::div().size_full().bg(gpui::rgb(0, 255, 0)))
      .child(under).child(nested).child(over)
    gpui::div().bg(gpui::Rgba::black()).child(gradient).child(clip).into_any_element()

struct FixtureAssets {}

impl gpui::AssetSource for FixtureAssets
  fn list(self, prefix: gpui::SharedUri) -> Result<List<gpui::SharedUri>, String>
    Ok([])

  fn load(self, path: gpui::SharedUri) -> Result<Option<Bytes>, String>
    let body = match path
      "icons/masked.svg" =>
        "<defs><mask id='hole' maskUnits='userSpaceOnUse'><rect width='24' height='24' fill='white'/><circle cx='12' cy='12' r='4' fill='black'/></mask></defs><g mask='url(#hole)' transform='translate(2 0)'><rect x='2' y='4' width='16' height='16' rx='2'/></g>"
      "icons/arc.svg" =>
        "<path d='M12 3 A9 9 0 1 1 12 21 a9 9 0 1 1 0-18z' fill='none' stroke='currentColor' stroke-width='2' stroke-linecap='round'/>"
      "icons/curves.svg" =>
        "<g transform='translate(24 24) rotate(180)' style='fill:none; stroke:#111; stroke-width:2; stroke-linejoin:round; stroke-linecap:round'><path d='M2 6 C4 0 8 0 10 6 S16 12 18 6 M2 17 q3 -6 6 0 t6 0 T20 17'/></g>"
      "icons/shapes.svg" =>
        "<g fill='none' stroke='#333' stroke-width='2' stroke-linejoin='bevel'><line x1='3' y1='5' x2='20' y2='5'/><polyline points='3,11 8,13 13,11 20,13'/></g><polygon points='3,18 20,18 12,23'/>"
      "icons/relative.svg" =>
        "<defs><mask id='half' maskContentUnits='objectBoundingBox' style='mask-type:alpha'><rect width='.5' height='1' fill='black'/></mask></defs><path d='M4 4h16V20H4v-4l0-12Z' mask='url(#half)'/>"
      _ => return Ok(None)
    Ok(Some(bytes("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24'>" + body + "</svg>")))

struct IconSample
  dark: Bool

fn fixture_value<T>(result: Result<T, String>) -> T
  match result
    Ok(value) => value
    Err(reason) => panic(reason)

impl gpui::Render for IconSample
  fn render(self, cx: gpui::Context) -> gpui::AnyElement
    let pattern = if self.dark { "28323eff2b3541ff2c3642ff29333fff" } else { "eee7d9fff3ede1fff4eee2fff0e9dcff" }
    let tile = fixture_value(gpui::RenderImage::new(2, 2, fixture_value(encoding::hex_decode(pattern))))
    let canvas = gpui::canvas(|area| [area.paint_tiled_image(area.bounds, tile)])
      .size(gpui::px(272.0), gpui::px(96.0))
    let ink = if self.dark { gpui::rgb(149, 201, 255) } else { gpui::rgb(29, 79, 153) }
    let row = gpui::div().flex().gap(16.0).child(
        gpui::svg().path("icons/masked.svg").text_color(ink)).child(
        gpui::svg().path("icons/arc.svg").text_color(ink)).child(
        gpui::svg().path("icons/curves.svg").text_color(ink)).child(
        gpui::svg().path("icons/shapes.svg").text_color(ink)).child(
        gpui::svg().path("icons/relative.svg").text_color(ink)).child(
        gpui::svg().path("icons/shapes.svg").text_color(gpui::rgba(0, 0, 0, 0)))
    let overlay = gpui::div().absolute().left_0().top_0().size_full().flex().flex_col()
      .justify_center().items_center().child(row)
    gpui::div().size_full().child(canvas).child(overlay).into_any_element()

struct ImageSample {}

impl gpui::Render for ImageSample
  fn render(self, cx: gpui::Context) -> gpui::AnyElement
    let pixels = fixture_value(encoding::hex_decode("ff0000ff00ff00ff0000ff80ffffffff"))
    let image = fixture_value(gpui::RenderImage::new(2, 2, pixels))
    assert(image.as_bytes() == pixels)
    gpui::div().bg(gpui::Rgba::black()).child(gpui::image(image).size(gpui::px(80.0), gpui::px(40.0))).into_any_element()

fn main() -> Unit
  let result = match env::get("INSTAR_ICON_MODE")
    Some("image") => gpui::app(ImageSample {}).run(gpui::window_options("Image", 80, 40))
    Some(mode) =>
      gpui::app(IconSample { dark: mode == "dark" }).with_assets(FixtureAssets {})
        .run(gpui::window_options("Icons", 272, 96).unified_titlebar(true))
    None => gpui::app(Sample {}).run(gpui::window_options("Paint", 80, 40))
  match result
    Ok(_) => ()
    Err(reason) => panic(reason)
INSTAR
"$tool" pkg sync "$work/paint"
"$tool" build "$work/paint" -o "$work/paint-demo"
"$tool" ui shot "$work/paint-demo" --out "$work/paint.png"
INSTAR_ICON_MODE=light "$tool" ui shot "$work/paint-demo" --scale 2 --out "$work/icon-light.png"
INSTAR_ICON_MODE=dark "$tool" ui shot "$work/paint-demo" --scale 2 --out "$work/icon-dark.png"
INSTAR_ICON_MODE=image "$tool" ui shot "$work/paint-demo" --out "$work/image.png"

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
assert 182 <= r <= 188 and g <= 1 and 188 <= b <= 194 and a == 255
assert paint(35, 20) == (0, 0, 255, 255)
assert paint(40, 0) == (0, 0, 0, 255)
assert paint(42, 2) == (0, 255, 0, 255)
r, g, b, a = paint(41, 1)
assert r == b == 0 and 0 < g < 255 and a == 255
assert paint(60, 20) == (0, 255, 0, 255)
assert paint(48, 8) == (255, 0, 0, 255)
assert paint(72, 6) == (0, 0, 255, 255)
assert paint(72, 34) == (255, 0, 0, 255)
assert paint(79, 39) == (0, 0, 0, 255)
_, image = capture("image", 80, 40)
assert image(4, 4) == (0, 0, 0, 255)
assert image(24, 4) == (255, 0, 0, 255)
assert image(55, 4) == (0, 255, 0, 255)
# The antialiased boundary filters the encoded image samples before they
# enter the linear-light compositor. The old linear sampler made it too bright.
r, g, b, a = image(39, 4)
assert 131 <= r <= 137 and 118 <= g <= 124 and b == 0 and a == 255, image(39, 4)
assert image(24, 35) == (0, 0, 188, 255)
assert image(55, 35) == (255, 255, 255, 255)
for theme, ink, tile in [
    ("light", (29, 79, 153, 255), [(238, 231, 217, 255), (243, 237, 225, 255),
                                  (244, 238, 226, 255), (240, 233, 220, 255)]),
    ("dark", (149, 201, 255, 255), [(40, 50, 62, 255), (43, 53, 65, 255),
                                   (44, 54, 66, 255), (41, 51, 63, 255)]),
]:
    _, icon = capture("icon-" + theme, 544, 192)

    def grain(x, y):
        return tile[(y // 2 % 2) * 2 + (x // 2 % 2)]

    for x, y in [(0, 0), (1, 1), (2, 0), (0, 2), (2, 2), (5, 7), (542, 190)]:
        assert icon(x, y) == grain(x, y), (theme, "tile", x, y, icon(x, y), grain(x, y))

    # The centered row starts at (24, 36). Pixel positions below are in device pixels.
    def local(x, y, index=0):
        return (2 * (24 + index * 40 + x), 2 * (36 + y))

    for x, y, index in [(6, 12, 0), (12, 3, 1), (11, 5, 3), (10, 20, 3), (8, 10, 4)]:
        pos = local(x, y, index)
        assert icon(*pos) == ink, (theme, "ink", pos, icon(*pos), ink)
    for x, y, index in [(14, 12, 0), (12, 12, 1), (16, 10, 4), (11, 5, 5)]:
        pos = local(x, y, index)
        assert icon(*pos) == grain(*pos), (theme, "hole", pos, icon(*pos), grain(*pos))
    assert sum(icon(x, y) == ink for x in range(208, 256) for y in range(72, 120)) > 40

print("PASS GPUI pixel goldens, glyphs, clipping, focus, shortcut actions, theme, gradients, Retina SVGs, RGBA images and tiles")
PY

if [ -n "${INSTAR_GPUI_CAPTURE_DIR:-}" ]; then
    cp "$work/icon-light.png" "$work/icon-dark.png" "$INSTAR_GPUI_CAPTURE_DIR/"
fi
