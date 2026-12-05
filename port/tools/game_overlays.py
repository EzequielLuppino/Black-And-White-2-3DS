#!/usr/bin/env python3
"""Give each game overlay its own data sections, and write the overlay table.

On the DS an overlay is loaded from the cartridge when it is needed, over
whatever was there before: its initialised data gets its initial values back
and its zero-initialised data is cleared. The port links every overlay into
the program, so it does that reset itself (port/nitro/src/port_overlay.c).
For that it needs each overlay's data in a place of its own.

The config's delinks files say which sources make up each overlay and which
sections it has. The game build renames the objects' .data and .bss sections
to ovl_data_<id> and ovl_bss_<id>, so the linker gathers each overlay's data
and defines __start_/__stop_ symbols around it; this tool writes the table of
those bounds, in overlay-ID order, for the program to pass to
NitroPort_SetOverlays, and a make fragment that tells the object rule which
overlay a source belongs to.

    game_overlays.py table   config/b2_us/arm9/overlays  port/build/3ds/game/gen
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

# DS Protect's copy in overlay 337 is replaced by the port's own C entry
# points (port/game/src/port_dsprot.c): its sources are not built, so it has
# no data to reset. Overlay 165 keeps the Pokélist's own sources and data; only
# the DS Protect sources that the delinks list after them are left out.
PORT_REPLACED_OVERLAYS = {337}

REGION_MAIN = "NITRO_PORT_OVERLAY_MAIN"
REGION_ITCM = "NITRO_PORT_OVERLAY_ITCM"
REGION_DTCM = "NITRO_PORT_OVERLAY_DTCM"

TEXT_LINE = re.compile(r"^\s*\.text\s+start:0x([0-9a-fA-F]+)")
SECTION_LINE = re.compile(r"^\s*\.(data|bss)\s+start:0x([0-9a-fA-F]+)\s+end:0x([0-9a-fA-F]+)")
SOURCE_LINE = re.compile(r"^(src|lib)/\S+\.c:$")


def region_of(address: int) -> str:
    if 0x01000000 <= address < 0x02000000:
        return REGION_ITCM
    if 0x027E0000 <= address < 0x027E4000:
        return REGION_DTCM
    return REGION_MAIN


def read_overlay(directory: Path) -> dict:
    overlay_id = int(directory.name[2:])
    text = (directory / "delinks.txt").read_text()
    text_start = None
    has_data = False
    has_bss = False
    sources: list[str] = []

    for line in text.splitlines():
        if text_start is None:
            match = TEXT_LINE.match(line)
            if match:
                text_start = int(match.group(1), 16)
        match = SECTION_LINE.match(line)
        if match:
            # A section whose start and end are the same has no content, and
            # no object will make it: the table leaves it out.
            if int(match.group(3), 16) > int(match.group(2), 16):
                if match.group(1) == "data":
                    has_data = True
                else:
                    has_bss = True
        if SOURCE_LINE.match(line):
            sources.append(line[:-1])

    if overlay_id in PORT_REPLACED_OVERLAYS:
        has_data = False
        has_bss = False

    # An overlay with no code has no .text line at all; it may still have data
    return {
        "id": overlay_id,
        "name": directory.name,
        "region": region_of(text_start) if text_start is not None else REGION_MAIN,
        "sources": sources,
        "has_data": has_data,
        "has_bss": has_bss,
    }


def render_table(overlays: list[dict]) -> str:
    lines = [
        "/*",
        " * The game's overlays, for NitroPort_SetOverlays.",
        " *",
        " * Written by port/tools/game_overlays.py from the config's delinks",
        " * files: each overlay's data and bss sections, which the game build",
        " * renamed to ovl_data_<id> and ovl_bss_<id>, are bounded by the",
        " * linker's __start_/__stop_ symbols. Generated: do not edit.",
        " */",
        '#include <nitro.h>',
        '#include <nitro_port.h>',
        "",
        f"#define OVERLAY_COUNT {len(overlays)}",
        "",
        "/* The bounds of each overlay's data, which the linker defines for the",
        " * sections the game build renamed. */",
    ]
    for o in overlays:
        if o["has_data"]:
            lines.append(f'extern u8 __start_ovl_data_{o["id"]}[];')
            lines.append(f'extern u8 __stop_ovl_data_{o["id"]}[];')
        if o["has_bss"]:
            lines.append(f'extern u8 __start_ovl_bss_{o["id"]}[];')
            lines.append(f'extern u8 __stop_ovl_bss_{o["id"]}[];')
    lines += [
        "",
        "static const NitroPortOverlay sOverlays[OVERLAY_COUNT] = {",
    ]
    for o in overlays:
        name = o["name"]
        data = (
            f'(u8 *)__start_ovl_data_{o["id"]}, (u8 *)__stop_ovl_data_{o["id"]}'
            if o["has_data"]
            else "NULL, NULL"
        )
        bss = (
            f'(u8 *)__start_ovl_bss_{o["id"]}, (u8 *)__stop_ovl_bss_{o["id"]}'
            if o["has_bss"]
            else "NULL, NULL"
        )
        lines.append(f'    {{ "{name}", {o["region"]}, {data}, {bss}, NULL, NULL }},')
    lines += [
        "};",
        "",
        "void NitroPort_SetGameOverlays(void)",
        "{",
        "    NitroPort_SetOverlays(sOverlays, OVERLAY_COUNT);",
        "}",
        "",
    ]
    return "\n".join(lines)


def render_make(overlays: list[dict]) -> str:
    lines = ["# Written by port/tools/game_overlays.py: the overlay each source belongs to,", "# for the object rule's section rename. Generated: do not edit.", ""]
    for o in overlays:
        for source in o["sources"]:
            lines.append(f'OVL_ID_{source} := {o["id"]}')
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=("table",))
    parser.add_argument("overlays", type=Path, help="the config's overlays directory")
    parser.add_argument("output", type=Path, help="the directory for overlay_table.c and overlay_sources.mk")
    args = parser.parse_args()

    directories = sorted(p for p in args.overlays.iterdir() if p.is_dir() and p.name.startswith("ov"))
    overlays = [read_overlay(d) for d in directories]
    overlays.sort(key=lambda o: o["id"])

    # Every overlay from 0 to the last one must be there: the game's IDs are
    # the delinks directories' numbers.
    ids = [o["id"] for o in overlays]
    if ids != list(range(len(ids))):
        missing = sorted(set(range(max(ids) + 1)) - set(ids))
        raise SystemExit(f"overlay IDs are not contiguous; missing: {missing}")

    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / "overlay_table.c").write_text(render_table(overlays))
    (args.output / "overlay_sources.mk").write_text(render_make(overlays))
    print(f"wrote the table of {len(overlays)} overlays in {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
