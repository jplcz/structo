# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""kifc, the kif compiler: python3 -m kiflang.kifc [--cpp DIR] [--freebsd DIR] [options] file.kif ...

Backends (docs/kif-language.md section 8):
  --cpp DIR      <stem>_if.hpp and <stem>_if.cpp
  --freebsd DIR  <stem>_if.h and <stem>_if.c (makeobjops compatible); cxx_only interfaces are skipped
<stem> is the file name without `.kif` and without a trailing `_if`.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from typing import Dict, List, Optional, Set

from . import ERROR, analyze, cxxpreview, freebsd
from .__main__ import make_resolver
from .checker import Module
from .ids import method_id

MANIFEST_VERSION = 1


def outputs_for(path: str, cpp_dir: Optional[str], freebsd_dir: Optional[str]) -> List[str]:
    stem = freebsd.stem_of(path)
    out: List[str] = []
    if cpp_dir:
        out += [os.path.join(cpp_dir, f"{stem}_if.hpp"), os.path.join(cpp_dir, f"{stem}_if.cpp")]
    if freebsd_dir:
        out += [os.path.join(freebsd_dir, f"{stem}_if.h"), os.path.join(freebsd_dir, f"{stem}_if.c")]
    return out


def manifest_of(mod: Module, path: str) -> dict:
    ifaces = {}
    for i in mod.file.interfaces:
        ifaces[i.name.text] = {
            "cxx_only": i.cxx_only,
            "c_symbols": [] if i.cxx_only else [f"{i.name.text}_{m.name.text}" for m in i.methods],
            "ids": {m.name.text: f"0x{method_id(i.name.text, m.name.text):016x}" for m in i.methods},
            "version": i.version if i.version is not None else 1,
            "errno": i.errno_style.text if i.errno_style is not None else "positive",
        }
    types = {e.name.text: "enum" for e in mod.file.enums}
    types.update({st.name.text: "struct" for st in mod.file.structs})
    return {"version": MANIFEST_VERSION, "file": os.path.basename(path), "interfaces": ifaces, "types": types}


def check_against(mod: Module, path: str, others: List[dict]) -> List[str]:
    """KIF040/KIF041 messages for clashes with the manifests of other kif libraries."""
    errors: List[str] = []
    for i in mod.file.interfaces:
        loc = f"{path}:{i.name.range.start.line + 1}:{i.name.range.start.col + 1}"
        mine = set() if i.cxx_only else {f"{i.name.text}_{m.name.text}" for m in i.methods}
        for other in others:
            where = other.get("file", "?")
            for oname, o in other.get("interfaces", {}).items():
                if oname == i.name.text:
                    errors.append(f"{loc}: error KIF040: interface {oname!r} is also defined in {where}")
                    continue
                for sym in o.get("c_symbols", []):
                    if sym in mine:
                        errors.append(f"{loc}: error KIF040: C symbol {sym!r} collides with {oname} in {where}")
                theirs = {v: k for k, v in o.get("ids", {}).items()}
                for m in i.methods:
                    h = f"0x{method_id(i.name.text, m.name.text):016x}"
                    if h in theirs:
                        errors.append(
                            f"{loc}: error KIF041: method id of {i.name.text}::{m.name.text} "
                            f"collides with {oname}::{theirs[h]} in {where}"
                        )
    return errors


def dependencies(mod: Module, seen: Optional[Set[str]] = None) -> List[str]:
    seen = seen if seen is not None else set()
    out: List[str] = []
    for imp in mod.imports.values():
        if imp is not None and imp.key not in seen:
            seen.add(imp.key)
            out.append(imp.key)
            out += dependencies(imp, seen)
    return out


def write_if_changed(path: str, text: str) -> None:
    """Keep timestamps stable so an unchanged .kif does not rebuild everything downstream."""
    try:
        with open(path, encoding="utf-8") as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def _dep_escape(p: str) -> str:
    return p.replace("\\", "/").replace(" ", "\\ ")


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="kifc", description="Compile .kif interface files to C++ and/or FreeBSD C.")
    ap.add_argument("files", nargs="+")
    ap.add_argument("--cpp", metavar="DIR", help="write <stem>_if.hpp/.cpp here")
    ap.add_argument("--freebsd", metavar="DIR", help="write <stem>_if.h/.c here")
    ap.add_argument("-I", dest="include_dirs", action="append", default=[], help="extra import search directory")
    ap.add_argument("--Werror", action="store_true", help="treat warnings as errors")
    ap.add_argument("--manifest", metavar="FILE", help="write the symbol/id manifest of the input (one file only)")
    ap.add_argument("--check-with", metavar="FILE", action="append", default=[],
                    help="manifest of another kif library to check collisions against")
    ap.add_argument("--depfile", metavar="FILE", help="write a Makefile-style dependency file (imports)")
    ap.add_argument("--list-outputs", action="store_true", help="print the files that would be written and exit")
    args = ap.parse_args(argv)

    if args.list_outputs:
        for path in args.files:
            print("\n".join(outputs_for(path, args.cpp, args.freebsd)))
        return 0
    if not (args.cpp or args.freebsd):
        ap.error("nothing to do: give --cpp and/or --freebsd")
    if args.manifest and len(args.files) != 1:
        ap.error("--manifest takes exactly one input file")

    others: List[dict] = []
    for m in args.check_with:
        with open(m, encoding="utf-8") as f:
            others.append(json.load(f))

    resolver = make_resolver(args.include_dirs)
    failed = False
    pending: Dict[str, str] = {}
    deps: Set[str] = set()
    all_outputs: List[str] = []
    for path in args.files:
        with open(path, encoding="utf-8") as f:
            text = f.read()
        mod = analyze(os.path.realpath(path), text, resolver)
        for d in sorted(mod.diagnostics, key=lambda x: (x.range.start, x.code)):
            print(d.format(path), file=sys.stderr)
            if d.severity == ERROR or args.Werror:
                failed = True
        for msg in check_against(mod, path, others):
            print(msg, file=sys.stderr)
            failed = True
        deps.update(dependencies(mod))
        all_outputs += outputs_for(path, args.cpp, args.freebsd)
        if failed:
            continue
        stem = freebsd.stem_of(path)
        if args.cpp:
            pending[os.path.join(args.cpp, f"{stem}_if.hpp")] = cxxpreview.render(mod, path, preview=False)
            pending[os.path.join(args.cpp, f"{stem}_if.cpp")] = cxxpreview.render_source(mod, path, preview=False)
        if args.freebsd:
            pending[os.path.join(args.freebsd, f"{stem}_if.h")] = freebsd.render_header(mod, path)
            pending[os.path.join(args.freebsd, f"{stem}_if.c")] = freebsd.render_source(mod, path)
        if args.manifest:
            pending[args.manifest] = json.dumps(manifest_of(mod, path), indent=2, sort_keys=True) + "\n"
    if failed:
        return 1
    for out, text in pending.items():
        write_if_changed(out, text)
    if args.depfile:
        rule = f"{' '.join(_dep_escape(o) for o in all_outputs)}: {' '.join(_dep_escape(d) for d in sorted(deps))}\n"
        write_if_changed(args.depfile, rule)
    return 0


if __name__ == "__main__":
    sys.exit(main())
