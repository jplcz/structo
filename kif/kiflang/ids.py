# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Method ids and signature hashes (docs/kif-language.md section 5)."""

from __future__ import annotations

from .ast import Method

_FNV_OFFSET = 0xCBF29CE484222325
_FNV_PRIME = 0x100000001B3


def fnv1a64(text: str) -> int:
    h = _FNV_OFFSET
    for b in text.encode("utf-8"):
        h = ((h ^ b) * _FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def method_id(interface: str, method: str) -> int:
    return fnv1a64(f"{interface}::{method}")


def signature_text(interface: str, m: Method, errno: str = "positive", version: int = 1) -> str:
    """The text a method's signature hash is taken over. `errno` matters only for cresult<> returns and `version`
    only when it is not 1, so existing signatures keep their hashes."""
    params = ",".join(p.type.text() for p in m.params)
    ret = m.ret.text() if m.ret else "?"
    text = f"{interface}::{m.name.text}({params})->{ret};{'static' if m.static else 'instance'}"
    if m.ret is not None and m.ret.kind == "cresult":
        text += f";errno={errno}"
    if version != 1:
        text += f";v={version}"
    return text


def signature_hash(interface: str, m: Method, errno: str = "positive", version: int = 1) -> int:
    return fnv1a64(signature_text(interface, m, errno, version))
