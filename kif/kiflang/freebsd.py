# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""FreeBSD backend: renders `<name>_if.h` and `<name>_if.c` the way makeobjops does (docs/kif-language.md section 8).

C-visible interfaces only; `cxx_only` interfaces are skipped. C types follow the spec's type table.
"""

from __future__ import annotations

import textwrap
from typing import List, Optional

from .ast import EnumDecl, Interface, Method, StructDecl, Type
from .checker import Module
from .ids import fnv1a64

_C_BUILTIN = {
    "void": "void", "bool": "bool", "int": "int", "cstr": "const char *",
    "usize": "size_t", "isize": "ssize_t",
}
for _n in (8, 16, 32, 64):
    _C_BUILTIN[f"i{_n}"] = f"int{_n}_t"
    _C_BUILTIN[f"u{_n}"] = f"uint{_n}_t"


def c_type(t: Optional[Type]) -> str:
    if t is None:
        return "void"
    k = t.kind
    if k == "builtin":
        return _C_BUILTIN.get(t.name, t.name)
    if k == "c":
        return t.name
    if k == "cresult":
        return "int"  # the status, encoded per the interface's `errno` clause
    if k == "ptr":
        return f"{c_type(t.args[0])} *"
    if k == "cptr":
        return f"const {c_type(t.args[0])} *"
    if k == "fn":
        return f"{c_type(t.ret)} (*)({', '.join(c_type(a) for a in t.args) or 'void'})"
    raise ValueError(f"C++-only type {t.kind!r} reached the C backend")


def c_declare(t: Type, name: str) -> str:
    if t.kind == "fn":
        return f"{c_type(t.ret)} (*{name})({', '.join(c_type(a) for a in t.args) or 'void'})"
    ty = c_type(t)
    return f"{ty}{name}" if ty.endswith("*") else f"{ty} {name}"


def _enum_c(e: EnumDecl) -> List[str]:
    under = c_type(e.underlying) if e.underlying is not None else "int32_t"
    n = e.name.text
    out = [f"/* enum {n} */", f"typedef {under} {n};"]
    out += [f"#define {n.upper()}_{m.name.text.upper()} (({n}){m.resolved})" for m in e.members]
    return out


def _struct_c(st: StructDecl) -> List[str]:
    n = st.name.text
    out = [f"/* struct {n} */", f"struct {n} {{"]
    out += [f"\t{c_declare(f.type, f.name.text)};" for f in st.fields]
    out += ["};", f"typedef struct {n} {n};"]
    return out


def _errno_c(i: Interface) -> List[str]:
    """Helpers for the status a `cresult<>` method returns; the style is the interface's `errno` clause."""
    if i.errno_style is None and not any(m.ret is not None and m.ret.kind == "cresult" for m in i.methods):
        return []
    n = i.name.text.upper()
    style = i.errno_style.text if i.errno_style is not None else "positive"
    sign = "" if style == "positive" else "-"
    fail = "((rc) > 0)" if style == "positive" else "((rc) < 0)"
    return [
        f"/* Status returned by cresult<> methods: errno {style}. */",
        f"#define {n}_ERRNO_{style.upper()} 1",
        f"#define {n}_ERROR(e) ({sign}(e))   /* failure status for a (positive) errno value */",
        f"#define {n}_FAILED(rc) {fail}   /* does rc stand for a failure? */",
        f"#define {n}_ERRNO(rc) ({sign}(rc))   /* the positive errno of a failed rc */",
        "",
    ]


def _sp(ty: str) -> str:
    return ty if ty.endswith("*") else ty + " "


def stem_of(name: str) -> str:
    return name.rsplit("/", 1)[-1].removesuffix(".kif").removesuffix("_if")


def c_interfaces(mod: Module) -> List[Interface]:
    return [i for i in mod.file.interfaces if not i.cxx_only]


def _self(i: Interface, m: Method) -> str:
    if m.static:
        return "kobj_class_t cls"
    return f"{c_type(i.self_type) if i.self_type else 'kobj_t'} obj"


def _params(i: Interface, m: Method) -> List[str]:
    return [_self(i, m)] + [c_declare(p.type, p.name.text) for p in m.params]


def _args(m: Method) -> str:
    return ", ".join(["obj" if not m.static else "cls"] + [p.name.text for p in m.params])


def _comments(lines: List[str], line: int) -> List[str]:
    out: List[str] = []
    i = line - 1
    while i >= 0 and lines[i].strip().startswith("#"):
        out.append(lines[i].strip().lstrip("#").rstrip())
        i -= 1
    return out[::-1]


def _doc(src: List[str], line: int) -> List[str]:
    c = [t.replace("*/", "* /") for t in _comments(src, line)]
    if not c:
        return []
    return ["/*"] + [f" *{t}".rstrip() for t in c] + [" */"]


def _method_h(i: Interface, m: Method, src: List[str]) -> List[str]:
    n = f"{i.name.text}_{m.name.text}"
    N = n.upper()
    ret = c_type(m.ret)
    params = ", ".join(_params(i, m))
    out = _doc(src, m.range.start.line)
    out += [
        f"KIF_API extern struct kobjop_desc {n}_desc;",
        f"typedef {_sp(ret)}{n}_t({params});",
        f"static __inline {_sp(ret)}{N}({params})",
        "{",
        "\tkobjop_t _m;",
    ]
    void = ret == "void"
    if not void:
        out.append(f"\t{_sp(ret)}rc;")
    if m.static:
        out.append(f"\t_m = kobj_lookup_method(cls, NULL, &{n}_desc);")
    else:
        out.append(f"\tKOBJOPLOOKUP(((kobj_t)obj)->ops, {n});")
    call = f"(({n}_t *) _m)({_args(m)})"
    out.append(f"\t{call};" if void else f"\trc = {call};")
    if not void:
        out.append("\treturn (rc);")
    out += ["}", ""]
    return out


def render_header(mod: Module, name: str) -> str:
    f = mod.file
    stem = stem_of(name)
    guard = f"_{stem}_if_h_"
    src = mod.text.split("\n")
    out = [
        f"/* {stem}_if.h -- generated from {name} (hash {fnv1a64(mod.text):016x}). Do not edit. */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "#include <stdint.h>",
        "#include <stddef.h>",
        "#include <stdbool.h>",
        "",
        "#ifndef KIF_API",
        '#define KIF_API __attribute__((visibility("default")))',
        "#endif",
    ]
    for imp in f.imports:
        out.append(f'#include "{imp.path.removesuffix(".kif").removesuffix("_if")}_if.h"')
    for inc in f.includes:
        out.append(f"#include {inc.text}")
    for v in f.verbatims:
        if v.kind == "header":
            out += ["", textwrap.dedent(v.text).strip("\n")]
    for node in f.order:
        if isinstance(node, EnumDecl):
            out += ["", *_enum_c(node)]
        elif isinstance(node, StructDecl):
            out += ["", *_struct_c(node)]
    for i in c_interfaces(mod):
        out += ["", f"/* interface {i.name.text} */"]
        if i.version is not None:
            out.append(f"#define {i.name.text.upper()}_VERSION {i.version}")
        out += _errno_c(i)
        if i.softc_type is not None:
            n = i.name.text.upper()
            out += [
                f"/* Every implementer of {i.name.text} must begin with {c_type(i.softc_type)}. */",
                f"#define {n}_SOFTC_CHECK(type, member) \\",
                "\t_Static_assert(offsetof(type, member) == 0 && \\",
                f"\t    __builtin_types_compatible_p(__typeof__(((type *)0)->member), {c_type(i.softc_type)}), \\",
                f'\t    "{i.name.text}: softc must be the first member")',
                "",
            ]
        else:
            out.append("")
        for m in i.methods:
            out += _method_h(i, m, src)
    out += [f"#endif /* {guard} */", ""]
    return "\n".join(out)


def _zero(t: Optional[Type]) -> str:
    if t is None or (t.kind == "builtin" and t.name == "void"):
        return ""
    if t.kind == "builtin" and t.name == "bool":
        return "false"
    if t.kind in ("ptr", "cptr") or (t.kind == "builtin" and t.name == "cstr"):
        return "NULL"
    return "0"


def _negative_error(i: Interface, m: Method) -> bool:
    return (
        not m.has_default
        and i.errno_style is not None
        and i.errno_style.text == "negative"
        and m.ret is not None
        and m.ret.kind == "cresult"
    )


def render_source(mod: Module, name: str) -> str:
    f = mod.file
    stem = stem_of(name)
    out = [
        f"/* {stem}_if.c -- generated from {name} (hash {fnv1a64(mod.text):016x}). Do not edit. */",
        "#include <sys/param.h>",
        "#include <sys/kobj.h>",
        f'#include "{stem}_if.h"',
    ]
    for v in f.verbatims:
        if v.kind == "code":
            out += ["", textwrap.dedent(v.text).strip("\n")]
    ifaces = c_interfaces(mod)
    noops = [(i, m) for i in ifaces for m in i.methods if m.has_default and m.default_symbol is None]
    if noops:
        out.append("")
        for i, m in noops:
            n = f"kobj_default_{i.name.text}_{m.name.text}"
            ret = c_type(m.ret)
            z = _zero(m.ret)
            body = f"return ({z});" if z else ""
            out.append(f"static {_sp(ret)}{n}({', '.join(_params(i, m))}) {{ {body} }}".replace("{  }", "{ }"))
    # kobj_error_method returns +ENXIO; with 'errno negative' that would read as a value, so such methods get their own.
    errs = [(i, m) for i in ifaces for m in i.methods if _negative_error(i, m)]
    if errs:
        out += ["", "#include <sys/errno.h>"]
        for i, m in errs:
            n = f"kobj_error_{i.name.text}_{m.name.text}"
            out.append(f"static int {n}({', '.join(_params(i, m))}) {{ return (-ENXIO); }}")
    out.append("")
    for i in ifaces:
        for m in i.methods:
            n = f"{i.name.text}_{m.name.text}"
            if m.default_symbol is not None:
                dflt = m.default_symbol.text
            elif m.has_default:
                dflt = f"kobj_default_{i.name.text}_{m.name.text}"
            elif _negative_error(i, m):
                dflt = f"kobj_error_{i.name.text}_{m.name.text}"
            else:
                dflt = "kobj_error_method"
            out.append(f"KIF_API struct kobjop_desc {n}_desc = {{ 0, {{ &{n}_desc, (kobjop_t){dflt} }} }};")
    out.append("")
    return "\n".join(out)


def c_symbols(mod: Module) -> List[str]:
    return [f"{i.name.text}_{m.name.text}" for i in c_interfaces(mod) for m in i.methods]

