#!/usr/bin/env python3
"""Generate rt_unicode_nfc_data.inc from the Unicode 18.0.0 UCD.

Pass a directory containing UnicodeData.txt and DerivedNormalizationProps.txt
from https://www.unicode.org/Public/18.0.0/ucd/ and license.txt from
https://www.unicode.org/license.txt. Redirect stdout to the .inc file.
"""

from pathlib import Path
import sys


def composition_exclusions(properties):
    excluded = set()
    for line in properties.splitlines():
        fields = line.partition("#")[0].split(";")
        if len(fields) < 2 or fields[1].strip() != "Full_Composition_Exclusion":
            continue
        first, _, last = fields[0].strip().partition("..")
        excluded.update(range(int(first, 16), int(last or first, 16) + 1))
    return excluded


def normalization_data(characters):
    classes = []
    decompositions = []
    for line in characters.splitlines():
        code, _, _, ccc, _, mapping, *_ = line.split(";")
        cp = int(code, 16)
        if ccc != "0":
            combining = int(ccc)
            if classes and classes[-1][1:] == (cp - 1, combining):
                classes[-1] = (classes[-1][0], cp, combining)
            else:
                classes.append((cp, cp, combining))
        if mapping and not mapping.startswith("<"):
            parts = [int(part, 16) for part in mapping.split()]
            assert len(parts) in (1, 2)
            decompositions.append((cp, parts[0], parts[1] if len(parts) == 2 else 0))
    return classes, decompositions


def table(name, encoding, rows):
    print(f"\nstatic const {encoding} {name}[] = {{")
    for start in range(0, len(rows), 3):
        print("    " + " ".join(rows[start:start + 3]))
    print("};")


def main(directory):
    properties = (directory / "DerivedNormalizationProps.txt").read_text()
    assert properties.startswith("# DerivedNormalizationProps-18.0.0.txt")
    excluded = composition_exclusions(properties)
    classes, decompositions = normalization_data((directory / "UnicodeData.txt").read_text())
    compositions = sorted((a, b, cp) for cp, a, b in decompositions if b and cp not in excluded)

    print("/* Generated from Unicode 18.0.0 by gen_nfc_data.py.\n")
    print((directory / "license.txt").read_text().rstrip())
    print("*/")
    table("nfc_classes", "NfcClass", [f"{{0x{a:X}, 0x{b:X}, {c}}}," for a, b, c in classes])
    table("nfc_decompositions", "NfcDecomposition", [
        f"{{0x{cp:X}, 0x{a:X}, 0x{b:X}}}," for cp, a, b in decompositions
    ])
    table("nfc_compositions", "NfcComposition", [
        f"{{0x{(a << 21) | b:X}ULL, 0x{cp:X}}}," for a, b, cp in compositions
    ])


if __name__ == "__main__":
    main(Path(sys.argv[1]))
