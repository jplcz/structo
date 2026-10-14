# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Recovering parser (docs/kif-language.md section 2).

The parser never raises. On a syntax error it records KIF001 and resynchronises at the next ';' or '}', so a
file that is being edited still yields a usable tree for outlines, hover and navigation.
"""

from __future__ import annotations

import re
from typing import List, Optional

from . import diagnostics as dg
from . import lexer as lx
from .ast import (
    BUILTINS,
    C_WORDS,
    KEYWORDS,
    EnumDecl,
    EnumMember,
    ForeignClass,
    Import,
    Include,
    Interface,
    KifFile,
    Method,
    Name,
    Namespace,
    Param,
    StructDecl,
    Type,
    Verbatim,
)
from .source import Range, span

_NAME_RE = re.compile(r"[a-z][a-z0-9_]*")
_CIDENT_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
_ITEM_START = frozenset({"namespace", "import", "include", "header", "code", "interface", "foreign", "enum", "struct"})


class _Stop(Exception):
    """Internal: abandon the current construct (the error is already recorded)."""


def valid_name(text: str) -> bool:
    return bool(_NAME_RE.fullmatch(text)) and "__" not in text and not text.endswith("_") and text not in KEYWORDS and text not in C_WORDS


def parse(text: str) -> "tuple[KifFile, List[dg.Diagnostic]]":
    tokens, diags = lx.lex(text)
    p = _Parser(tokens, diags)
    return p.parse_file(), diags


class _Parser:
    def __init__(self, tokens: List[lx.Token], diags: List[dg.Diagnostic]) -> None:
        self.t = tokens
        self.i = 0
        self.d = diags

    @property
    def tok(self) -> lx.Token:
        return self.t[self.i]

    def at(self, text: str) -> bool:
        return self.tok.kind in (lx.IDENT, lx.PUNCT) and self.tok.text == text

    def advance(self) -> lx.Token:
        tok = self.t[self.i]
        if tok.kind != lx.EOF:
            self.i += 1
        return tok

    def fail(self, message: str, code: str = "KIF001") -> None:
        self.d.append(dg.error(self.tok.range, code, message))
        raise _Stop()

    def expect(self, text: str) -> lx.Token:
        if not self.at(text):
            found = "end of file" if self.tok.kind == lx.EOF else repr(self.tok.text)
            self.fail(f"expected {text!r}, found {found}")
        return self.advance()

    def sync(self, stop_at_brace: bool) -> None:
        """Skip to just after the next ';' (or just before '}' / EOF when stop_at_brace)."""
        depth = 0
        while self.tok.kind != lx.EOF:
            if self.at("{"):
                depth += 1
            elif self.at("}"):
                if depth == 0:
                    if stop_at_brace:
                        return
                else:
                    depth -= 1
            elif self.at(";") and depth == 0:
                self.advance()
                return
            self.advance()

    # ---- names -------------------------------------------------------------------------------------------

    def name(self, what: str) -> Name:
        tok = self.tok
        if tok.kind != lx.IDENT:
            self.fail(f"expected {what} name")
        self.advance()
        if not valid_name(tok.text):
            why = "is a keyword" if tok.text in KEYWORDS else "must match [a-z][a-z0-9_]*, with no '__' or trailing '_'"
            self.d.append(dg.error(tok.range, "KIF003", f"invalid {what} name {tok.text!r}: {why}"))
        return Name(tok.text, tok.range)

    def c_ident(self, what: str) -> Name:
        tok = self.tok
        if tok.kind != lx.IDENT:
            self.fail(f"expected {what}")
        self.advance()
        if not _CIDENT_RE.fullmatch(tok.text):
            self.d.append(dg.error(tok.range, "KIF032", f"{tok.text!r} is not a valid C identifier"))
        return Name(tok.text, tok.range)

    # ---- file --------------------------------------------------------------------------------------------

    def parse_file(self) -> KifFile:
        f = KifFile()
        while self.tok.kind != lx.EOF:
            start = self.i
            try:
                self.item(f)
            except _Stop:
                self.recover_item(start)
        return f

    def recover_item(self, start: int) -> None:
        """Resynchronise at the next top-level item keyword, always making progress."""
        if self.i == start:
            self.advance()
        depth = 0
        while self.tok.kind != lx.EOF:
            if self.at("{"):
                depth += 1
            elif self.at("}"):
                depth = max(0, depth - 1)
                if depth == 0:
                    self.advance()
                    return
            elif depth == 0 and self.tok.kind == lx.IDENT and self.tok.text in _ITEM_START:
                return
            elif depth == 0 and self.at(";"):
                self.advance()
                return
            self.advance()

    def item(self, f: KifFile) -> None:
        tok = self.tok
        word = tok.text if tok.kind == lx.IDENT else ""
        if word == "namespace":
            self.namespace(f)
        elif word == "import":
            self.advance()
            s = self.tok
            if s.kind != lx.STRING:
                self.fail("expected a quoted path after 'import'")
            self.advance()
            end = self.expect(";")
            imp = Import(s.text[1:-1], span(tok.range, end.range))
            f.imports.append(imp)
            f.order.append(imp)
        elif word == "include":
            self.advance()
            s = self.tok
            if s.kind not in (lx.SYSPATH, lx.STRING):
                self.fail('expected <path> or "path" after \'include\'')
            self.advance()
            end = self.expect(";")
            f.includes.append(Include(s.text, span(tok.range, end.range)))
        elif word in ("header", "code"):
            self.verbatim(f, word)
        elif word == "interface":
            self.interface(f)
        elif word == "foreign":
            self.foreign(f)
        elif word == "enum":
            self.enum(f)
        elif word == "struct":
            self.struct(f)
        else:
            self.fail(f"unexpected {tok.text!r}; expected a declaration (interface, foreign class, import, ...)")

    def namespace(self, f: KifFile) -> None:
        kw = self.advance()
        parts = [self.name("namespace")]
        while self.at("::"):
            self.advance()
            parts.append(self.name("namespace"))
        end = self.expect(";")
        ns = Namespace(parts, span(kw.range, end.range))
        if f.namespaces:
            self.d.append(dg.error(ns.range, "KIF013", "only one 'namespace' declaration is allowed per file"))
        f.namespaces.append(ns)

    def verbatim(self, f: KifFile, kind: str) -> None:
        kw = self.advance()
        self.expect("{")
        body = self.tok
        if body.kind != lx.VERBATIM:
            self.fail("malformed verbatim block")
        self.advance()
        end = body.range
        if self.at("}"):
            end = self.advance().range
        f.verbatims.append(Verbatim(kind, body.text, span(kw.range, end), kw.range))

    # ---- interface ---------------------------------------------------------------------------------------

    def interface(self, f: KifFile) -> None:
        kw = self.advance()
        name = self.name("interface")
        cxx_only = False
        self_t: Optional[Type] = None
        softc_t: Optional[Type] = None
        errno_t: Optional[Name] = None
        version: Optional[int] = None
        version_r: Optional[Range] = None
        seen = set()
        while self.tok.kind == lx.IDENT and self.tok.text in ("cxx_only", "self", "softc", "errno", "version"):
            clause = self.advance()
            if clause.text in seen:
                self.d.append(dg.error(clause.range, "KIF001", f"duplicate clause {clause.text!r}"))
            seen.add(clause.text)
            if clause.text == "cxx_only":
                cxx_only = True
            elif clause.text == "self":
                self_t = self.ctype()
            elif clause.text == "errno":
                errno_t = self.c_ident("errno style (positive or negative)")
            elif clause.text == "version":
                version_r = self.tok.range
                version = self.number("interface version")
            else:
                softc_t = self.ctype()
        self.expect("{")
        methods: List[Method] = []
        while not self.at("}") and self.tok.kind != lx.EOF:
            start = self.i
            try:
                methods.append(self.method())
            except _Stop:
                if self.i == start:
                    self.advance()
                self.sync(stop_at_brace=True)
        end = self.expect("}")
        iface = Interface(name, cxx_only, self_t, softc_t, methods, span(kw.range, end.range), errno_t, version, version_r)
        f.interfaces.append(iface)
        f.order.append(iface)

    def method(self) -> Method:
        first = self.tok
        static = False
        if self.at("static"):
            static = True
            self.advance()
        if not self.at("method"):
            self.fail("expected 'method'")
        self.advance()
        name = self.name("method")
        self.expect("(")
        params: List[Param] = []
        if not self.at(")"):
            while True:
                pname = self.name("parameter")
                self.expect(":")
                params.append(Param(pname, self.type()))
                if self.at(","):
                    self.advance()
                    continue
                break
        close = self.expect(")")
        ret: Optional[Type] = None
        if self.at("->"):
            self.advance()
            ret = self.type()
        else:
            self.d.append(dg.error(close.range, "KIF020", "missing return type (write '-> void' for none)"))
        has_default = False
        sym: Optional[Name] = None
        if self.at("default"):
            has_default = True
            self.advance()
            if not self.at(";"):
                tok = self.tok
                if tok.kind == lx.IDENT and _CIDENT_RE.fullmatch(tok.text):
                    sym = Name(tok.text, tok.range)
                    self.advance()
                else:
                    self.d.append(dg.error(tok.range, "KIF023", "'default' must be followed by a C identifier or ';'"))
                    self.sync(stop_at_brace=True)
                    return Method(name, static, params, ret, True, None, span(first.range, tok.range))
        end = self.expect(";")
        return Method(name, static, params, ret, has_default, sym, span(first.range, end.range))

    # ---- enum / struct -----------------------------------------------------------------------------------

    def number(self, what: str, signed: bool = False) -> int:
        negative = False
        if signed and self.at("-"):
            self.advance()
            negative = True
        tok = self.tok
        if tok.kind != lx.IDENT or not re.fullmatch(r"[0-9][0-9A-Za-z_]*", tok.text):
            self.fail(f"expected {what} (an integer)")
        self.advance()
        try:
            value = int(tok.text.replace("_", ""), 0)
        except ValueError:
            self.d.append(dg.error(tok.range, "KIF038", f"{tok.text!r} is not an integer"))
            value = 0
        return -value if negative else value

    def enum(self, f: KifFile) -> None:
        kw = self.advance()
        name = self.name("enum")
        underlying: Optional[Type] = None
        if self.at(":"):
            self.advance()
            underlying = self.type()
        self.expect("{")
        members: List[EnumMember] = []
        while not self.at("}") and self.tok.kind != lx.EOF:
            start = self.i
            try:
                mname = self.name("enumerator")
                value: Optional[int] = None
                if self.at("="):
                    self.advance()
                    value = self.number("enumerator value", signed=True)
                members.append(EnumMember(mname, value, span(mname.range, self.t[self.i - 1].range)))
                if self.at(","):
                    self.advance()
                elif not self.at("}"):
                    self.fail("expected ',' or '}'")
            except _Stop:
                if self.i == start:
                    self.advance()
                while self.tok.kind != lx.EOF and not self.at(",") and not self.at("}"):
                    self.advance()
                if self.at(","):
                    self.advance()
        end = self.expect("}")
        decl = EnumDecl(name, underlying, members, span(kw.range, end.range))
        f.enums.append(decl)
        f.order.append(decl)

    def struct(self, f: KifFile) -> None:
        kw = self.advance()
        name = self.name("struct")
        self.expect("{")
        fields: List[Param] = []
        while not self.at("}") and self.tok.kind != lx.EOF:
            start = self.i
            try:
                fname = self.name("field")
                self.expect(":")
                fields.append(Param(fname, self.type()))
                self.expect(";")
            except _Stop:
                if self.i == start:
                    self.advance()
                self.sync(stop_at_brace=True)
        end = self.expect("}")
        decl = StructDecl(name, fields, span(kw.range, end.range))
        f.structs.append(decl)
        f.order.append(decl)

    # ---- foreign class -----------------------------------------------------------------------------------

    def foreign(self, f: KifFile) -> None:
        kw = self.advance()
        self.expect("class")
        name = self.name("foreign class")
        self.expect("{")
        drivers: List[Name] = []
        softcs: List[Type] = []
        impls: List[Name] = []
        while not self.at("}") and self.tok.kind != lx.EOF:
            start = self.i
            try:
                if self.at("driver"):
                    self.advance()
                    drivers.append(self.c_ident("driver symbol"))
                elif self.at("softc"):
                    self.advance()
                    softcs.append(self.ctype())
                elif self.at("implements"):
                    self.advance()
                    impls.append(self.name("interface"))
                    while self.at(","):
                        self.advance()
                        impls.append(self.name("interface"))
                else:
                    self.fail("expected 'driver', 'softc' or 'implements'")
                self.expect(";")
            except _Stop:
                if self.i == start:
                    self.advance()
                self.sync(stop_at_brace=True)
        end = self.expect("}")
        fc = ForeignClass(name, drivers, softcs, impls, span(kw.range, end.range))
        f.foreign.append(fc)
        f.order.append(fc)

    # ---- types -------------------------------------------------------------------------------------------

    def ctype(self) -> Type:
        first = self.tok
        words: List[str] = []
        if self.at("const"):
            words.append(self.advance().text)
        if self.tok.kind == lx.IDENT and self.tok.text in ("struct", "union", "enum"):
            words.append(self.advance().text)
        tok = self.tok
        if tok.kind != lx.IDENT or tok.text in ("const", "struct", "union", "enum") or tok.text in KEYWORDS:
            self.d.append(dg.error(tok.range, "KIF032", "malformed C type: expected a C identifier"))
            raise _Stop()
        self.advance()
        if not _CIDENT_RE.fullmatch(tok.text):
            self.d.append(dg.error(tok.range, "KIF032", f"{tok.text!r} is not a valid C identifier"))
        words.append(tok.text)
        end = tok.range
        text = " ".join(words)
        while self.at("*"):
            end = self.advance().range
            text += " *" if not text.endswith("*") else "*"
        return Type("c", span(first.range, end), name=text)

    def type(self) -> Type:
        tok = self.tok
        if tok.kind == lx.IDENT and tok.text in BUILTINS:
            self.advance()
            return Type("builtin", tok.range, name=tok.text)
        if tok.kind == lx.IDENT and tok.text == "str":
            self.advance()
            return Type("str", tok.range)
        if tok.kind == lx.IDENT and tok.text in ("ptr", "cptr", "span", "result", "cresult"):
            self.advance()
            self.expect("<")
            inner = self.type()
            close = self.expect(">")
            return Type(tok.text, span(tok.range, close.range), args=[inner])
        if tok.kind == lx.IDENT and tok.text == "ref":
            self.advance()
            self.expect("<")
            n = self.name("interface")
            close = self.expect(">")
            return Type("ref", span(tok.range, close.range), ref_name=n)
        if tok.kind == lx.IDENT and tok.text == "fn":
            self.advance()
            self.expect("(")
            args: List[Type] = []
            if not self.at(")"):
                args.append(self.type())
                while self.at(","):
                    self.advance()
                    args.append(self.type())
            self.expect(")")
            self.expect("->")
            ret = self.type()
            return Type("fn", span(tok.range, ret.range), args=args, ret=ret)
        return self.ctype()
