#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tool="$PWD/instar"
work=$(mktemp -d "$PWD/bin/agent-tools.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

# 1. Incremental index test on a copied mini workspace
ws="$work/ws"
mkdir -p "$ws/apps/api/src" "$ws/packages/core/src" "$ws/packages/core/tests"
cat > "$ws/packages/core/src/core.ins" <<'INS'
// Core greeting helper
pub fn greet(name: String) -> String
  "hi " + name

pub fn greet_all(names: List<String>) -> String
  names.map(|n| greet(n)).join(", ")

pub struct Greeting
  message: String

pub type Tone
  Warm
  Brief

pub actor greeter(count: Int) receives Tone
  receive
    Warm => greeter(count + 1)
    Brief => greeter(count)

pub service clock(tick: Int)
  call now() -> Int
    tick

pub fn doc_probe() -> Int
  42
INS
cat > "$ws/packages/core/src/extra.ins" <<'INS'
// Mentions greet in documentation only
pub fn helper_sub_greet_note() -> Int
  1

pub fn mention_in_sig(greet_label: String) -> String
  greet_label
INS
cat > "$ws/packages/core/tests/core.ins" <<'INS'
import core

test greet_works
  assert(core::greet("Ada") == "hi Ada")
INS
cat > "$ws/apps/api/src/main.ins" <<'INS'
import core
import std::web
import std::sql

fn index_page() -> web::WebResponse
  web::text(200, core::greet("world"))

fn router() -> web::WebRouter
  web::router()
    |> web::add(web::route(web::WebMethod::WebGet, "/greet", |_req| index_page()))

fn main() -> Unit
  print(core::greet("cli"))
INS

"$tool" index "$ws" --json > "$work/idx1.json"
"$tool" index "$ws" --json > "$work/idx2.json"
python3 - "$work/idx1.json" "$work/idx2.json" <<'PY'
import json, sys
j1 = json.load(open(sys.argv[1]))
j2 = json.load(open(sys.argv[2]))
assert j1["files"] == 4 and j1["reindexed"] == 4 and j1["reused"] == 0, j1
assert j2["files"] == 4 and j2["reindexed"] == 0 and j2["reused"] == 4, j2
assert j1["routes"] >= 1, j1
PY

# Touch/update exactly 1 file (wait >1ms for distinct mtime_nsec on coarse FS)
sleep 0.05
printf '\n// updated\n' >> "$ws/packages/core/src/extra.ins"
"$tool" index "$ws" --json > "$work/idx3.json"
python3 - "$work/idx3.json" <<'PY'
import json, sys
j3 = json.load(open(sys.argv[1]))
assert j3["files"] == 4 and j3["reindexed"] == 1 and j3["reused"] == 3 and j3["removed"] == 0, j3
PY

# Remove a temp file and verify removal tracking
printf 'pub fn temp_fn() -> Int\n  7\n' > "$ws/packages/core/src/temp.ins"
"$tool" index "$ws" --json > "$work/idx4.json"
rm "$ws/packages/core/src/temp.ins"
"$tool" index "$ws" --json > "$work/idx5.json"
python3 - "$work/idx4.json" "$work/idx5.json" <<'PY'
import json, sys
j4 = json.load(open(sys.argv[1]))
j5 = json.load(open(sys.argv[2]))
assert j4["files"] == 5 and j4["reindexed"] == 1 and j4["reused"] == 4, j4
assert j5["files"] == 4 and j5["reindexed"] == 0 and j5["reused"] == 4 and j5["removed"] == 1, j5
PY

# Clean up the temp workspace index file on exit too
cache_file=$(python3 -c "import json; print(json.load(open('$work/idx1.json'))['cache'])")
trap 'rm -rf "$work" "$cache_file"' EXIT

# 2. Search ranking, --kind, --callers, --imports, --limit, --json
"$tool" search greet "$ws" --json > "$work/s_rank.json"
"$tool" search --kind actor greeter "$ws" --json > "$work/s_actor.json"
"$tool" search --kind service clock "$ws" --json > "$work/s_svc.json"
"$tool" search --kind struct Greeting "$ws" --json > "$work/s_struct.json"
"$tool" search --kind type Tone "$ws" --json > "$work/s_type.json"
"$tool" search --kind test greet_works "$ws" --json > "$work/s_test.json"
"$tool" search --callers greet "$ws" --json > "$work/s_callers.json"
"$tool" search --imports std::sql "$ws" --json > "$work/s_imports.json"
"$tool" search greet "$ws" --limit 2 --json > "$work/s_limit.json"
python3 - "$work" <<'PY'
import json, sys
from pathlib import Path
w = Path(sys.argv[1])

sr = json.loads((w / "s_rank.json").read_text())
names = [r["name"] for r in sr["results"]]
matches = [r["match"] for r in sr["results"]]
assert names[0] == "greet" and matches[0] == "exact", sr
assert names.index("greet_all") < names.index("helper_sub_greet_note"), sr
assert "prefix" in matches and "substr" in matches and "sig" in matches, sr
assert any(r["match"] in ("doc", "substr") and r["name"] == "helper_sub_greet_note" for r in sr["results"]), sr
assert sr["results"][0]["score"] >= sr["results"][-1]["score"], sr

for fname, want_kind, want_name in [
    ("s_actor.json", "actor", "greeter"),
    ("s_svc.json", "service", "clock"),
    ("s_struct.json", "struct", "Greeting"),
    ("s_type.json", "type", "Tone"),
    ("s_test.json", "test", "greet_works"),
]:
    data = json.loads((w / fname).read_text())
    assert data["total"] == 1 and data["results"][0]["kind"] == want_kind and data["results"][0]["name"] == want_name, (fname, data)

sc = json.loads((w / "s_callers.json").read_text())
caller_files = {(r["file"], r["in"]) for r in sc["results"]}
assert ("packages/core/src/core.ins", "greet_all") in caller_files, sc
assert ("apps/api/src/main.ins", "index_page") in caller_files, sc
assert ("apps/api/src/main.ins", "main") in caller_files, sc

si = json.loads((w / "s_imports.json").read_text())
assert si["total"] == 1 and si["results"][0]["file"] == "apps/api/src/main.ins" and si["results"][0]["name"] == "std::sql", si

sl = json.loads((w / "s_limit.json").read_text())
assert sl["shown"] == 2 and sl["total"] > 2 and len(sl["results"]) == 2, sl
PY

# Verify doc hit specifically with a query that only appears in a doc comment
printf '\n// quantum_zebra_marker helper\npub fn marker_fn() -> Int\n  9\n' >> "$ws/packages/core/src/extra.ins"
"$tool" search quantum_zebra_marker "$ws" --json > "$work/s_doc.json"
python3 - "$work/s_doc.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert d["total"] == 1 and d["results"][0]["match"] == "doc" and d["results"][0]["name"] == "marker_fn", d
PY

# 3. Map zoom-out -> outline -> symbol + token savings on examples/workspace_gateway and full repo
"$tool" map examples/workspace_gateway > "$work/map_gw.txt"
"$tool" map examples/workspace_gateway --json > "$work/map_gw.json"
"$tool" map . > "$work/map_repo.txt"
"$tool" map examples/workspace_gateway/apps/gateway/src/main.ins > "$work/outline_gw.txt"
"$tool" map --symbol gateway::dispatch examples/workspace_gateway > "$work/sym_gw.txt"
"$tool" map --symbol gateway::dispatch examples/workspace_gateway --json > "$work/sym_gw.json"
if "$tool" map --symbol does_not_exist_xyz examples/workspace_gateway >/dev/null 2>&1; then
    echo "FAIL: missing symbol should exit nonzero" >&2
    exit 1
fi

python3 - "$work" <<'PY'
import json, sys
from pathlib import Path
w = Path(sys.argv[1])
repo_root = Path(".").resolve()

map_gw = (w / "map_gw.txt").read_text()
map_repo = (w / "map_repo.txt").read_text()
outline = (w / "outline_gw.txt").read_text()
sym = (w / "sym_gw.txt").read_text()

assert len(map_gw.splitlines()) < 60, len(map_gw.splitlines())
assert len(map_repo.splitlines()) < 60, len(map_repo.splitlines())
assert "gateway" in map_gw and "models" in map_gw and "store" in map_gw and "procs" in map_gw
assert "RPC projects:ensure" in map_gw

mj = json.loads((w / "map_gw.json").read_text())
assert len(mj["packages"]) == 4 and len(mj["routes"]) == 4, mj

assert "(gateway, 78 lines)" in outline, outline
assert "L14-19 struct GatewayNode" in outline and "L18 db: SqlDb" in outline, outline
assert "L21-38 fn gateway::dispatch(" in outline, outline

sj = json.loads((w / "sym_gw.json").read_text())
assert len(sj["matches"]) == 1 and sj["matches"][0]["line"] == 21 and sj["matches"][0]["end_line"] == 38, sj
assert "fn gateway::dispatch(" in sym and "21| fn gateway::dispatch(" in sym, sym
assert "fn fn " not in sym, sym

# Token savings check (approx chars/4): full zoom-in workflow << reading all gateway files
raw_bytes = sum(p.stat().st_size for p in (repo_root / "examples/workspace_gateway").rglob("*.ins"))
zoom_bytes = len(map_gw) + len(outline) + len(sym)
savings_map = 1.0 - len(map_gw) / raw_bytes
savings_zoom = 1.0 - zoom_bytes / raw_bytes
assert savings_map > 0.85, f"map savings too small: {savings_map:.2%}"
assert savings_zoom > 0.65, f"zoom workflow savings too small: {savings_zoom:.2%}"
print(f"PASS index/map/search (map saves {savings_map:.1%}, zoom saves {savings_zoom:.1%}, repo map {len(map_repo.splitlines())} lines)")
PY

# 4. Headless UI shot: light, dark, resized, input + click + layout JSON
"$tool" ui shot examples/desktop_app --out "$work/light.png" --layout "$work/light.json" --width 800 --height 600
"$tool" ui shot examples/desktop_app --out "$work/dark.png" --layout "$work/dark.json" --width 800 --height 600 --dark --input "draft=Ship Wave 4.9" --click add
if "$tool" ui shot examples/desktop_app --out "$work/bad.png" --click no_such_control >/dev/null 2>&1; then
    echo "FAIL: missing UI target should exit nonzero" >&2
    exit 1
fi

python3 - "$work" <<'PY'
import json, sys, zlib
from pathlib import Path
from struct import unpack
w = Path(sys.argv[1])

def read_png(name, width, height):
    data = (w / name).read_bytes()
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
    def pixel(x, y):
        i = y * stride + 1 + 4 * x
        return tuple(raw[i:i + 4])
    return pixel

light_px = read_png("light.png", 800, 600)
dark_px = read_png("dark.png", 800, 600)
assert light_px(10, 580) == (236, 239, 248, 255), light_px(10, 580)
assert dark_px(10, 580) == (27, 32, 46, 255), dark_px(10, 580)

lj = json.loads((w / "light.json").read_text())
dj = json.loads((w / "dark.json").read_text())
assert lj["width"] == 800 and lj["height"] == 600
assert dj["width"] == 800 and dj["height"] == 600
req_keys = {"id", "kind", "x", "y", "w", "h", "text", "clickable"}
for n in lj["nodes"] + dj["nodes"]:
    assert req_keys.issubset(n.keys()), n
    assert n["w"] > 0 and n["h"] > 0, n

# Verify input+click created the new task and switched to Open tasks
assert any(n["id"] == "theme" and n["clickable"] and n["text"] == "Dark mode" for n in lj["nodes"])
assert any(n["id"] == "theme" and n["clickable"] and n["text"] == "Light mode" for n in dj["nodes"])
assert any(n["text"] == "Open tasks" for n in dj["nodes"]), [n["text"] for n in dj["nodes"] if n["text"]]
assert any(n["text"] == "Ship Wave 4.9" for n in dj["nodes"]), [n["text"] for n in dj["nodes"] if n["text"]]
assert any(n["id"] == "task-9" and n["clickable"] for n in dj["nodes"])
print("PASS ui shot PNG, dark theme, input+click state transition, and layout JSON")
PY
