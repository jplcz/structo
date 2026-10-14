# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Command line checker: python3 -m kiflang [--Werror] [-I dir]... file.kif ..."""

from __future__ import annotations

import argparse
import os
import sys
from typing import List, Optional, Tuple

from . import ERROR, analyze


def make_resolver(include_dirs: List[str]):
    def resolve(importing_key: str, path: str) -> Optional[Tuple[str, str]]:
        candidates = [os.path.join(os.path.dirname(importing_key), path)] + [os.path.join(d, path) for d in include_dirs]
        for c in candidates:
            if os.path.isfile(c):
                real = os.path.realpath(c)
                with open(real, encoding="utf-8") as f:
                    return real, f.read()
        return None

    return resolve


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="kiflang", description="Check .kif files (syntax and semantic rules).")
    ap.add_argument("files", nargs="+")
    ap.add_argument("-I", dest="include_dirs", action="append", default=[], help="extra import search directory")
    ap.add_argument("--Werror", action="store_true", help="treat warnings as errors")
    args = ap.parse_args(argv)
    resolver = make_resolver(args.include_dirs)
    failed = False
    for path in args.files:
        with open(path, encoding="utf-8") as f:
            text = f.read()
        mod = analyze(os.path.realpath(path), text, resolver)
        for d in sorted(mod.diagnostics, key=lambda x: (x.range.start, x.code)):
            print(d.format(path))
            if d.severity == ERROR or args.Werror:
                failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
