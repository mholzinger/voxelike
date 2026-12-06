#!/usr/bin/env python3
"""Pack the Mega Drive font into one-bit glyphs for the 32X text plane."""
import re
import sys
from pathlib import Path

words = re.findall(r"\.long\s+0x([0-9a-fA-F]{8})", Path(sys.argv[1]).read_text())
if len(words) < 96 * 8:
    raise ValueError("Expected 96 eight-row font glyphs")
rows = [sum(1 << (7 - x) for x, pixel in enumerate(word) if pixel != "0")
        for word in words[:96 * 8]]
glyphs = ["    {" + ", ".join(f"0x{row:02x}" for row in rows[i:i + 8]) + "},"
          for i in range(0, len(rows), 8)]
Path(sys.argv[2]).write_text(
    "static const uint8_t text_glyphs[96][8] = {\n" + "\n".join(glyphs) + "\n};\n"
)
