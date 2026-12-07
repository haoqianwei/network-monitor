"""Encode the display host test's RGB frames as PNGs."""

import struct
import sys
import zlib
from pathlib import Path


def chunk(kind, payload):
    return struct.pack(">I", len(payload)) + kind + payload + struct.pack(
        ">I", zlib.crc32(kind + payload)
    )


def main(source, destination):
    destination.mkdir(parents=True, exist_ok=True)
    for frame in sorted(source.glob("*.ppm")):
        _, dimensions, _, pixels = frame.read_bytes().split(b"\n", 3)
        width, height = map(int, dimensions.split())
        stride = width * 3
        rows = b"".join(
            b"\x00" + pixels[offset : offset + stride]
            for offset in range(0, stride * height, stride)
        )
        png = b"\x89PNG\r\n\x1a\n" + chunk(
            b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
        )
        png += chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")
        (destination / frame.with_suffix(".png").name).write_bytes(png)


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
