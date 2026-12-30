#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause

"""
Checks that the headers use floating point only where RELOCO_ENABLE_FLOAT is defined.

Kernels and small processors must not touch the registers for it, so nobody gets it without asking. Usage:

    check-no-floats.py --include-dir include
"""

import argparse
import re
import sys
from pathlib import Path

SWITCH = "RELOCO_ENABLE_FLOAT"
# Comments, and strings and characters, whose lines are kept.
IGNORED = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"([^(\s]*)\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|(?<![0-9A-Fa-f])\'(?:\\.|[^\'\\\n])\'', re.S)
FLOAT = re.compile(
    r"\b(?:float|double|float_t|double_t|_Float16|__fp16|is_floating_point(?:_v)?)\b"
    r"|(?<![\w.])(?:\d[\d']*\.\d*|\.\d+)(?:[eE][-+]?\d+)?[fFlL]?(?![\w.])"
    r"|(?<![\w.])\d[\d']*[eE][-+]?\d+[fFlL]?\b")
DIRECTIVE = re.compile(r"\s*#\s*(\w+)\s*(.*)")


def inside_switch(kind, condition):
    """Whether the lines after this #if are there only with the switch."""
    if kind == "ifdef":
        return condition.split()[:1] == [SWITCH]
    return kind == "if" and "||" not in condition and re.search(r"(?<!!)\s*\bdefined\s*\(?\s*" + SWITCH, condition) \
        and not re.search(r"!\s*defined\s*\(?\s*" + SWITCH, condition)


def check(path):
    text = IGNORED.sub(lambda m: " " + "\n" * m[0].count("\n"), path.read_text(encoding="utf-8"))
    nested = []
    for number, line in enumerate(text.split("\n"), 1):
        if m := DIRECTIVE.match(line):
            kind, condition = m[1], m[2]
            if kind in ("if", "ifdef", "ifndef"):
                # After #ifndef, it is the #else that has it.
                nested.append([bool(inside_switch(kind, condition)),
                               kind == "ifndef" and condition.split()[:1] == [SWITCH]])
            elif kind in ("else", "elif") and nested:
                nested[-1] = [kind == "else" and nested[-1][1], False]
            elif kind == "endif" and nested:
                nested.pop()
            if kind != "define":
                continue
        if FLOAT.search(line) and not any(on for on, _ in nested):
            yield number, line.strip()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[1])
    ap.add_argument("--include-dir", type=Path, action="append", required=True)
    args = ap.parse_args()
    found = 0
    for root in args.include_dir:
        for path in sorted(p for p in root.rglob("*") if p.suffix in (".hpp", ".ipp", ".h")):
            for number, line in check(path):
                print(f"{path}:{number}: error: floating point without {SWITCH}: {line}", file=sys.stderr)
                found += 1
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
