# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Renders the C++ interface header (`<name>_if.hpp`) a .kif file describes, for the editor preview.

This is a preview renderer, not the code generator: it follows the layout in docs/kif-language.md (section 5)
and shows the tags, slots, signatures and defaults. Run `python3 -m kiflang.cxxpreview file.kif` to print it.
"""

from __future__ import annotations

import argparse
import re
import sys
import textwrap
from typing import List, Optional

from .ast import Interface, Method, Type
from .checker import Module, analyze
from .ids import fnv1a64

_BUILTIN = {
    "void": "void", "bool": "bool", "int": "int", "cstr": "const char *",
    "usize": "std::size_t", "isize": "std::ptrdiff_t",
}
for _n in (8, 16, 32, 64):
    _BUILTIN[f"i{_n}"] = f"std::int{_n}_t"
    _BUILTIN[f"u{_n}"] = f"std::uint{_n}_t"


def cxx_type(t: Optional[Type]) -> str:
    if t is None:
        return "void"
    k = t.kind
    if k == "builtin":
        return _BUILTIN.get(t.name, t.name)
    if k == "c":
        return t.name
    if k == "ptr":
        return f"{cxx_type(t.args[0])} *"
    if k == "cptr":
        return f"const {cxx_type(t.args[0])} *"
    if k == "fn":
        return f"{cxx_type(t.ret)} (*)({', '.join(cxx_type(a) for a in t.args)}) noexcept"
    if k == "span":
        return f"reloco::span<{cxx_type(t.args[0])}>"
    if k == "result":
        return f"reloco::result<{cxx_type(t.args[0])}>"
    if k == "ref":
        return f"::structo::kobj::handle<{t.ref_name.text}_if>"
    return t.name


def _kinds(t: Optional[Type], acc: set) -> None:
    if t is None:
        return
    acc.add(t.kind)
    for a in t.args or ():
        _kinds(a, acc)
    _kinds(getattr(t, "ret", None), acc)


def runtime_includes(f) -> List[str]:
    """reloco headers for the C++-only types the file uses (span<T>, result<T>)."""
    kinds: set = set()
    for i in f.interfaces:
        for m in i.methods:
            _kinds(getattr(m, "ret", None), kinds)
            for p in m.params:
                _kinds(p.type, kinds)
    return (["#include <reloco/span.hpp>"] if "span" in kinds else []) + (
        ["#include <reloco/error.hpp>"] if "result" in kinds else [])


def declare(t: Type, name: str) -> str:
    """A parameter declaration; function pointers need the name inside the declarator."""
    if t.kind == "fn":
        return f"{cxx_type(t.ret)} (*{name})({', '.join(cxx_type(a) for a in t.args)}) noexcept"
    ty = cxx_type(t)
    return f"{ty}{name}" if ty.endswith("*") else f"{ty} {name}"


def comments_above(lines: List[str], line: int, indent: str) -> List[str]:
    """The '#' comment lines directly above a declaration (0-based line), as '//' comments."""
    out: List[str] = []
    i = line - 1
    while i >= 0 and lines[i].strip().startswith("#"):
        text = lines[i].strip().lstrip("#")
        out.append(f"{indent}//{text}".rstrip())
        i -= 1
    return out[::-1]


def _zero(t: Optional[Type]) -> str:
    if t is None or (t.kind == "builtin" and t.name == "void"):
        return ""
    if t.kind == "builtin" and t.name == "bool":
        return "false"
    if t.kind in ("ptr", "cptr") or (t.kind == "builtin" and t.name == "cstr"):
        return "nullptr"
    return "0"


def _sp(ty: str) -> str:
    return ty if ty.endswith("*") else ty + " "


def proxy_name(i: Interface, m: Method) -> str:
    return f"kif_default_{i.name.text}_{m.name.text}"


def needs_proxy(m: Method, visible: str) -> bool:
    """A 'default <symbol>' that C++ cannot see (it lives in code {}) is reached through a generated proxy."""
    return m.default_symbol is not None and not re.search(rf"\b{re.escape(m.default_symbol.text)}\b", visible)


def proxy_params(i: Interface, m: Method) -> List[str]:
    params = [declare(p.type, p.name.text) for p in m.params]
    if not m.static:
        params.insert(0, f"{cxx_type(i.self_type) if i.self_type else 'kobj_t'} self")
    return params


def _method(i: Interface, m: Method, slot: int, src: List[str], visible: str) -> List[str]:
    params = ", ".join(declare(p.type, p.name.text) for p in m.params)
    ret = cxx_type(m.ret)
    out = comments_above(src, m.range.start.line, "  ")
    out += [
        f"  struct {m.name.text} {{",
        f"    static constexpr std::size_t slot = {slot};",
        f"    static constexpr bool is_static = {'true' if m.static else 'false'};",
        f"    using sig = {ret}{'' if ret.endswith('*') else ' '}({params}) noexcept;",
    ]
    if m.default_symbol is not None:
        if needs_proxy(m, visible):
            # The symbol is in code {} (C-only); the generated .cpp defines a proxy that calls it.
            out.append(f"    static constexpr auto default_impl = &::{proxy_name(i, m)};  // proxy to '{m.default_symbol.text}'")
        else:
            out.append(f"    static constexpr auto default_impl = &::{m.default_symbol.text};  // 'default <symbol>'")
    elif m.has_default:
        z = _zero(m.ret)
        body = f" return {z};" if z else ""
        # Same signature as a 'default <symbol>' function: the object (instance methods only), then the arguments.
        dparams = ([] if m.static else ["::structo::kobj::kobj_ref"]) + [
            "[[maybe_unused]] " + declare(p.type, p.name.text) for p in m.params]
        out.append(f"    static {ret} default_impl({', '.join(dparams)}) noexcept {{{body} }}   // bare 'default'")
    out.append("  };")
    return out


def _interface(i: Interface, src: List[str], visible: str) -> List[str]:
    name = f"{i.name.text}_if"
    out = comments_above(src, i.range.start.line, "")
    if i.cxx_only:
        out.append("// C++-only interface.")
    out.append(f"struct {name} {{")
    out.append(f"  static constexpr std::size_t slots = {len(i.methods)};  // itable size")
    if i.softc_type is not None:
        out.append(f"  using softc_type = {cxx_type(i.softc_type)};  // implementers must begin with this")
    for n, m in enumerate(i.methods):
        out += ["", *_method(i, m, n, src, visible)]
    tags = ", ".join(m.name.text for m in i.methods)
    out += ["", "  // Every method tag; bind_handle() uses it to check that a class implements them all.",
            f"  using tags = ::structo::kobj::tag_list<{tags}>;"]
    out.append("};")
    return out


def render(mod: Module, name: str = "input.kif", preview: bool = True) -> str:
    f = mod.file
    visible = "\n".join(v.text for v in f.verbatims if v.kind == "header")
    src = mod.text.split("\n")
    stem = name.rsplit("/", 1)[-1].removesuffix(".kif").removesuffix("_if")
    ns = "::".join(p.text for p in f.namespaces[-1].parts) if f.namespaces else "structo::kobj"
    out = [
        f"// {stem}_if.hpp -- generated from {name} (hash {fnv1a64(mod.text):016x}). Do not edit.",
        *(["// Preview rendering; the real generator output may differ in detail."] if preview else []),
        "#pragma once",
        "#include <structo/kobj/kobj.hpp>",
        "#include <cstddef>",
        "#include <cstdint>",
        *runtime_includes(f),
        "",
        "// Export macro for every link-visible symbol generated from .kif; define it before including to override.",
        "#ifndef KIF_API",
        '#define KIF_API __attribute__((visibility("default")))',
        "#endif",
    ]
    for imp in f.imports:
        out.append(f'#include "{imp.path.removesuffix(".kif")}_if.hpp"')
    for inc in f.includes:
        out.append(f"#include {inc.text}")
    for v in f.verbatims:
        if v.kind == "header":
            out += ["", textwrap.dedent(v.text).strip("\n")]
    proxies = [(i, m) for i in f.interfaces for m in i.methods if needs_proxy(m, visible)]
    if proxies:
        out += ["", "// Proxies defined in the generated .cpp; they call the 'default' functions that live in code {}.", 'extern "C" {']
        for i, m in proxies:
            out.append(f"KIF_API {_sp(cxx_type(m.ret))}{proxy_name(i, m)}({', '.join(proxy_params(i, m))});")
        out.append("}")
    out += ["", f"namespace {ns} {{"]
    for node in f.order:
        if isinstance(node, Interface):
            out += ["", *_interface(node, src, visible)]
    for fc in f.foreign:
        n = fc.name.text
        out += ["", f"// foreign class {n}: wraps the existing C driver."]
        for d in fc.drivers:
            out.append(f"inline constexpr auto {n} = foreign_class<&::{d.text}>{{}};")
        for s in fc.softcs:
            out.append(f"static_assert(std::is_standard_layout_v<{cxx_type(s)}>);")
        if fc.implements:
            out.append(f"// supplies: {', '.join(i.text + '_if' for i in fc.implements)}")
    out += ["", f"}} // namespace {ns}", ""]
    return "\n".join(out)


def render_source(mod: Module, name: str = "input.kif", preview: bool = True) -> str:
    """The `<name>_if.cpp` a FreeBSD kobj compiler would emit as `_if.c`: code {} plus proxies for its defaults."""
    f = mod.file
    visible = "\n".join(v.text for v in f.verbatims if v.kind == "header")
    stem = name.rsplit("/", 1)[-1].removesuffix(".kif").removesuffix("_if")
    out = [
        f"// {stem}_if.cpp -- generated from {name} (hash {fnv1a64(mod.text):016x}). Do not edit.",
        *(["// Preview rendering; the real generator output may differ in detail."] if preview else []),
        f'#include "{stem}_if.hpp"',
    ]
    for v in f.verbatims:
        if v.kind == "code":
            out += ["", textwrap.dedent(v.text).strip("\n")]
    proxies = [(i, m) for i in f.interfaces for m in i.methods if needs_proxy(m, visible)]
    if proxies:
        out += ["", "// Proxies: give the C++ header a visible symbol for each default defined in code {}.", 'extern "C" {']
        for i, m in proxies:
            args = ", ".join(([] if m.static else ["self"]) + [p.name.text for p in m.params])
            ret = cxx_type(m.ret)
            call = f"{m.default_symbol.text}({args})"
            body = f"  {call};" if ret == "void" else f"  return {call};"
            out += [f"KIF_API {_sp(ret)}{proxy_name(i, m)}({', '.join(proxy_params(i, m))})", "{", body, "}", ""]
        out.append("}")
    out.append("")
    return "\n".join(out)


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="kiflang.cxxpreview", description="Preview the C++ header of a .kif file")
    ap.add_argument("file")
    ap.add_argument("--source", action="store_true", help="print the .cpp (code {} and default proxies) instead")
    args = ap.parse_args(argv)
    with open(args.file, encoding="utf-8") as fh:
        text = fh.read()
    mod = analyze(args.file, text)
    sys.stdout.write((render_source if args.source else render)(mod, args.file))
    return 1 if any(d.severity == 1 for d in mod.diagnostics) else 0


if __name__ == "__main__":
    sys.exit(main())
