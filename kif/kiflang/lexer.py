# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Lexer (docs/kif-language.md section 1)."""

from __future__ import annotations

import re
from dataclasses import dataclass
from typing import List, Tuple

from . import diagnostics as dg
from .source import Pos, Range

IDENT = "ident"
STRING = "string"
SYSPATH = "syspath"
VERBATIM = "verbatim"
PUNCT = "punct"
EOF = "eof"

# Digits may start a word so "9abc" is reported as a bad name (KIF003) rather than an invalid character.
_IDENT_RE = re.compile(r"[A-Za-z0-9_]+")
_STRING_RE = re.compile(r'"[^"\n]*"')
_SYSPATH_RE = re.compile(r"[ \t]*(<[^>\n]*>)")
_VERBATIM_OPEN_RE = re.compile(r"[ \t]*\{[ \t]*\r?$")
_VERBATIM_END_RE = re.compile(r"\}[ \t]*\r?$")


@dataclass
class Token:
    kind: str
    text: str
    range: Range


def lex(text: str) -> Tuple[List[Token], List[dg.Diagnostic]]:
    """Tokenise a .kif source. Never raises: problems become diagnostics and lexing continues."""
    tokens: List[Token] = []
    diags: List[dg.Diagnostic] = []
    lines = text.split("\n")
    line_no = 0
    while line_no < len(lines):
        line = lines[line_no]
        col = 0
        jumped = False
        while col < len(line):
            ch = line[col]
            if ch in " \t\r":
                col += 1
                continue
            if ch == "#":
                break
            start = Pos(line_no, col)
            if ch.isascii() and (ch.isalnum() or ch == "_"):
                m = _IDENT_RE.match(line, col)
                word = m.group(0)
                col = m.end()
                tokens.append(Token(IDENT, word, Range(start, Pos(line_no, col))))
                if word == "include":
                    sm = _SYSPATH_RE.match(line, col)
                    if sm:
                        tokens.append(
                            Token(SYSPATH, sm.group(1), Range(Pos(line_no, sm.start(1)), Pos(line_no, sm.end(1))))
                        )
                        col = sm.end(1)
                elif word in ("header", "code") and _VERBATIM_OPEN_RE.match(line, col):
                    brace = line.index("{", col)
                    tokens.append(Token(PUNCT, "{", Range(Pos(line_no, brace), Pos(line_no, brace + 1))))
                    line_no = _verbatim(lines, line_no, brace, tokens, diags)
                    jumped = True
                    break
                continue
            if ch == '"':
                m = _STRING_RE.match(line, col)
                if not m:
                    diags.append(
                        dg.error(Range(start, Pos(line_no, len(line))), "KIF001", "unterminated string literal")
                    )
                    col = len(line)
                    continue
                col = m.end()
                tokens.append(Token(STRING, m.group(0), Range(start, Pos(line_no, col))))
                continue
            if line.startswith(("->", "::"), col):
                tokens.append(Token(PUNCT, line[col : col + 2], Range(start, Pos(line_no, col + 2))))
                col += 2
                continue
            if ch in "{}()<>,:;*=-":
                col += 1
                tokens.append(Token(PUNCT, ch, Range(start, Pos(line_no, col))))
                continue
            diags.append(dg.error(Range(start, Pos(line_no, col + 1)), "KIF004", f"invalid character {ch!r}"))
            col += 1
        if not jumped:
            line_no += 1
    end = Pos(len(lines) - 1, len(lines[-1]))
    tokens.append(Token(EOF, "", Range(end, end)))
    return tokens, diags


def _verbatim(lines: List[str], open_line: int, brace_col: int, tokens: List[Token], diags: List[dg.Diagnostic]) -> int:
    """Consume a verbatim body that starts on the line after open_line. Returns the next line index to lex."""
    body_start = Pos(open_line + 1, 0)
    for i in range(open_line + 1, len(lines)):
        if _VERBATIM_END_RE.match(lines[i]):
            body = "\n".join(lines[open_line + 1 : i])
            tokens.append(Token(VERBATIM, body, Range(body_start, Pos(i, 0))))
            tokens.append(Token(PUNCT, "}", Range(Pos(i, 0), Pos(i, 1))))
            return i + 1
    diags.append(
        dg.error(
            Range(Pos(open_line, brace_col), Pos(open_line, brace_col + 1)),
            "KIF002",
            "unterminated verbatim block (no line consisting only of '}' in column 1)",
        )
    )
    last = len(lines) - 1
    tokens.append(
        Token(VERBATIM, "\n".join(lines[open_line + 1 :]), Range(body_start, Pos(last, len(lines[last]))))
    )
    return len(lines)
