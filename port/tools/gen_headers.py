#!/usr/bin/env python3
"""Generate the headers the game's C includes, into the port's build directory.

The matching build generates them with configure.py into build/include/generated;
the port needs the same files, so this runs the repository's own generators
(tools/data/gen_constants.py, tools/text/text_ids.py, tools/text/pms_words.py)
over the same inputs. Nothing here is version-specific: the constants and the
message IDs are shared by Black 2 and White 2.

The game's text itself (res/text in the decompilation) isn't in this
repository: without it, the message-ID headers come from port/text_ids/, made
from it beforehand. They hold only the IDs' names and numbers, no text.

    gen_headers.py port/build/3ds/gen
"""
from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PYTHON = sys.executable


def run(*args: str) -> None:
    subprocess.run([PYTHON, *args], cwd=ROOT, check=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("output", type=Path, help="the generated include directory, such as port/build/3ds/gen")
    args = parser.parse_args()
    output = args.output.resolve()
    (output / "constants").mkdir(parents=True, exist_ok=True)

    # The constant headers, from the committed lists in generated/
    for source in sorted((ROOT / "generated").glob("*.txt")):
        run("tools/data/gen_constants.py", str(source.relative_to(ROOT)),
            str(output / "constants" / source.with_suffix(".h").name))

    if not (ROOT / "res" / "text").is_dir():
        # No game text here: the committed ID headers (port/text_ids/)
        ids = ROOT / "port" / "text_ids"
        shutil.copytree(ids / "text", output / "text", dirs_exist_ok=True)
        shutil.copy2(ids / "constants" / "pms_words.h", output / "constants" / "pms_words.h")
        print(f"Generated the game's headers in {output} (message IDs from port/text_ids)")
        return 0

    # Each message file's header of its message IDs
    for directory in ("system", "script"):
        for source in sorted((ROOT / "res" / "text" / directory).glob("*.txt")):
            run("tools/text/text_ids.py", str(source.relative_to(ROOT)),
                str(output / "text" / directory / source.with_suffix(".h").name))

    # The easy chat words, numbered across their categories' message files
    run("tools/text/pms_words.py", str(output / "constants" / "pms_words.h"))
    print(f"Generated the game's headers in {output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
