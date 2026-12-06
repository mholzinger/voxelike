#!/usr/bin/env python3
"""Pack the graveyard's headless ares captures into 32X indexed frames.

Build with GRAVEYARD_CAPTURE=1, then start a run and press Z. The capture
build holds each pose for 18 refreshes. Capture 75 PNGs near the end of each
hold and name them 0.png through 74.png. Pass that directory to this tool.
"""

import argparse
import struct
from pathlib import Path

from PIL import Image


def bake(directory, output):
    # The default NTSC ares capture has four horizontal samples per 32X
    # pixel. The WIDE line table repeats each source row twice.
    palette = [0, 0]
    indices = {0: 1}
    frames = bytearray()
    for number in range(75):
        with Image.open(directory / f"{number}.png") as source:
            if source.size != (1415, 243):
                raise ValueError(f"Frame {number} has unexpected dimensions {source.size}")
            pixels = source.convert("RGB").load()
            for y in range(112):
                for x in range(320):
                    r, g, b = (channel >> 3 for channel in pixels[66 + x * 4, 11 + y * 2])
                    colour = r | g << 5 | b << 10
                    if colour not in indices:
                        indices[colour] = len(palette)
                        palette.append(colour)
                    frames.append(indices[colour])
    palette.extend([0] * (256 - len(palette)))
    output.write_bytes(struct.pack(">256H", *palette) + frames)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("captures", type=Path)
    parser.add_argument("output", type=Path, default=Path("models/graveyard.frames"), nargs="?")
    args = parser.parse_args()
    bake(args.captures, args.output)
