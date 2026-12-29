#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause

"""Puts names into the stacks of structo's profiler (debug/profiler.hpp).

The input has the lines of `write_folded` with addresses: `0x4010;0x4f20;0x5108 118`. Other lines, such as the rest of
a serial log, are left out. The output has names instead, with a line for each different stack, and with the functions
that the compiler inlined:

    ./scripts/profile_symbols.py kernel.elf serial.log > kernel.folded
    flamegraph.pl kernel.folded > kernel.svg              # or load it into speedscope
    ./scripts/profile_symbols.py kernel.elf serial.log --top 20

`--top` lists the functions that took most time instead: alone, and with what they called.
"""

from __future__ import annotations

import argparse
import collections
import re
import shutil
import subprocess
import sys
from pathlib import Path

STACK = re.compile(r"((?:0x[0-9a-fA-F]+;)*0x[0-9a-fA-F]+) (\d+)\s*$")


def symbolizer(name: str | None) -> str:
    for tool in [name] if name else ["llvm-symbolizer", "addr2line"]:
        if found := shutil.which(tool):
            return found
    raise ValueError(f"no {name or 'llvm-symbolizer or addr2line'} here; name one with --symbolizer")


def names_of(addresses: list[str], elf: Path, tool: str) -> dict[str, list[str]]:
    """The functions at each address: the innermost inlined one first."""
    llvm = "symbolizer" in Path(tool).name
    options = ["--output-style=GNU", "--no-demangle"] if llvm else []
    run = subprocess.run([tool, *options, "-e", str(elf), "-a", "-f", "-i"], input="".join(f"{a}\n" for a in addresses),
                         capture_output=True, text=True, check=True)
    names: dict[str, list[str]] = {}
    order = iter(addresses)
    here: list[str] = []
    place = False
    for line in run.stdout.splitlines():
        if re.fullmatch(r"0x[0-9a-fA-F]+", line):
            here = names.setdefault(next(order), [])
            place = False
        else:
            if not place:
                here.append(line)
            place = not place
    return names


def demangled(names: list[str]) -> dict[str, str]:
    tool = shutil.which("c++filt") or shutil.which("llvm-cxxfilt")
    if not tool or not names:
        return {}
    run = subprocess.run([tool], input="".join(f"{n}\n" for n in names), capture_output=True, text=True, check=True)
    return dict(zip(names, run.stdout.splitlines()))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("elf", type=Path, help="the kernel, with symbols")
    parser.add_argument("stacks", type=Path, nargs="?", help="what write_folded printed; the standard input if not given")
    parser.add_argument("--top", type=int, metavar="N", help="list the N functions that took most time")
    parser.add_argument("--offset", type=lambda v: int(v, 0), default=0, metavar="ADDRESS",
                        help="how much higher the kernel ran than it was linked")
    parser.add_argument("--symbolizer", metavar="PROGRAM", help="llvm-symbolizer or addr2line")
    options = parser.parse_args()
    try:
        text = options.stacks.read_text(errors="replace") if options.stacks else sys.stdin.read()
        found = [(m[1].split(";"), int(m[2])) for line in text.splitlines() if (m := STACK.search(line))]
        if not found:
            raise ValueError("no stacks in the input")
        at = {a: hex(max(int(a, 16) - options.offset, 0)) for stack, _ in found for a in stack}
        names = names_of(sorted(set(at.values())), options.elf, symbolizer(options.symbolizer))
        readable = demangled(sorted({n for there in names.values() for n in there}))
    except (OSError, ValueError, subprocess.CalledProcessError) as e:
        print(f"{parser.prog}: {e}", file=sys.stderr)
        return 1

    def functions(address: str) -> list[str]:
        there = [n for n in names.get(at[address], []) if n != "??"]
        # `;` separates calls, and lambdas have it nowhere but in their parameters.
        return [readable.get(n, n).replace(";", ",") for n in reversed(there)] or [address]

    stacks: collections.Counter[tuple[str, ...]] = collections.Counter()
    for stack, count in found:
        stacks[tuple(f for a in stack for f in functions(a))] += count
    if options.top is None:
        for calls, count in sorted(stacks.items()):
            print(f"{';'.join(calls)} {count}")
        return 0
    alone: collections.Counter[str] = collections.Counter()
    whole: collections.Counter[str] = collections.Counter()
    for calls, count in stacks.items():
        alone[calls[-1]] += count
        for f in set(calls):
            whole[f] += count
    everything = sum(stacks.values())
    print("  alone   with calls")
    for f, count in sorted(whole.items(), key=lambda i: (-alone[i[0]], -i[1]))[: options.top]:
        print(f"{100 * alone[f] / everything:6.1f}%  {100 * count / everything:6.1f}%  {f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
