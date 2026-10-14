# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Semantic checker (docs/kif-language.md sections 3-7)."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

from . import diagnostics as dg
from .ast import CXX_ONLY_TYPES, ForeignClass, Import, Interface, KifFile, Method, Type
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

    # ---- interfaces --------------------------------------------------------------------------------------

    def do_interface(self, mod: Module, iface: Interface, symbols, ids) -> None:
        d = mod.diagnostics
        name = iface.name.text
        if name in mod.interfaces:
            d.append(dg.error(iface.name.range, "KIF010", f"duplicate interface {name!r}"))
        else:
            mod.interfaces[name] = Symbol(iface, mod)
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
        if m.ret is not None:
            self.check_type(mod, iface, m.ret, top=True)
            if m.has_default and m.default_symbol is None and not _has_zero_value(m.ret):
                d.append(
                    dg.error(m.ret.range, "KIF022", "bare 'default' needs a return type with a zero value; name a function")
                )

    def check_type(self, mod: Module, iface: Interface, t: Type, top: bool, nested: bool = False) -> None:
        d = mod.diagnostics
        if t.kind in CXX_ONLY_TYPES:
            if nested:
                d.append(dg.error(t.range, "KIF031", f"C++-only type '{t.kind}<>' inside ptr/cptr/fn"))
            elif not iface.cxx_only:
                d.append(
                    dg.error(t.range, "KIF030", f"C++-only type '{t.kind}<>' in C-visible interface {iface.name.text!r}")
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
        if not any(not i.cxx_only for i in own):
            for v in mod.file.verbatims:
                if v.kind == "code":
                    mod.diagnostics.append(
                        dg.warning(v.keyword_range, "KIFW002", "'code' block is never emitted: no C-visible interface")
                    )


def _has_zero_value(t: Type) -> bool:
    if t.kind == "builtin":
        return t.name in _ZERO_BUILTINS
    if t.kind in ("ptr", "cptr", "fn"):
        return True
    if t.kind == "c":
        if t.name.endswith("*"):
            return True
        return not t.name.startswith(("struct ", "union ", "const struct ", "const union "))
    return False
