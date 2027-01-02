#!/usr/bin/env python3
"""Regenerate the checked-in Vulkan shaders with glslangValidator and spirv-val."""
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory

native = Path(__file__).resolve().parent
header = [
    "/* Generated from vk_ui.vert and vk_ui.frag by python3 vk_shaders.py. */",
    "#ifndef INSTAR_VK_SHADERS_H",
    "#define INSTAR_VK_SHADERS_H",
    "",
    "#include <stdint.h>",
]
with TemporaryDirectory() as work:
    for stage in ("vert", "frag"):
        output = Path(work) / f"{stage}.spv"
        subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.0", "-Os",
                        "-o", output, native / f"vk_ui.{stage}"], check=True)
        subprocess.run(["spirv-val", "--target-env", "vulkan1.0", output], check=True)
        words = [word for (word,) in struct.iter_unpack("<I", output.read_bytes())]
        header.extend(("", f"static const uint32_t vk_ui_{stage}[] = {{"))
        for i in range(0, len(words), 8):
            header.append("    " + ", ".join(f"0x{word:08x}" for word in words[i:i + 8]) + ",")
        header.append("};")
header.extend(("", "#endif", ""))
(native / "vk_shaders.h").write_text("\n".join(header))
