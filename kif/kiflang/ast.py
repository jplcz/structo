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
CXX_ONLY_TYPES = frozenset({"span", "result", "ref"})
KEYWORDS = frozenset(
    (
        "interface method static default cxx_only self softc foreign class driver implements import include "
        "namespace header code register block generic version ptr cptr fn span result ref"
    ).split()
) | BUILTINS


@dataclass
class Name:
    text: str
    range: Range


@dataclass
class Type:
    """kind: builtin | ptr | cptr | fn | span | result | ref | c.

    For ptr/cptr/span/result args holds the single inner type; for fn it holds the parameters and ret the result;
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
    # Declaration order of interfaces/foreign classes/imports, used for "declare before use".
    order: List[object] = field(default_factory=list)
