#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause

"""
Prints one version's section of CHANGELOG.md, without its heading, for use as
the text of a GitHub release.

Wrapped lines are joined, because GitHub shows every line break in release
notes. Fails if the section is missing or empty.

Usage:
  scripts/changelog-section.py vX.Y.Z
"""

import pathlib
import re
import sys

CHANGELOG = pathlib.Path(__file__).resolve().parent.parent / "CHANGELOG.md"

# Lines that start a block of their own rather than continue the one above.
BLOCK_RE = re.compile(r"\s*([-*+] |\d+[.)] |#{1,6} |>|\||```|~~~)")
FENCE_RE = re.compile(r"\s*(```|~~~)")


def section(text: str, version: str) -> str:
    match = re.search(rf"^## {re.escape(version)}[ \t]*\n(.*?)(?=^## |\Z)", text, flags=re.MULTILINE | re.DOTALL)
    return match.group(1).strip("\n") if match else ""


def unwrap(text: str) -> str:
    out: list[str] = []
    fenced = False
    joinable = False  # whether the next line may continue the last one
    for line in text.splitlines():
        if FENCE_RE.match(line):
            fenced = not fenced
            out.append(line)
            joinable = False
        elif fenced:
            out.append(line)
        elif joinable and line.strip() and not BLOCK_RE.match(line):
            out[-1] = f"{out[-1].rstrip()} {line.strip()}"
        else:
            out.append(line)
            joinable = bool(line.strip()) and not line.lstrip().startswith(("#", "|"))
    return "\n".join(out)


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    body = section(CHANGELOG.read_text(encoding="utf-8"), sys.argv[1])
    if not body.strip():
        sys.exit(f"error: CHANGELOG.md has no text under `## {sys.argv[1]}`")
    print(unwrap(body))


if __name__ == "__main__":
    main()
