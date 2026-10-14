#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Generates the keyword and type lists of every kif highlighter from `kiflang/ast.py` (the single source of truth).

    python3 gen_syntax.py           rewrite the editor files in place
    python3 gen_syntax.py --check   exit 1 if any file is out of date (the unit tests run this)

Only the word lists are generated: each file has a few clearly delimited lines that this script owns. Everything
else (scopes, name patterns, comments, the tree-sitter grammar rules) is hand-written.
"""

from __future__ import annotations

import argparse
import os
import re
import sys
import textwrap
from typing import Callable, Dict, List

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))

from kiflang.ast import BUILTINS, C_WORDS, KEYWORD_GROUPS  # noqa: E402

BUILTIN_ORDER = "void bool int i8 i16 i32 i64 u8 u16 u32 u64 usize isize cstr".split()
assert set(BUILTIN_ORDER) == set(BUILTINS), "BUILTIN_ORDER is out of date with kiflang.ast.BUILTINS"
C_ORDER = ["const", "struct", "union", "enum"]
assert set(C_ORDER) == set(C_WORDS), "C_ORDER is out of date with kiflang.ast.C_WORDS"

G = KEYWORD_GROUPS
# Words with their own pattern in the grammars (a name follows them), so they are not in the plain keyword list.
NAMED = {"interface", "foreign", "method", "default", "header", "code"}
# Declaration keywords that are also C type words: listed with the types.
DECL_TYPES = {"enum", "struct"}

PLAIN = [w for w in G["clause"] + G["member"] + G["declaration"] if w not in NAMED | DECL_TYPES] + G["reserved"]
STORAGE = G["type"] + C_ORDER
# Words that are real tokens of the tree-sitter grammar (the reserved words are not).
TS_KEYWORDS = [w for w in G["declaration"] + G["clause"] + G["member"] if w not in {"header", "code"} | DECL_TYPES]


def alt(words: List[str]) -> str:
    return "|".join(words)


def wrap(prefix: str, words: List[str], width: int = 110) -> str:
    return "\n".join(textwrap.wrap(" ".join(words), width=width, initial_indent=prefix, subsequent_indent=prefix))


def sub1(text: str, pattern: str, repl: Callable[[re.Match], str], flags: int = 0) -> str:
    new, n = re.subn(pattern, repl, text, count=1, flags=flags)
    if n != 1:
        raise SystemExit(f"gen_syntax: pattern not found: {pattern!r}")
    return new


def vim(text: str) -> str:
    kw = [w for w in PLAIN if w not in {"import", "include", "namespace"}] + ["interface", "method", "default", "foreign"]
    block = "\n".join(
        [
            '" Generated from kiflang/ast.py by kif-editor/gen_syntax.py; do not edit the next four statements.',
            wrap("syn keyword kifKeyword      ", kw),
            "syn keyword kifKeyword      import include namespace",
            wrap("syn keyword kifStorage      ", STORAGE),
            wrap("syn keyword kifType         ", BUILTIN_ORDER),
        ]
    )
    return sub1(
        text,
        r'(?:" Generated from[^\n]*\n)?(?:syn keyword kifKeyword[^\n]*\n)+syn keyword kifStorage[^\n]*(?:\n[ \t]*syn keyword kifStorage[^\n]*)*\n'
        r"syn keyword kifType[^\n]*",
        lambda m: block,
    )


def emacs(text: str) -> str:
    kw = ["interface", "method", "default", "foreign", "header", "code"] + PLAIN

    def lisp(name: str, words: List[str]) -> str:
        return f"(defconst {name}\n  '(" + "\n    ".join(textwrap.wrap(" ".join(f'"{w}"' for w in words), 100)) + "))"

    text = sub1(text, r"\(defconst kif--keywords\n.*?\)\)", lambda m: lisp("kif--keywords", kw), re.S)
    text = sub1(text, r"\(defconst kif--storage[^\n]*\n?[^\n]*?\)\)", lambda m: lisp("kif--storage", STORAGE), re.S)
    return sub1(text, r"\(defconst kif--types\n.*?\)\)", lambda m: lisp("kif--types", BUILTIN_ORDER), re.S)


def vscode(text: str) -> str:
    for words, name in (
        (PLAIN, "keyword.other.kif"),
        (STORAGE, "storage.type.kif"),
        (BUILTIN_ORDER, "support.type.builtin.kif"),
    ):
        text = sub1(
            text,
            r'(\\\\b\()[^"]*(\)\\\\b",\s*"name": "' + re.escape(name) + '")',
            lambda m, w=words: m.group(1) + alt(w) + m.group(2),
        )
    return text


def sublime(text: str) -> str:
    for words, scope in (
        (PLAIN, "keyword.other.kif"),
        (STORAGE, "storage.type.kif"),
        (BUILTIN_ORDER, "support.type.builtin.kif"),
    ):
        text = sub1(
            text,
            r"(match: '\\b\()[^)]*(\)\\b'\n\s*scope: " + re.escape(scope) + ")",
            lambda m, w=words: m.group(1) + alt(w) + m.group(2),
        )
    return text


def highlights_scm(text: str) -> str:
    kw = "\n ".join(textwrap.wrap(" ".join(f'"{w}"' for w in TS_KEYWORDS), 100))
    types = " ".join(f'"{w}"' for w in STORAGE)
    text = sub1(text, r'\[(?:"[a-z_]+"\s*)+\] @keyword(?!\.)', lambda m: f"[{kw}] @keyword", re.S)
    return sub1(text, r'\[(?:"[a-z_]+"\s*)+\] @type\.builtin', lambda m: f"[{types}] @type.builtin")


TARGETS: Dict[str, Callable[[str], str]] = {
    "vim/syntax/kif.vim": vim,
    "emacs/kif-mode.el": emacs,
    "vscode/syntaxes/kif.tmLanguage.json": vscode,
    "sublime/kif.sublime-syntax": sublime,
    "tree-sitter/queries/highlights.scm": highlights_scm,
}


def run(check: bool) -> List[str]:
    """Returns the files that differ from what the generator produces (and rewrites them unless `check`)."""
    out = []
    for rel, fn in TARGETS.items():
        path = os.path.join(HERE, rel)
        with open(path, encoding="utf-8") as fh:
            old = fh.read()
        new = fn(old)
        if new != old:
            out.append(rel)
            if not check:
                with open(path, "w", encoding="utf-8") as fh:
                    fh.write(new)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate the kif highlighters' word lists from kiflang/ast.py")
    ap.add_argument("--check", action="store_true", help="fail if a generated file is out of date")
    args = ap.parse_args()
    changed = run(args.check)
    for rel in changed:
        if args.check:
            print(f"gen_syntax: {rel} is out of date; run kif/kif-editor/gen_syntax.py", file=sys.stderr)
        else:
            print(f"updated {rel}")
    return 1 if (args.check and changed) else 0


if __name__ == "__main__":
    sys.exit(main())
