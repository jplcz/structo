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


def signature_text(interface: str, m: Method) -> str:
    params = ",".join(p.type.text() for p in m.params)
    ret = m.ret.text() if m.ret else "?"
    return f"{interface}::{m.name.text}({params})->{ret};{'static' if m.static else 'instance'}"


def signature_hash(interface: str, m: Method) -> int:
    return fnv1a64(signature_text(interface, m))
