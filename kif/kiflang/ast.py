# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Syntax tree. Every node carries source ranges so tools can map results back to the text."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import List, Optional

from .source import Range

BUILTINS = frozenset(
    "void bool int i8 i16 i32 i64 u8 u16 u32 u64 usize isize cstr".split()
)
INT_BUILTINS = frozenset("int i8 i16 i32 i64 u8 u16 u32 u64 usize isize".split())
# C++-only types: no C spelling. `str` has no arguments; `span`/`result` hold one type; `ref` names an interface.
CXX_ONLY_TYPES = frozenset({"span", "result", "ref", "str"})
# `cresult<void>` / `cresult<i32>`: a C-visible status. In C a plain `int` whose encoding the interface's `errno`
# clause chooses; in C++ `reloco::result<void>` / `reloco::result<int>`.
CRESULT_INNER = frozenset({"void", "int", "i32"})
ERRNO_STYLES = ("positive", "negative")
# Words that start a C type or declaration. Not keywords of the language, but they cannot name anything either.
C_WORDS = frozenset({"const", "struct", "union", "enum"})

# Single source of truth for the editor grammars: kif/kif-editor/gen_syntax.py generates every highlighter from it.
KEYWORD_GROUPS = {
    "declaration": "interface foreign enum struct import include namespace header code".split(),
    "clause": "cxx_only self softc errno version driver implements".split(),
    "member": "method static default class".split(),
    "reserved": "register block generic".split(),
    "type": "ptr cptr fn span result cresult ref str".split(),
    "value": "positive negative".split(),
}
# `struct`/`enum` start C types too (`softc struct x`), so they are C_WORDS rather than keywords; the value words
# (`positive`, `negative`) are only special after `errno`.
KEYWORDS = (
    frozenset(w for g in ("declaration", "clause", "member", "reserved", "type") for w in KEYWORD_GROUPS[g])
    - {"enum", "struct"}
) | BUILTINS


@dataclass
class Name:
    text: str
    range: Range


@dataclass
class Type:
    """kind: builtin | ptr | cptr | fn | span | result | cresult | ref | str | c.

    For ptr/cptr/span/result/cresult args holds the single inner type; for fn it holds the parameters and ret the result;
    for ref ref_name holds the interface name; for c text holds the canonical spelling.
    """

    kind: str
    range: Range
    name: str = ""
    args: List["Type"] = field(default_factory=list)
    ret: Optional["Type"] = None
    ref_name: Optional[Name] = None

    def text(self) -> str:
        """Canonical spelling used in signature hashes."""
        k = self.kind
        if k in ("builtin", "c"):
            return self.name
        if k == "fn":
            return f"fn({','.join(a.text() for a in self.args)})->{self.ret.text() if self.ret else '?'}"
        if k == "ref":
            return f"ref<{self.ref_name.text if self.ref_name else '?'}>"
        if k == "str":
            return "str"
        return f"{k}<{self.args[0].text() if self.args else '?'}>"


@dataclass
class Param:
    name: Name
    type: Type


@dataclass
class Method:
    name: Name
    static: bool
    params: List[Param]
    ret: Optional[Type]
    has_default: bool
    default_symbol: Optional[Name]
    range: Range


@dataclass
class Interface:
    name: Name
    cxx_only: bool
    self_type: Optional[Type]
    softc_type: Optional[Type]
    methods: List[Method]
    range: Range
    errno_style: Optional[Name] = None  # `errno positive|negative`: how cresult returns encode errors in C
    version: Optional[int] = None  # `version N` (None means 1)
    version_range: Optional[Range] = None


@dataclass
class EnumMember:
    name: Name
    value: Optional[int]  # as written; None means previous + 1
    range: Range
    resolved: int = 0  # filled in by the checker


@dataclass
class EnumDecl:
    name: Name
    underlying: Optional[Type]  # None means i32
    members: List[EnumMember]
    range: Range


@dataclass
class StructDecl:
    name: Name
    fields: List[Param]
    range: Range


@dataclass
class ForeignClass:
    name: Name
    drivers: List[Name]
    softcs: List[Type]
    implements: List[Name]
    range: Range


@dataclass
class Namespace:
    parts: List[Name]
    range: Range


@dataclass
class Import:
    path: str
    range: Range


@dataclass
class Include:
    text: str
    range: Range


@dataclass
class Verbatim:
    kind: str
    text: str
    range: Range
    keyword_range: Range


@dataclass
class KifFile:
    namespaces: List[Namespace] = field(default_factory=list)
    imports: List[Import] = field(default_factory=list)
    includes: List[Include] = field(default_factory=list)
    verbatims: List[Verbatim] = field(default_factory=list)
    interfaces: List[Interface] = field(default_factory=list)
    foreign: List[ForeignClass] = field(default_factory=list)
    enums: List[EnumDecl] = field(default_factory=list)
    structs: List[StructDecl] = field(default_factory=list)
    # Declaration order of interfaces/foreign classes/imports, used for "declare before use".
    order: List[object] = field(default_factory=list)
