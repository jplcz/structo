# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Converts FreeBSD kobj interface files (.m) to .kif.

Command line: python3 -m kiflang.mimport [-o out.kif] file.m

The conversion follows the format that sys/tools/makeobjops.awk accepts (INTERFACE, METHOD, STATICMETHOD,
CODE, HEADER, PROLOG, EPILOG, DEFAULT). Anything kif cannot express is reported as a warning and also written as
a comment at the top of the result, so the output can be reviewed in place.
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass, field
from typing import List, Optional, Set, Tuple

from .ast import BUILTINS, KEYWORDS

_STD_TYPES = {
    "void": "void",
    "bool": "bool",
    "_Bool": "bool",
    "int": "int",
    "int8_t": "i8",
    "int16_t": "i16",
    "int32_t": "i32",
    "int64_t": "i64",
    "uint8_t": "u8",
    "uint16_t": "u16",
    "uint32_t": "u32",
    "uint64_t": "u64",
    "size_t": "usize",
    "ssize_t": "isize",
}
_QUALIFIERS = {"const", "volatile", "restrict", "__restrict", "register"}
_STRUCT_WORDS = {"struct", "union", "enum"}
_IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


@dataclass
class Param:
    type: str
    name: str


@dataclass
class _Method:
    static: bool
    ret: str
    name: str
    params: List[Param]
    default: Optional[str]
    doc: List[str]
    line: int
    unconverted: bool = False
    src: str = ""


@dataclass
class _Interface:
    name: str
    doc: List[str] = field(default_factory=list)
    methods: List[_Method] = field(default_factory=list)


@dataclass
class Result:
    kif: str
    warnings: List[Tuple[int, str]]


class _Conv:
    def __init__(self) -> None:
        self.warnings: List[Tuple[int, str]] = []
        self.typedefs: List[Tuple[str, str]] = []  # (typedef name, C spelling)
        self.sections: List[str] = []
        self.iface: Optional[_Interface] = None
        self.line = 0

    def warn(self, msg: str, line: Optional[int] = None) -> None:
        self.warnings.append((self.line if line is None else line, msg))

    # ---- types -------------------------------------------------------------------------------------------

    def split_type(self, text: str):
        """Returns (words without qualifiers, star count, is_const)."""
        words, stars, const = [], 0, False
        for w in text.replace("*", " * ").split():
            if w == "*":
                stars += 1
            elif w in _QUALIFIERS:
                if w == "const":
                    const = const or stars == 0  # 'T * const' is a const pointer, not a pointer to const
                elif w == "volatile":
                    self.warn(f"'volatile' dropped from type {text!r}")
            else:
                words.append(w)
        return words, stars, const

    def base_type(self, words: List[str]) -> str:
        if len(words) == 1:
            w = words[0]
            if w in _STD_TYPES:
                return _STD_TYPES[w]
            if w in KEYWORDS and w not in BUILTINS:
                self.warn(f"type name {w!r} is a kif keyword; rename it by hand")
            return w
        if words[0] in _STRUCT_WORDS and len(words) == 2:
            return " ".join(words)
        # "unsigned long" and friends are several words; a kif C type is one identifier, so add a typedef.
        name = "kif_" + "_".join(words)
        if all(_IDENT.fullmatch(w) for w in words) and name not in {n for n, _ in self.typedefs}:
            self.typedefs.append((name, " ".join(words)))
        self.warn(f"multi-word C type {' '.join(words)!r} replaced by typedef {name!r}")
        return name

    def convert_type(self, text: str) -> str:
        words, stars, const = self.split_type(text)
        if not words:
            self.warn(f"empty type in {text!r}")
            return "int"
        base = self.base_type(words)
        if stars == 1 and const and base == "char":
            return "cstr"
        t = base
        for k in range(stars):
            t = f"{'cptr' if (k == 0 and const) else 'ptr'}<{t}>"
        return t

    def c_text(self, text: str) -> str:
        """Plain C spelling, for clauses that take a C type (self)."""
        words, stars, const = self.split_type(text)
        s = ("const " if const else "") + " ".join(words)
        return s + (" " + "*" * stars if stars else "")

    # ---- parsing -----------------------------------------------------------------------------------------

    def run(self, text: str, name: str) -> Result:
        lines = text.split("\n")
        i = 0
        doc: List[str] = []
        while i < len(lines):
            self.line = i + 1
            raw = lines[i].strip()
            line = re.sub(r"#.*", "", raw).strip()
            i += 1
            if not line:
                # A '#' comment directly above an item belongs to it; a blank line detaches it (file headers).
                if raw.startswith("#"):
                    doc.append(raw)
                else:
                    doc = []
                continue
            if line.startswith("/*"):
                doc, i = self.read_comment(lines, i - 1)
                continue
            m = re.fullmatch(r"INTERFACE\s+([^\s;]*)\s*;?", line)
            if m:
                self.flush_interface()
                self.iface = _Interface(m.group(1), doc)
                if not re.fullmatch(r"[a-z_][a-z0-9_]*", m.group(1)):
                    self.warn(f"invalid interface name {m.group(1)!r}")
                doc = []
                continue
            m = re.fullmatch(r"(CODE|HEADER)\s*\{", line)
            if m:
                body, i = self.read_block(lines, i)
                self.sections.append(self.comment_block(doc, "") + f"{m.group(1).lower()} {{\n{body}}}\n")
                doc = []
                continue
            m = re.fullmatch(r"(PROLOG|EPILOG)\s*\{", line)
            if m:
                _, i = self.read_block(lines, i)
                self.warn(f"{m.group(1)} block dropped: kif has no per-method prolog/epilog")
                continue
            if line.startswith(("METHOD", "STATICMETHOD")):
                i = self.read_method(lines, i - 1, line.startswith("STATIC"), doc)
                doc = []
                continue
            self.warn(f"invalid line ignored: {line!r}")
        self.flush_interface()
        return Result(self.render(name), self.warnings)

    def read_comment(self, lines: List[str], i: int):
        out = []
        while i < len(lines):
            out.append(lines[i])
            if "*/" in lines[i]:
                return out, i + 1
            i += 1
        self.warn("unterminated comment")
        return out, i

    def read_block(self, lines: List[str], i: int):
        """Raw lines up to (not including) the first line that starts with '}', like makeobjops.awk.

        The indentation is kept: kif ends a verbatim block at a '}' in column 1, so de-indenting would
        truncate bodies that contain C functions.
        """
        out = []
        while i < len(lines):
            if lines[i].startswith("}"):
                return "".join(l + "\n" for l in out), i + 1
            out.append(lines[i])
            i += 1
        self.warn("verbatim block not closed")
        return "".join(l + "\n" for l in out), i

    def read_method(self, lines: List[str], i: int, static: bool, doc: List[str]) -> int:
        start = i
        self.line = start + 1
        text = lines[i]
        while "}" not in text and i + 1 < len(lines):
            i += 1
            text += " " + lines[i]
        if self.iface is None:
            self.warn("method outside an interface ignored")
            return i + 1
        m = re.match(r"\s*(?:STATICMETHOD|METHOD)\s+(?P<head>[^{]*)\{(?P<args>[^}]*)\}\s*;?(?P<rest>.*)", text, re.S)
        if not m:
            self.warn("malformed method ignored")
            return i + 1
        head = re.sub(r"#.*", "", m.group("head")).strip()
        hm = re.fullmatch(r"(?P<ret>.+?)\s*(?P<name>[A-Za-z_][A-Za-z0-9_]*)", head, re.S)
        if not hm:
            self.warn(f"cannot read return type and name from {head!r}")
            return i + 1
        ret, name = hm.group("ret").strip(), hm.group("name")
        args_text = re.sub(r"/\*.*?\*/", " ", m.group("args"), flags=re.S)
        if "(" in args_text or "[" in args_text:
            self.warn(f"method {name!r} uses a function-pointer or array parameter; left as a comment")
            self.iface.methods.append(
                _Method(static, ret, name, [], None, doc, start + 1, unconverted=True, src=" ".join(text.split()))
            )
            return i + 1
        params: List[Param] = []
        for part in args_text.split(";"):
            part = " ".join(part.split())
            if not part:
                continue
            pm = re.fullmatch(r"(?P<t>.*?)(?P<n>[A-Za-z_][A-Za-z0-9_]*)", part)
            if not pm or not pm.group("t").strip():
                self.warn(f"no type for parameter {part!r}")
                continue
            params.append(Param(pm.group("t").strip(), pm.group("n")))
        dm = re.search(r"DEFAULT\s+([A-Za-z_][A-Za-z0-9_]*)\s*;", m.group("rest"))
        self.iface.methods.append(_Method(static, ret, name, params, dm.group(1) if dm else None, doc, start + 1))
        return i + 1

    # ---- output ------------------------------------------------------------------------------------------

    def kif_name(self, name: str, what: str, line: int) -> str:
        new = name.lstrip("_").lower() or "x"
        if new in KEYWORDS:
            new += "_arg" if what == "parameter" else "_m"
        new = re.sub(r"__+", "_", new).rstrip("_")
        if new != name.lstrip("_"):  # dropping a leading underscore is routine, not worth a note
            self.warn(f"{what} {name!r} renamed to {new!r}", line)
        return new

    def comment_block(self, doc: List[str], indent: str) -> str:
        return "".join(f"{indent}# {c}\n".replace("# \n", "#\n") for c in self.doc_lines(doc))

    @staticmethod
    def doc_lines(doc: List[str]) -> List[str]:
        out: List[str] = []
        for l in doc:
            l = re.sub(r"^/\*+\s*|\s*\*+/$", "", l.strip())
            l = re.sub(r"^(\*+|#+)", "", l).expandtabs(4)
            l = l[1:] if l.startswith(" ") else l
            out.append(l.rstrip())
        while out and not out[0]:
            out.pop(0)
        while out and not out[-1]:
            out.pop()
        return out

    def flush_interface(self) -> None:
        it, self.iface = self.iface, None
        if it is None:
            return
        self_types: Set[str] = set()
        body: List[str] = []
        for m in it.methods:
            self.line = m.line
            comment = self.comment_block(m.doc, "  ")
            if m.unconverted:
                body.append(f"{comment}  # TODO unconverted: {m.src}\n")
                continue
            params = list(m.params)
            if not m.static:
                if params:
                    self_types.add(self.c_text(params.pop(0).type))
                else:
                    self.warn(f"instance method {m.name!r} has no object parameter", m.line)
            kparams = ", ".join(
                f"{self.kif_name(p.name, 'parameter', m.line)}: {self.convert_type(p.type)}" for p in params
            )
            default = f" default {m.default}" if m.default else ""
            body.append(
                f"{comment}  {'static ' if m.static else ''}method {self.kif_name(m.name, 'method', m.line)}"
                f"({kparams}) -> {self.convert_type(m.ret)}{default};\n"
            )
        head = f"interface {it.name}"
        self_types.discard("kobj_t")
        for t in [t for t in self_types if re.search(r"\bvoid\b", t)]:
            self.warn(f"interface {it.name!r}: object type {t!r} cannot be a kif 'self' type; clause omitted")
            self_types.discard(t)
        if len(self_types) > 1:
            self.warn(f"interface {it.name!r}: methods disagree on the object type {sorted(self_types)}; using the first")
        if self_types:
            head += f" self {sorted(self_types)[0]}"
        # Blank line before every commented method (except the first) so each comment reads with its method.
        text = ""
        for n, b in enumerate(body):
            if n and (b.lstrip().startswith("#") or body[n - 1].count("\n") > 1):
                text += "\n"
            text += b
        self.sections.append(f"{self.comment_block(it.doc, '')}{head} {{\n{text}}}\n")

    def render(self, name: str) -> str:
        head = [f"# Converted from {name} by kiflang.mimport; review before use."]
        head += [f"# NOTE (line {ln}): {msg}" for ln, msg in sorted(self.warnings)]
        parts = ["\n".join(head) + "\n"]
        if self.typedefs:
            parts.append("header {\n" + "".join(f"typedef {c} {n};\n" for n, c in self.typedefs) + "}\n")
        parts += self.sections
        return "\n".join(parts)


def convert(text: str, name: str = "input.m") -> Result:
    res = _Conv().run(text, name)
    res.warnings.sort()
    return res


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="kiflang.mimport", description="Convert a FreeBSD kobj .m file to .kif")
    ap.add_argument("file")
    ap.add_argument("-o", "--output", help="write here instead of standard output")
    ap.add_argument("--cpp", help="also write the C++ source (code {} and default proxies), like makeobjops' _if.c")
    args = ap.parse_args(argv)
    with open(args.file, encoding="utf-8", errors="replace") as f:
        res = convert(f.read(), args.file.rsplit("/", 1)[-1])
    for ln, msg in res.warnings:
        print(f"{args.file}:{ln}: warning: {msg}", file=sys.stderr)
    if args.cpp:
        from .checker import analyze
        from .cxxpreview import render_source

        stem = args.file.rsplit("/", 1)[-1].removesuffix(".m") + ".kif"
        with open(args.cpp, "w", encoding="utf-8") as f:
            f.write(render_source(analyze(stem, res.kif), stem))
    if args.output:
        with open(args.output, "w", encoding="utf-8") as f:
            f.write(res.kif)
    else:
        sys.stdout.write(res.kif)
    return 0


if __name__ == "__main__":
    sys.exit(main())
