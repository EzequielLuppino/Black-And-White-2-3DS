#!/usr/bin/env python3
"""Verify a Pokémon Black 2 / White 2 (USA) ROM dump by its SHA-1.

The digests are the ones the matching build is checked against (b2_us.sha1 and
w2_us.sha1 at the repository root). No ROM data is uploaded or changed.
"""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path

# Black 2 and White 2, USA, as the decompilation's b2_us.sha1 and w2_us.sha1
SUPPORTED = {
    "e51e6dfb8678a3d19dcd2a10691b96a569ca0abb": "Black 2 (USA)",
    "b5d7490be7b415b8f1e672a53e978a9cc667e56a": "White 2 (USA)",
}


def sha1_of(path: Path) -> str:
    digest = hashlib.sha1()
    with Path(path).open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rom", type=Path, help="Your own Black 2 or White 2 .nds")
    args = parser.parse_args()
    try:
        digest = sha1_of(args.rom)
    except OSError as exc:
        parser.exit(1, f"Cannot read the ROM: {exc}\n")
    name = SUPPORTED.get(digest)
    if name is None:
        parser.exit(1, f"Unsupported ROM: SHA-1 {digest}\n"
                       "Supported: Black 2 (USA) and White 2 (USA)\n")
    print(f"{args.rom}: {name}, SHA-1 {digest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
