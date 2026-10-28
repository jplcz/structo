# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Language features computed from an analysed module: symbols, navigation, hover, completion, formatting."""

from __future__ import annotations

from typing import Dict, Iterator, List, Optional, Tuple

from kiflang import lexer as lx
from kiflang.ast import BUILTINS, Interface, Method, Type
from kiflang.checker import Module
from kiflang.ids import method_id, signature_hash, signature_text
from kiflang.parser import valid_name
from kiflang.source import Pos, Range

# (kind, definition key, range, is_declaration); kind is "i" (interface) or "m" (method).
Occurrence = Tuple[str, tuple, Range, bool]

# LSP SymbolKind values.
SK_NAMESPACE, SK_CLASS, SK_METHOD, SK_ENUM, SK_INTERFACE, SK_FUNCTION, SK_STRUCT = 3, 5, 6, 10, 11, 12, 23


def _type_refs(t: Optional[Type]) -> Iterator[Type]:
    if t is None:
        return
    if t.kind == "ref":
        yield t
    for a in t.args:
        yield from _type_refs(a)
    yield from _type_refs(t.ret)


def occurrences(mod: Module) -> List[Occurrence]:
    out: List[Occurrence] = []
    for iface in mod.file.interfaces:
        out.append(("i", (mod.key, iface.name.text), iface.name.range, True))
        for m in iface.methods:
            out.append(("m", (mod.key, iface.name.text, m.name.text), m.name.range, True))
            for t in [p.type for p in m.params] + [m.ret]:
                for r in _type_refs(t):
                    _ref(mod, r.ref_name, out)
    for fc in mod.file.foreign:
        for n in fc.implements:
            _ref(mod, n, out)
    return out


def _ref(mod: Module, name, out: List[Occurrence]) -> None:
    sym = mod.interfaces.get(name.text)
    if sym is not None:
        out.append(("i", (sym.module.key, name.text), name.range, False))


def occurrence_at(mod: Module, pos: Pos) -> Optional[Occurrence]:
    for o in occurrences(mod):
        if o[2].contains(pos):
            return o
    return None


def import_at(mod: Module, pos: Pos):
    for imp in mod.file.imports:
        if imp.range.contains(pos):
            return imp
    return None


def lsp_range(r: Range) -> dict:
    return {
        "start": {"line": r.start.line, "character": r.start.col},
        "end": {"line": r.end.line, "character": r.end.col},
    }


def lsp_pos(p: dict) -> Pos:
    return Pos(p["line"], p["character"])


def find_interface(mod: Module, key: tuple) -> Optional[Tuple[Module, Interface]]:
    """Locate the defining module and interface for a definition key, searching mod and its imports."""
    seen = set()
    todo = [mod]
    while todo:
        m = todo.pop()
        if id(m) in seen:
            continue
        seen.add(id(m))
        if m.key == key[0]:
            for i in m.file.interfaces:
                if i.name.text == key[1]:
                    return m, i
        todo.extend(x for x in m.imports.values() if x is not None)
    return None


def definition(mod: Module, pos: Pos) -> Optional[Tuple[str, Range]]:
    imp = import_at(mod, pos)
    if imp is not None:
        target = mod.imports.get(imp.path)
        return (target.key, Range(Pos(0, 0), Pos(0, 0))) if target else None
    occ = occurrence_at(mod, pos)
    if occ is None:
        return None
    kind, key, _r, _decl = occ
    found = find_interface(mod, key)
    if found is None:
        return None
    m, iface = found
    if kind == "i":
        return m.key, iface.name.range
    for meth in iface.methods:
        if meth.name.text == key[2]:
            return m.key, meth.name.range
    return None


# ---- hover -----------------------------------------------------------------------------------------------


def type_text(t: Optional[Type]) -> str:
    return t.text() if t else "?"


def method_text(m: Method) -> str:
    params = ", ".join(f"{p.name.text}: {type_text(p.type)}" for p in m.params)
    s = f"{'static ' if m.static else ''}method {m.name.text}({params}) -> {type_text(m.ret)}"
    if m.has_default:
        s += " default" + (f" {m.default_symbol.text}" if m.default_symbol else "")
    return s


def hover(mod: Module, pos: Pos) -> Optional[dict]:
    occ = occurrence_at(mod, pos)
    if occ is None:
        return None
    kind, key, rng, _ = occ
    found = find_interface(mod, key)
    if found is None:
        return None
    _m, iface = found
    if kind == "i":
        head = "interface " + iface.name.text
        if iface.cxx_only:
            head += " cxx_only"
        if iface.self_type:
            head += " self " + iface.self_type.name
        if iface.softc_type:
            head += " softc " + iface.softc_type.name
        if iface.errno_style:
            head += " errno " + iface.errno_style.text
        if iface.version is not None:
            head += f" version {iface.version}"
        body = head + " {\n" + "".join(f"  {method_text(m)};\n" for m in iface.methods) + "}"
        value = "```kif\n" + body + "\n```"
    else:
        meth = next((m for m in iface.methods if m.name.text == key[2]), None)
        if meth is None:
            return None
        n = iface.name.text
        errno = iface.errno_style.text if iface.errno_style else "positive"
        ver = iface.version if iface.version is not None else 1
        value = (
            f"```kif\n{method_text(meth)};\n```\n"
            f"id `0x{method_id(n, meth.name.text):016x}`  \n"
            f"signature `0x{signature_hash(n, meth, errno, ver):016x}` (`{signature_text(n, meth, errno, ver)}`)"
        )
    return {"contents": {"kind": "markdown", "value": value}, "range": lsp_range(rng)}


# ---- outline and folding ---------------------------------------------------------------------------------


def document_symbols(mod: Module) -> List[dict]:
    out: List[dict] = []
    f = mod.file
    for ns in f.namespaces:
        out.append(_sym("::".join(p.text for p in ns.parts), SK_NAMESPACE, ns.range, ns.parts[0].range))
    for iface in f.interfaces:
        children = [
            _sym(m.name.text, SK_FUNCTION if m.static else SK_METHOD, m.range, m.name.range, method_text(m))
            for m in iface.methods
        ]
        s = _sym(iface.name.text, SK_INTERFACE, iface.range, iface.name.range, "cxx_only" if iface.cxx_only else "")
        s["children"] = children
        out.append(s)
    for fc in f.foreign:
        out.append(_sym(fc.name.text, SK_CLASS, fc.range, fc.name.range, "foreign class"))
    for e in f.enums:
        node = _sym(e.name.text, SK_ENUM, e.range, e.name.range, "enum")
        node["children"] = [_sym(m.name.text, 22, m.range, m.name.range, str(m.resolved)) for m in e.members]
        out.append(node)
    for st in f.structs:
        node = _sym(st.name.text, SK_STRUCT, st.range, st.name.range, "struct")
        node["children"] = [_sym(x.name.text, 8, x.name.range, x.name.range, x.type.text()) for x in st.fields]
        out.append(node)
    return out


def _sym(name: str, kind: int, rng: Range, sel: Range, detail: str = "") -> dict:
    return {"name": name, "kind": kind, "range": lsp_range(rng), "selectionRange": lsp_range(sel), "detail": detail}


def folding_ranges(mod: Module) -> List[dict]:
    spans = [i.range for i in mod.file.interfaces] + [c.range for c in mod.file.foreign] + [e.range for e in mod.file.enums] + [st.range for st in mod.file.structs] + [v.range for v in mod.file.verbatims]
    return [
        {"startLine": r.start.line, "endLine": r.end.line - 1 if r.end.col == 1 else r.end.line}
        for r in spans
        if r.end.line > r.start.line
    ]


# ---- completion ------------------------------------------------------------------------------------------

TOP_KEYWORDS = ["namespace", "import", "include", "header", "code", "interface", "foreign class", "enum", "struct"]
INTERFACE_KEYWORDS = ["method", "static method", "cxx_only", "self", "softc", "errno", "version", "default"]
FOREIGN_KEYWORDS = ["driver", "softc", "implements"]
TYPE_KEYWORDS = sorted(BUILTINS) + ["ptr<>", "cptr<>", "fn()", "span<>", "result<>", "cresult<>", "ref<>", "str"]

CK_KEYWORD, CK_CLASS, CK_TYPE = 14, 7, 25


def completions(mod: Module, line_prefix: str, inside: str) -> List[dict]:
    """inside is 'top', 'interface' or 'foreign' (where the cursor is)."""
    words = line_prefix.replace("<", " ").replace(",", " ").split()
    last = words[-1] if words else ""
    wants_iface = last in ("implements", "ref") or line_prefix.rstrip().endswith(("ref<", "implements"))
    ifaces = [{"label": n, "kind": CK_CLASS, "detail": "interface"} for n in sorted(mod.interfaces)]
    if wants_iface or line_prefix.rstrip().endswith(","):
        if wants_iface or "implements" in words:
            return ifaces
    if last == "errno" or line_prefix.rstrip().endswith("errno"):
        return [{"label": k, "kind": CK_KEYWORD} for k in ("positive", "negative")]
    if "->" in line_prefix or ":" in line_prefix.replace("::", ""):
        return [{"label": k, "kind": CK_TYPE} for k in TYPE_KEYWORDS] + [
            {"label": n, "kind": CK_TYPE, "detail": "enum/struct"} for n in sorted(mod.types)
        ]
    kws = {"top": TOP_KEYWORDS, "interface": INTERFACE_KEYWORDS, "foreign": FOREIGN_KEYWORDS}[inside]
    return [{"label": k, "kind": CK_KEYWORD} for k in kws]


def in_comment_or_verbatim(mod: Module, line_prefix: str, pos: Pos) -> bool:
    """True where completion is noise: after a '#' comment start, inside a string, or in a header/code body."""
    quotes = 0
    for ch in line_prefix:
        if ch == "#" and quotes % 2 == 0:
            return True
        if ch == '"':
            quotes += 1
    if quotes % 2 == 1:
        return True
    return any(v.range.start < pos < v.range.end for v in mod.file.verbatims)


def block_at(mod: Module, pos: Pos) -> str:
    for i in mod.file.interfaces:
        if i.range.start < pos < i.range.end:
            return "interface"
    for c in mod.file.foreign:
        if c.range.start < pos < c.range.end:
            return "foreign"
    return "top"


# ---- formatting ------------------------------------------------------------------------------------------


def format_text(text: str, indent: int = 2) -> str:
    """Re-indent by brace depth; verbatim bodies are untouched; trailing whitespace is removed."""
    tokens, _ = lx.lex(text)
    lines = text.split("\n")
    verbatim_lines = set()
    for t in tokens:
        if t.kind == lx.VERBATIM:
            verbatim_lines.update(range(t.range.start.line, t.range.end.line))
    depth_at: Dict[int, int] = {}
    depth = 0
    first_on_line: Dict[int, lx.Token] = {}
    for t in tokens:
        if t.kind == lx.EOF:
            continue
        ln = t.range.start.line
        if ln not in first_on_line and ln not in verbatim_lines:
            first_on_line[ln] = t
            depth_at[ln] = depth
        if t.kind == lx.PUNCT and t.text == "{":
            depth += 1
        elif t.kind == lx.PUNCT and t.text == "}":
            depth = max(0, depth - 1)
            if first_on_line.get(ln) is t:
                depth_at[ln] = depth
    out: List[str] = []
    for i, line in enumerate(lines):
        if i in verbatim_lines:
            out.append(line)
            continue
        stripped = line.strip()
        if not stripped:
            out.append("")
        elif i in depth_at:
            out.append(" " * (indent * depth_at[i]) + stripped)
        else:
            out.append(line.rstrip())
    return "\n".join(out)


def valid_new_name(name: str) -> bool:
    return valid_name(name)
