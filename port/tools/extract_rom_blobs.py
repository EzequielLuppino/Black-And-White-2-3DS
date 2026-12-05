#!/usr/bin/env python3
"""Write the DSP program images the TwlSDK sources embed, from the player's ROM.

lib/twl/src/dsp/dsp_g711_image.c and dsp_graphics_image.c include
rom/dsp/dsp_g711_image.inc and rom/dsp/dsp_graphics_image.inc, which the
matching build generates from the extracted arm9i image (configure.py's
ROM_BLOBS). The port has no extracted modules, so this reads the same bytes
from the ROM itself: the arm9i image starts at the header's arm9iRomOffset
(offset 0x1c0), and the two arrays are at their symbols' addresses in
ltd_autoload_0, whose base is 0x02700000.

Without a ROM, --zeros writes zeros of the same sizes, which compile the same
(the camera overlay's DSP calls then play silence).

    extract_rom_blobs.py --rom pokeblack2_us.nds port/build/3ds/gen
    extract_rom_blobs.py --zeros port/build/3ds/gen
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "builder"))
import verify_rom

# ltd_autoload_0's base address, and the two arrays' addresses and sizes in it
# (config/b2_us/arm9/ltd_autoload_0/symbols.txt)
LTD_AUTOLOAD_0_BASE = 0x02700000
IMAGES = {
    "rom/dsp/dsp_g711_image.inc": (0x02707FCC, 159005),
    "rom/dsp/dsp_graphics_image.inc": (0x0272ECEC, 231316),
}
BYTES_PER_LINE = 16


def u32(data: bytes, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


def initializer(data: bytes) -> str:
    """The bytes as the lines of an array initializer, without its braces."""
    return "".join(", ".join(f"0x{b:02X}" for b in data[i:i + BYTES_PER_LINE]) + ",\n"
                   for i in range(0, len(data), BYTES_PER_LINE))


def write(path: Path, text: str) -> None:
    """Writes the file only if it changes, so that a rebuild leaves its users alone."""
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() or path.read_text() != text:
        path.write_text(text)


def arm9i_image(rom: bytes) -> bytes:
    """The ROM's arm9i image, from the DSi header's arm9iRomOffset and size."""
    if not rom[0x12] & 2:
        raise ValueError("Not a DSi-enhanced ROM: no arm9i image")
    offset, size = u32(rom, 0x1C0), u32(rom, 0x1C0 + 0xC)
    if not size or offset < 0x200 or offset + size > len(rom):
        raise ValueError("Invalid arm9i bounds")
    return rom[offset:offset + size]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--rom", type=Path, help="your own verified Black 2 or White 2 .nds")
    source.add_argument("--zeros", action="store_true", help="write zeros instead (no ROM)")
    parser.add_argument("output", type=Path, help="the generated include directory, such as port/build/3ds/gen")
    args = parser.parse_args()
    output = args.output.resolve()
    try:
        image = None
        if args.rom is not None:
            rom = args.rom.read_bytes()
            digest = verify_rom.sha1_of(args.rom)
            if digest not in verify_rom.SUPPORTED:
                raise ValueError(f"Unsupported ROM: SHA-1 {digest}")
            image = arm9i_image(rom)
        for relative, (address, size) in IMAGES.items():
            if image is None:
                data = bytes(size)
            else:
                start = address - LTD_AUTOLOAD_0_BASE
                data = image[start:start + size]
                if len(data) != size:
                    raise ValueError(f"{relative}: {size:#x} bytes at {address:#010x} lie outside arm9i")
            write(output / relative, initializer(data))
    except (OSError, ValueError) as exc:
        parser.exit(1, f"Extraction failed: {exc}\n")
    print(f"Wrote the DSP images in {output / 'rom' / 'dsp'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
