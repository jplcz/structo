# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Tests for the kif language server core and its stdio framing."""

import io
import json
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.join(os.path.dirname(__file__), "..")
sys.path.insert(0, ROOT)

from kiflsp import features as ft  # noqa: E402
from kiflsp.server import Server, path_to_uri, read_message, write_message  # noqa: E402

URI = "file:///tmp/kif-test/a.kif"
TEXT = (
    "interface a {\n"
    "  method m(x: u32) -> int default;\n"
    "}\n"
    "\n"
    "foreign class c {\n"
    "  driver d;\n"
    "  softc struct s;\n"
    "  implements a;\n"
    "}\n"
)


def call(server, method, params, req_id=1):
    out = server.handle({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params})
    return out[0].get("result", out[0].get("error"))


def opened(text=TEXT, uri=URI):
    s = Server()
    s.handle({"method": "textDocument/didOpen", "params": {"textDocument": {"uri": uri, "text": text, "version": 1}}})
    return s


def at(line, col, uri=URI):
    return {"textDocument": {"uri": uri}, "position": {"line": line, "character": col}}


class Features(unittest.TestCase):
    def test_initialize_capabilities(self):
        caps = call(Server(), "initialize", {})["capabilities"]
        for k in ("definitionProvider", "hoverProvider", "referencesProvider", "documentFormattingProvider"):
            self.assertTrue(caps[k])

    def test_diagnostics_published(self):
        s = Server()
        out = s.handle({"method": "textDocument/didOpen", "params": {"textDocument": {"uri": URI, "text": "interface a { method m(); }"}}})
        diags = out[0]["params"]["diagnostics"]
        self.assertEqual([d["code"] for d in diags], ["KIF020"])
        self.assertEqual(diags[0]["severity"], 1)
        out = s.handle({"method": "textDocument/didChange", "params": {"textDocument": {"uri": URI, "version": 2}, "contentChanges": [{"text": TEXT}]}})
        self.assertEqual(out[0]["params"]["diagnostics"], [])

    def test_symbols(self):
        syms = call(opened(), "textDocument/documentSymbol", {"textDocument": {"uri": URI}})
        self.assertEqual([s["name"] for s in syms], ["a", "c"])
        self.assertEqual(syms[0]["children"][0]["name"], "m")

    def test_hover_method_shows_id_and_signature(self):
        h = call(opened(), "textDocument/hover", at(1, 9))
        self.assertIn("method m(x: u32) -> int default", h["contents"]["value"])
        self.assertIn("a::m(u32)->int;instance", h["contents"]["value"])

    def test_definition_of_implements(self):
        r = call(opened(), "textDocument/definition", at(7, 14))
        self.assertEqual(r["uri"], URI)
        self.assertEqual(r["range"]["start"], {"line": 0, "character": 10})

    def test_references_and_rename(self):
        s = opened()
        self.assertEqual(len(call(s, "textDocument/references", {**at(0, 11), "context": {}})), 2)
        edit = call(s, "textDocument/rename", {**at(0, 11), "newName": "bb"})
        self.assertEqual(len(edit["changes"][URI]), 2)
        bad = call(s, "textDocument/rename", {**at(0, 11), "newName": "Bad"})
        self.assertEqual(bad["code"], -32602)

    def test_definition_across_files(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "dev.kif"), "w", encoding="utf-8") as f:
                f.write("interface dev {\n}\n")
            uri = path_to_uri(os.path.join(d, "main.kif"))
            text = 'import "dev.kif";\nforeign class c {\n driver x;\n softc struct s;\n implements dev;\n}\n'
            s = opened(text, uri)
            r = call(s, "textDocument/definition", at(4, 13, uri))
            self.assertTrue(r["uri"].endswith("dev.kif"))
            r = call(s, "textDocument/definition", at(0, 8, uri))
            self.assertTrue(r["uri"].endswith("dev.kif"))

    def test_completion_contexts(self):
        s = opened()
        labels = lambda r: {i["label"] for i in r}
        self.assertIn("interface", labels(call(s, "textDocument/completion", at(3, 0))))
        self.assertIn("method", labels(call(s, "textDocument/completion", at(1, 2))))
        self.assertIn("driver", labels(call(s, "textDocument/completion", at(5, 2))))

    def test_no_completion_in_comments_strings_or_verbatim(self):
        text = "# note \n" + TEXT + 'import "x\n' + "header {\nint \n}\n"
        s = opened(text)
        self.assertEqual(call(s, "textDocument/completion", at(0, 7)), [])
        self.assertEqual(call(s, "textDocument/completion", at(len(TEXT.split("\n")) + 0, 8)), [])
        self.assertEqual(call(s, "textDocument/completion", at(len(TEXT.split("\n")) + 2, 4)), [])
        s = opened("interface a {\n  method m() -> void; # trailing \n}\n")
        self.assertEqual(call(s, "textDocument/completion", at(1, 30)), [])

    def test_folding(self):
        r = call(opened(), "textDocument/foldingRange", {"textDocument": {"uri": URI}})
        self.assertEqual([x["startLine"] for x in r], [0, 4])

    def test_unknown_method_is_error(self):
        out = Server().handle({"id": 5, "method": "nope", "params": {}})
        self.assertEqual(out[0]["error"]["code"], -32601)

    def test_import_m_request(self):
        res = call(Server(), "kif/importM", {"text": "INTERFACE a;\nMETHOD int m {\n\tdevice_t d;\n};\n", "name": "a_if.m"})
        self.assertIn("interface a self device_t {", res["kif"])
        self.assertEqual(res["warnings"], [])

    def test_cxx_preview_request(self):
        s = opened()
        res = call(s, "kif/cxxPreview", {"uri": URI})
        self.assertIn("struct", res["cpp"])
        self.assertIn("#pragma once", res["cpp"])
        res = call(Server(), "kif/cxxPreview", {"text": "interface a { method m(x: u8) -> bool; }\n", "name": "a.kif"})
        self.assertIn("using sig = bool (std::uint8_t x) noexcept;", res["cpp"])
        self.assertEqual(res["errors"], 0)

    def test_exit_codes(self):
        s = Server()
        call(s, "shutdown", None)
        s.handle({"method": "exit"})
        self.assertEqual(s.exit_code, 0)
        s = Server()
        s.handle({"method": "exit"})
        self.assertEqual(s.exit_code, 1)


class Formatting(unittest.TestCase):
    def test_reindent_keeps_verbatim(self):
        src = "interface a {\nmethod m() -> void;   \n    method n() -> int;\n}\nheader {\n   int  x;\n}\n"
        want = "interface a {\n  method m() -> void;\n  method n() -> int;\n}\nheader {\n   int  x;\n}\n"
        self.assertEqual(ft.format_text(src), want)

    def test_idempotent_and_comments(self):
        src = "# top\ninterface a {\n  # inside\n  method m() -> void;\n}\n"
        self.assertEqual(ft.format_text(src), src)
        self.assertEqual(ft.format_text(ft.format_text(src)), src)


class Transport(unittest.TestCase):
    def test_framing_roundtrip(self):
        buf = io.BytesIO()
        write_message(buf, {"jsonrpc": "2.0", "id": 1, "method": "x", "params": {"s": "żółć"}})
        buf.seek(0)
        self.assertEqual(read_message(buf)["params"]["s"], "żółć")

    def test_real_process_session(self):
        def frame(m):
            b = json.dumps(m).encode()
            return b"Content-Length: %d\r\n\r\n" % len(b) + b

        data = b"".join(
            frame(m)
            for m in (
                {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}},
                {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {"uri": URI, "text": "interface a { method m(); }"}}},
                {"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None},
                {"jsonrpc": "2.0", "method": "exit"},
            )
        )
        p = subprocess.run([sys.executable, os.path.join(ROOT, "kiflsp")], input=data, capture_output=True, timeout=30)
        self.assertEqual(p.returncode, 0, p.stderr)
        stream = io.BytesIO(p.stdout)
        msgs = []
        while (m := read_message(stream)) is not None:
            msgs.append(m)
        self.assertEqual(msgs[0]["result"]["serverInfo"]["name"], "kif-lsp")
        self.assertEqual(msgs[1]["params"]["diagnostics"][0]["code"], "KIF020")


if __name__ == "__main__":
    unittest.main()
