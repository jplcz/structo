# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""kif language server: JSON-RPC 2.0 over stdio (LSP), standard library only."""

from __future__ import annotations

import json
import os
import sys
from typing import Any, Dict, List, Optional, Tuple
from urllib.parse import quote, unquote, urlparse
from urllib.request import url2pathname

from kiflang import ERROR, analyze
from kiflang.checker import Module

from kiflang import cxxpreview, mimport

from . import features as ft

ROOT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def uri_to_path(uri: str) -> str:
    return url2pathname(unquote(urlparse(uri).path))


def path_to_uri(path: str) -> str:
    return "file://" + quote(os.path.abspath(path))


class Server:
    """Transport-independent core: handle() takes one decoded message and returns the messages to send."""

    def __init__(self) -> None:
        self.docs: Dict[str, str] = {}
        self.versions: Dict[str, int] = {}
        self.include_dirs: List[str] = []
        self.shutdown = False
        self.exit_code: Optional[int] = None

    # ---- analysis ----------------------------------------------------------------------------------------

    def resolve(self, importing_uri: str, path: str) -> Optional[Tuple[str, str]]:
        base = os.path.dirname(uri_to_path(importing_uri))
        for cand in [os.path.join(base, path)] + [os.path.join(d, path) for d in self.include_dirs]:
            uri = path_to_uri(os.path.realpath(cand))
            if uri in self.docs:
                return uri, self.docs[uri]
            if os.path.isfile(cand):
                try:
                    with open(cand, encoding="utf-8") as f:
                        return uri, f.read()
                except OSError:
                    return None
        return None

    def module(self, uri: str) -> Module:
        return analyze(uri, self.docs[uri], self.resolve)

    # ---- dispatch ----------------------------------------------------------------------------------------

    def handle(self, msg: dict) -> List[dict]:
        method = msg.get("method")
        params = msg.get("params") or {}
        if method is None:
            return []
        if "id" in msg:
            fn = getattr(self, "req_" + method.replace("/", "_").replace("$", "_").replace(".", "_"), None)
            if fn is None:
                return [self.error(msg["id"], -32601, f"method not found: {method}")]
            if self.shutdown and method != "shutdown":
                return [self.error(msg["id"], -32600, "server is shutting down")]
            try:
                return [{"jsonrpc": "2.0", "id": msg["id"], "result": fn(params)}]
            except ValueError as e:
                return [self.error(msg["id"], -32602, str(e))]
            except KeyError as e:
                return [self.error(msg["id"], -32602, f"unknown document or missing parameter: {e}")]
        fn = getattr(self, "note_" + method.replace("/", "_").replace("$", "_").replace(".", "_"), None)
        return fn(params) if fn else []

    @staticmethod
    def error(req_id: Any, code: int, message: str) -> dict:
        return {"jsonrpc": "2.0", "id": req_id, "error": {"code": code, "message": message}}

    # ---- lifecycle ---------------------------------------------------------------------------------------

    def req_initialize(self, p: dict) -> dict:
        opts = p.get("initializationOptions") or {}
        self.include_dirs = list(opts.get("includeDirs", []))
        return {
            "capabilities": {
                "textDocumentSync": {"openClose": True, "change": 1},
                "documentSymbolProvider": True,
                "definitionProvider": True,
                "hoverProvider": True,
                "referencesProvider": True,
                "renameProvider": {"prepareProvider": True},
                "foldingRangeProvider": True,
                "documentFormattingProvider": True,
                "completionProvider": {"triggerCharacters": ["<", " ", ":"]},
            },
            "serverInfo": {"name": "kif-lsp", "version": "0.1.0"},
        }

    def req_shutdown(self, _p: dict) -> None:
        self.shutdown = True
        return None

    def note_exit(self, _p: dict) -> List[dict]:
        self.exit_code = 0 if self.shutdown else 1
        return []

    # ---- document sync -----------------------------------------------------------------------------------

    def note_textDocument_didOpen(self, p: dict) -> List[dict]:
        d = p["textDocument"]
        self.docs[d["uri"]] = d["text"]
        self.versions[d["uri"]] = d.get("version", 0)
        return self.publish_all()

    def note_textDocument_didChange(self, p: dict) -> List[dict]:
        uri = p["textDocument"]["uri"]
        changes = p["contentChanges"]
        if changes:
            self.docs[uri] = changes[-1]["text"]
        self.versions[uri] = p["textDocument"].get("version", 0)
        return self.publish_all()

    def note_textDocument_didClose(self, p: dict) -> List[dict]:
        uri = p["textDocument"]["uri"]
        self.docs.pop(uri, None)
        self.versions.pop(uri, None)
        out = [self.notification("textDocument/publishDiagnostics", {"uri": uri, "diagnostics": []})]
        return out + self.publish_all()

    def publish_all(self) -> List[dict]:
        """Re-analyse every open document: an edit can change diagnostics in files that import it."""
        out = []
        for uri in list(self.docs):
            mod = self.module(uri)
            diags = [
                {
                    "range": ft.lsp_range(d.range),
                    "severity": d.severity,
                    "code": d.code,
                    "source": "kif",
                    "message": d.message,
                }
                for d in mod.diagnostics
            ]
            out.append(self.notification("textDocument/publishDiagnostics", {"uri": uri, "diagnostics": diags}))
        return out

    @staticmethod
    def notification(method: str, params: dict) -> dict:
        return {"jsonrpc": "2.0", "method": method, "params": params}

    def req_kif_importM(self, p: dict) -> dict:
        """Custom request: convert the text of a FreeBSD .m file to .kif (used by the editor preview)."""
        res = mimport.convert(p["text"], p.get("name", "input.m"))
        return {"kif": res.kif, "warnings": [{"line": ln, "message": m} for ln, m in res.warnings]}

    def req_kif_cxxPreview(self, p: dict) -> dict:
        """Custom request: the C++ header preview of an open .kif ({uri}) or of loose text ({text, name})."""
        if p.get("uri") in self.docs:
            mod, name = self.module(p["uri"]), uri_to_path(p["uri"])
        else:
            name = p.get("name", "input.kif")
            mod = analyze(name, p["text"])
        errors = sum(1 for d in mod.diagnostics if d.severity == ERROR)
        return {"cpp": cxxpreview.render(mod, name), "source": cxxpreview.render_source(mod, name), "errors": errors}

    # ---- requests ----------------------------------------------------------------------------------------

    def req_textDocument_documentSymbol(self, p: dict) -> list:
        return ft.document_symbols(self.module(p["textDocument"]["uri"]))

    def req_textDocument_foldingRange(self, p: dict) -> list:
        return ft.folding_ranges(self.module(p["textDocument"]["uri"]))

    def req_textDocument_hover(self, p: dict) -> Optional[dict]:
        return ft.hover(self.module(p["textDocument"]["uri"]), ft.lsp_pos(p["position"]))

    def req_textDocument_definition(self, p: dict) -> Optional[dict]:
        res = ft.definition(self.module(p["textDocument"]["uri"]), ft.lsp_pos(p["position"]))
        if res is None:
            return None
        uri, rng = res
        return {"uri": uri, "range": ft.lsp_range(rng)}

    def all_occurrences(self, key: tuple, kind: str) -> List[dict]:
        out = []
        for uri in self.docs:
            for k, dkey, rng, _decl in ft.occurrences(self.module(uri)):
                if k == kind and dkey == key:
                    out.append({"uri": uri, "range": ft.lsp_range(rng)})
        return out

    def req_textDocument_references(self, p: dict) -> list:
        occ = ft.occurrence_at(self.module(p["textDocument"]["uri"]), ft.lsp_pos(p["position"]))
        if occ is None:
            return []
        return self.all_occurrences(occ[1], occ[0])

    def req_textDocument_prepareRename(self, p: dict) -> Optional[dict]:
        occ = ft.occurrence_at(self.module(p["textDocument"]["uri"]), ft.lsp_pos(p["position"]))
        return {"range": ft.lsp_range(occ[2]), "placeholder": occ[1][-1]} if occ else None

    def req_textDocument_rename(self, p: dict) -> Optional[dict]:
        new = p["newName"]
        if not ft.valid_new_name(new):
            raise ValueError(f"{new!r} is not a valid kif name")
        occ = ft.occurrence_at(self.module(p["textDocument"]["uri"]), ft.lsp_pos(p["position"]))
        if occ is None:
            return None
        changes: Dict[str, List[dict]] = {}
        for loc in self.all_occurrences(occ[1], occ[0]):
            changes.setdefault(loc["uri"], []).append({"range": loc["range"], "newText": new})
        return {"changes": changes}

    def req_textDocument_completion(self, p: dict) -> list:
        uri = p["textDocument"]["uri"]
        mod = self.module(uri)
        pos = ft.lsp_pos(p["position"])
        lines = self.docs[uri].split("\n")
        prefix = lines[pos.line][: pos.col] if pos.line < len(lines) else ""
        if ft.in_comment_or_verbatim(mod, prefix, pos):
            return []
        return ft.completions(mod, prefix, ft.block_at(mod, pos))

    def req_textDocument_formatting(self, p: dict) -> list:
        text = self.docs[p["textDocument"]["uri"]]
        new = ft.format_text(text, int((p.get("options") or {}).get("tabSize", 2)) or 2)
        if new == text:
            return []
        lines = text.split("\n")
        end = {"line": len(lines) - 1, "character": len(lines[-1])}
        return [{"range": {"start": {"line": 0, "character": 0}, "end": end}, "newText": new}]


# ---- stdio transport -------------------------------------------------------------------------------------


def read_message(stream) -> Optional[dict]:
    length = None
    while True:
        line = stream.readline()
        if not line:
            return None
        line = line.strip()
        if not line:
            break
        name, _, value = line.decode("ascii", "replace").partition(":")
        if name.lower() == "content-length":
            length = int(value.strip())
    if length is None:
        return None
    return json.loads(stream.read(length).decode("utf-8"))


def write_message(stream, msg: dict) -> None:
    body = json.dumps(msg, separators=(",", ":")).encode("utf-8")
    stream.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
    stream.flush()


def main() -> int:
    server = Server()
    stdin, stdout = sys.stdin.buffer, sys.stdout.buffer
    while server.exit_code is None:
        msg = read_message(stdin)
        if msg is None:
            return 1
        try:
            replies = server.handle(msg)
        except Exception as e:  # keep the server alive on a bad request
            replies = [Server.error(msg["id"], -32603, f"internal error: {e}")] if "id" in msg else []
        for r in replies:
            write_message(stdout, r)
    return server.exit_code


if __name__ == "__main__":
    sys.exit(main())
