# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Diagnostics (docs/kif-language.md section 7)."""

from __future__ import annotations

from dataclasses import dataclass

from .source import Range

ERROR = 1
WARNING = 2


@dataclass(frozen=True)
class Diagnostic:
    range: Range
    severity: int
    code: str
    message: str

    def format(self, path: str) -> str:
        kind = "error" if self.severity == ERROR else "warning"
        return f"{path}:{self.range.start.line + 1}:{self.range.start.col + 1}: {kind} {self.code}: {self.message}"


def error(rng: Range, code: str, message: str) -> Diagnostic:
    return Diagnostic(rng, ERROR, code, message)


def warning(rng: Range, code: str, message: str) -> Diagnostic:
    return Diagnostic(rng, WARNING, code, message)
