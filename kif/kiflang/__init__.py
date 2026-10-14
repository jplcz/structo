# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""kif language front end: lexer, parser and checker for .kif files (see docs/kif-language.md)."""

from .checker import Module, analyze
from .diagnostics import ERROR, WARNING, Diagnostic

__all__ = ["analyze", "Module", "Diagnostic", "ERROR", "WARNING"]
