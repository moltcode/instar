#!/usr/bin/env python3
"""Embed the Metal source and the shared edge kernel for runtime compilation."""
import json
from pathlib import Path

native = Path(__file__).resolve().parent
kernel = (native / "edge_math.h").read_text().rstrip()
source = (native / "ui.metal").read_text().replace('#include "edge_math.h"', kernel)
lines = [json.dumps(line) for line in source.splitlines(keepends=True)]
header = "// Generated from ui.metal and edge_math.h by python3 metal_shaders.py.\n"
header += "static NSString *const uiShaders =\n    @" + "\n    ".join(lines) + ";\n"
(native / "shaders.h").write_text(header)
