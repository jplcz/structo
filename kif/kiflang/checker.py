# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Semantic checker (docs/kif-language.md sections 3-7)."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

from . import diagnostics as dg
from .ast import (
    CRESULT_INNER,
    CXX_ONLY_TYPES,
    ERRNO_STYLES,
    INT_BUILTINS,
    EnumDecl,
    ForeignClass,
    Import,
    Interface,
    KifFile,
    Method,
    StructDecl,
    Type,
)
from .ids import method_id
from .parser import parse

# resolver(importing_key, import_path) -> (key, text) or None when the file does not exist.
Resolver = Callable[[str, str], Optional[Tuple[str, str]]]

MAX_PARAMS = 16
_ZERO_BUILTINS = frozenset("void bool int i8 i16 i32 i64 u8 u16 u32 u64 usize isize cstr".split())


@dataclass
class Symbol:
    """An interface or foreign class together with the module that declares it."""

    node: object
    module: "Module"


@dataclass
class Module:
    key: str
    text: str
    file: KifFile
    diagnostics: List[dg.Diagnostic] = field(default_factory=list)
    # import path as written -> resolved module (None when missing)
    imports: Dict[str, Optional["Module"]] = field(default_factory=dict)
    interfaces: Dict[str, Symbol] = field(default_factory=dict)
    foreign: Dict[str, Symbol] = field(default_factory=dict)
    # enums and structs declared here or imported
    types: Dict[str, Symbol] = field(default_factory=dict)
    def own_interfaces(self) -> List[Interface]:
        return [s.node for s in self.interfaces.values() if s.module is self]


def analyze(key: str, text: str, resolver: Optional[Resolver] = None) -> Module:
    return _Analyzer(resolver or (lambda _k, _p: None)).module(key, text)


class _Analyzer:
    def __init__(self, resolver: Resolver) -> None:
        self.resolver = resolver
        self.done: Dict[str, Module] = {}
        self.stack: List[str] = []

    def module(self, key: str, text: str) -> Module:
        file, diags = parse(text)
        mod = Module(key, text, file, diags)
        self.done[key] = mod
        self.stack.append(key)
        symbols: Dict[str, Tuple[Interface, str]] = {}
        ids: Dict[int, Tuple[str, str]] = {}
        try:
            for node in file.order:
                if isinstance(node, Import):
                    self.do_import(mod, node, symbols, ids)
                elif isinstance(node, Interface):
                    self.do_interface(mod, node, symbols, ids)
                elif isinstance(node, ForeignClass):
                    self.do_foreign(mod, node)
                elif isinstance(node, EnumDecl):
                    self.do_enum(mod, node)
                elif isinstance(node, StructDecl):
                    self.do_struct(mod, node)
        finally:
            self.stack.pop()
        self.warnings(mod)
        return mod

    # ---- imports -----------------------------------------------------------------------------------------

    def do_import(self, mod, imp: Import, symbols, ids) -> None:
        found = self.resolver(mod.key, imp.path)
        if found is None:
            mod.diagnostics.append(dg.error(imp.range, "KIF012", f"import {imp.path!r} not found"))
            mod.imports[imp.path] = None
            return
        key, text = found
        if key in self.stack:
            mod.diagnostics.append(dg.error(imp.range, "KIF012", f"import cycle through {imp.path!r}"))
            mod.imports[imp.path] = None
            return
        other = self.done.get(key) or self.module(key, text)
        mod.imports[imp.path] = other
        for name, sym in other.interfaces.items():
            mod.interfaces.setdefault(name, sym)
            iface: Interface = sym.node
            if not iface.cxx_only:
                for m in iface.methods:
                    symbols.setdefault(f"{name}_{m.name.text}", (iface, m.name.text))
            for m in iface.methods:
                ids.setdefault(method_id(name, m.name.text), (name, m.name.text))
        for name, sym in other.foreign.items():
            mod.foreign.setdefault(name, sym)
        for name, sym in other.types.items():
            mod.types.setdefault(name, sym)

    # ---- interfaces --------------------------------------------------------------------------------------

    def do_interface(self, mod: Module, iface: Interface, symbols, ids) -> None:
        d = mod.diagnostics
        name = iface.name.text
        if name in mod.interfaces or name in mod.types:
            d.append(dg.error(iface.name.range, "KIF010", f"duplicate interface {name!r}"))
        else:
            mod.interfaces[name] = Symbol(iface, mod)
        if iface.errno_style is not None and iface.errno_style.text not in ERRNO_STYLES:
            d.append(
                dg.error(
                    iface.errno_style.range, "KIF037", f"unknown errno style {iface.errno_style.text!r}; use positive or negative"
                )
            )
        if iface.version is not None and iface.version < 1:
            d.append(dg.error(iface.version_range or iface.name.range, "KIF038", "interface version must be at least 1"))
        seen: Dict[str, Method] = {}
        for m in iface.methods:
            mname = m.name.text
            if mname in seen:
                d.append(dg.error(m.name.range, "KIF010", f"duplicate method {mname!r} in interface {name!r}"))
                continue
            seen[mname] = m
            self.do_method(mod, iface, m)
            if not iface.cxx_only:
                sym = f"{name}_{mname}"
                prev = symbols.get(sym)
                if prev and prev != (iface, mname):
                    d.append(
                        dg.error(m.name.range, "KIF040", f"C symbol {sym!r} collides with {prev[0].name.text}::{prev[1]}")
                    )
                else:
                    symbols[sym] = (iface, mname)
            mid = method_id(name, mname)
            prev_id = ids.get(mid)
            if prev_id and prev_id != (name, mname):
                d.append(dg.error(m.name.range, "KIF041", f"method id collides with {prev_id[0]}::{prev_id[1]}"))
            else:
                ids[mid] = (name, mname)

    def do_method(self, mod: Module, iface: Interface, m: Method) -> None:
        d = mod.diagnostics
        if len(m.params) > MAX_PARAMS:
            d.append(dg.error(m.name.range, "KIF021", f"{len(m.params)} parameters; at most {MAX_PARAMS} are allowed"))
        pnames = set()
        for p in m.params:
            if p.name.text in pnames:
                d.append(dg.error(p.name.range, "KIF010", f"duplicate parameter {p.name.text!r}"))
            pnames.add(p.name.text)
            if p.type.kind == "builtin" and p.type.name == "void":
                d.append(dg.error(p.type.range, "KIF032", "'void' is not valid as a parameter type"))
            else:
                self.check_type(mod, iface, p.type, top=True)
        if m.ret is not None and m.ret.kind == "cresult":
            self.check_cresult(mod, iface, m.ret)
        elif m.ret is not None:
            self.check_type(mod, iface, m.ret, top=True)
        if m.ret is not None:
            if m.has_default and m.default_symbol is None and not _has_zero_value(m.ret, mod):
                d.append(
                    dg.error(m.ret.range, "KIF022", "bare 'default' needs a return type with a zero value; name a function")
                )

    def check_cresult(self, mod: Module, iface: Interface, t: Type) -> None:
        d = mod.diagnostics
        inner = t.args[0] if t.args else None
        if inner is None or inner.kind != "builtin" or inner.name not in CRESULT_INNER:
            d.append(dg.error(t.range, "KIF033", "cresult<T> needs T = void, int or i32"))

    def check_type(self, mod: Module, iface: Interface, t: Type, top: bool, nested: bool = False) -> None:
        d = mod.diagnostics
        if t.kind == "cresult":
            d.append(dg.error(t.range, "KIF035", "cresult<> is only valid as a method return type"))
            return
        if t.kind == "c" and t.name in mod.types:
            return
        if t.kind in CXX_ONLY_TYPES:
            if nested:
                d.append(dg.error(t.range, "KIF031", f"C++-only type '{_spell(t)}' inside ptr/cptr/fn"))
            elif not iface.cxx_only:
                d.append(
                    dg.error(t.range, "KIF030", f"C++-only type '{_spell(t)}' in C-visible interface {iface.name.text!r}")
                )
            if t.kind == "ref" and t.ref_name is not None and t.ref_name.text not in mod.interfaces:
                d.append(dg.error(t.ref_name.range, "KIF011", f"undeclared interface {t.ref_name.text!r}"))
            if not nested:
                for a in t.args:
                    self.check_type(mod, iface, a, top=False)
            return
        if t.kind in ("ptr", "cptr"):
            self.check_type(mod, iface, t.args[0], top=False, nested=True)
        elif t.kind == "fn":
            for a in t.args:
                if a.kind == "builtin" and a.name == "void":
                    d.append(dg.error(a.range, "KIF032", "'void' is not valid as a parameter type"))
                else:
                    self.check_type(mod, iface, a, top=False, nested=True)
            if t.ret is not None:
                self.check_type(mod, iface, t.ret, top=False, nested=True)

    # ---- enums and structs -------------------------------------------------------------------------------

    def declare_type(self, mod: Module, node, name: str) -> bool:
        if name in mod.types or name in mod.interfaces:
            mod.diagnostics.append(dg.error(node.name.range, "KIF010", f"duplicate type {name!r}"))
            return False
        mod.types[name] = Symbol(node, mod)
        return True

    def do_enum(self, mod: Module, e: EnumDecl) -> None:
        d = mod.diagnostics
        self.declare_type(mod, e, e.name.text)
        under = e.underlying.name if e.underlying is not None and e.underlying.kind == "builtin" else "i32"
        if e.underlying is not None and (e.underlying.kind != "builtin" or under not in INT_BUILTINS):
            d.append(dg.error(e.underlying.range, "KIF060", "enum underlying type must be an integer type"))
            under = "i32"
        bits = {"i8": 8, "u8": 8, "i16": 16, "u16": 16, "i32": 32, "u32": 32, "int": 32}.get(under, 64)
        signed = not under.startswith("u")
        lo, hi = (-(1 << (bits - 1)), (1 << (bits - 1)) - 1) if signed else (0, (1 << bits) - 1)
        if not e.members:
            d.append(dg.error(e.name.range, "KIF062", f"enum {e.name.text!r} has no enumerators"))
        seen = set()
        nxt = 0
        for m in e.members:
            if m.name.text in seen:
                d.append(dg.error(m.name.range, "KIF010", f"duplicate enumerator {m.name.text!r}"))
            seen.add(m.name.text)
            m.resolved = m.value if m.value is not None else nxt
            nxt = m.resolved + 1
            if not lo <= m.resolved <= hi:
                d.append(dg.error(m.range, "KIF061", f"value {m.resolved} does not fit {under}"))

    def do_struct(self, mod: Module, st: StructDecl) -> None:
        d = mod.diagnostics
        self.declare_type(mod, st, st.name.text)
        if not st.fields:
            d.append(dg.error(st.name.range, "KIF062", f"struct {st.name.text!r} has no fields"))
        seen = set()
        for f in st.fields:
            if f.name.text in seen:
                d.append(dg.error(f.name.range, "KIF010", f"duplicate field {f.name.text!r}"))
            seen.add(f.name.text)
            if f.type.kind in CXX_ONLY_TYPES or f.type.kind == "cresult" or (f.type.kind == "builtin" and f.type.name == "void"):
                d.append(dg.error(f.type.range, "KIF063", "struct fields must have C types"))
            elif f.type.kind == "c" and f.type.name == st.name.text:
                d.append(dg.error(f.type.range, "KIF063", "a struct cannot contain itself"))

    # ---- foreign classes ---------------------------------------------------------------------------------

    def do_foreign(self, mod: Module, fc: ForeignClass) -> None:
        d = mod.diagnostics
        name = fc.name.text
        if name in mod.foreign:
            d.append(dg.error(fc.name.range, "KIF010", f"duplicate foreign class {name!r}"))
        else:
            mod.foreign[name] = Symbol(fc, mod)
        for label, items in (("driver", fc.drivers), ("softc", fc.softcs)):
            if not items:
                d.append(dg.error(fc.name.range, "KIF050", f"foreign class {name!r} is missing '{label}'"))
            for extra in items[1:]:
                d.append(dg.error(extra.range, "KIF050", f"'{label}' given more than once"))
        for ref in fc.implements:
            sym = mod.interfaces.get(ref.text)
            if sym is None:
                d.append(dg.error(ref.range, "KIF011", f"undeclared interface {ref.text!r}"))
            elif sym.node.cxx_only:
                d.append(dg.error(ref.range, "KIF051", f"interface {ref.text!r} is cxx_only; a C driver cannot supply it"))

    # ---- warnings ----------------------------------------------------------------------------------------

    def warnings(self, mod: Module) -> None:
        own = mod.own_interfaces()
        for iface in own:
            if not iface.methods and iface.softc_type is None:
                mod.diagnostics.append(
                    dg.warning(iface.name.range, "KIFW001", f"interface {iface.name.text!r} is an empty marker")
                )
        for iface in own:
            if iface.errno_style is not None and not any(m.ret is not None and m.ret.kind == "cresult" for m in iface.methods):
                mod.diagnostics.append(
                    dg.warning(iface.errno_style.range, "KIFW003", "'errno' clause has no effect: no cresult method")
                )
        if not any(not i.cxx_only for i in own):
            for v in mod.file.verbatims:
                if v.kind == "code":
                    mod.diagnostics.append(
                        dg.warning(v.keyword_range, "KIFW002", "'code' block is never emitted: no C-visible interface")
                    )


def _spell(t: Type) -> str:
    return t.kind if t.kind == "str" else f"{t.kind}<>"


def _has_zero_value(t: Type, mod: Optional[Module] = None) -> bool:
    if t.kind == "builtin":
        return t.name in _ZERO_BUILTINS
    if t.kind in ("ptr", "cptr", "fn"):
        return True
    if t.kind == "cresult":
        return True
    if t.kind == "c" and mod is not None and t.name in mod.types:
        return isinstance(mod.types[t.name].node, EnumDecl)
    if t.kind == "c":
        if t.name.endswith("*"):
            return True
        return not t.name.startswith(("struct ", "union ", "const struct ", "const union "))
    return False
