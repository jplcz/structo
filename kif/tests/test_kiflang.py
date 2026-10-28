# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Tests for the kif front end: one case per diagnostic code plus ids, recovery and imports."""

import os
import subprocess
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from kiflang import analyze  # noqa: E402
from kiflang.__main__ import make_resolver  # noqa: E402
from kiflang.ids import fnv1a64, method_id, signature_text  # noqa: E402

SAMPLES = os.path.join(os.path.dirname(__file__), "..", "kif-editor", "samples")
OK = "interface a {\n  method m() -> void;\n}\n"


def codes(text, files=None):
    files = files or {}

    def resolver(_key, path):
        return (path, files[path]) if path in files else None

    return [d.code for d in analyze("main.kif", text, resolver).diagnostics]


def wrap(body, head="interface a"):
    return f"{head} {{\n  {body}\n}}\n"


class Codes(unittest.TestCase):
    def test_clean(self):
        self.assertEqual(codes(OK), [])

    def test_kif001_syntax(self):
        self.assertIn("KIF001", codes(wrap("method m( -> void;")))
        self.assertIn("KIF001", codes("bogus;"))
        self.assertIn("KIF001", codes(wrap("method m() -> void")))

    def test_kif002_unterminated_verbatim(self):
        self.assertIn("KIF002", codes("header {\nint x;\n"))

    def test_kif003_names(self):
        for bad in ("Foo", "a__b", "a_", "9a", "method", "int"):
            self.assertIn("KIF003", codes(wrap("method %s() -> void;" % bad)), bad)

    def test_kif004_invalid_char(self):
        self.assertIn("KIF004", codes("interface a { @ }"))

    def test_kif010_duplicates(self):
        self.assertIn("KIF010", codes(OK + OK))
        self.assertIn("KIF010", codes(wrap("method m() -> void; method m() -> void;")))
        self.assertIn("KIF010", codes(wrap("method m(x: int, x: int) -> void;")))

    def test_kif011_undeclared(self):
        self.assertIn("KIF011", codes(wrap("method m(r: ref<nope>) -> void;", "interface a cxx_only")))
        self.assertIn("KIF011", codes("foreign class c {\n driver d;\n softc struct s;\n implements nope;\n}\n"))

    def test_kif012_import(self):
        self.assertIn("KIF012", codes('import "missing.kif";'))
        files = {"b.kif": 'import "main.kif";'}
        resolver_codes = analyze("main.kif", 'import "b.kif";', lambda k, p: ("main.kif", "") if p == "main.kif" else (p, files[p]))
        self.assertTrue(any(d.code == "KIF012" for d in resolver_codes.imports["b.kif"].diagnostics))

    def test_kif013_namespace(self):
        self.assertIn("KIF013", codes("namespace a;\nnamespace b;\n"))

    def test_kif020_missing_return(self):
        self.assertIn("KIF020", codes(wrap("method m();")))

    def test_kif021_too_many_params(self):
        params = ", ".join(f"p{i}: int" for i in range(17))
        self.assertIn("KIF021", codes(wrap(f"method m({params}) -> void;")))
        params = ", ".join(f"p{i}: int" for i in range(16))
        self.assertNotIn("KIF021", codes(wrap(f"method m({params}) -> void;")))

    def test_kif022_bare_default(self):
        self.assertIn("KIF022", codes(wrap("method m() -> struct s default;")))
        self.assertIn("KIF022", codes(wrap("method m() -> result<u8> default;", "interface a cxx_only")))
        self.assertEqual(codes(wrap("method m() -> u32 default;")), [])
        self.assertEqual(codes(wrap("method m() -> struct s * default;")), [])

    def test_kif023_default_symbol(self):
        self.assertIn("KIF023", codes(wrap('method m() -> int default "x";')))
        self.assertIn("KIF023", codes(wrap("method m() -> int default 9x;")))

    def test_kif030_cxx_in_c_interface(self):
        self.assertIn("KIF030", codes(wrap("method m() -> result<u8>;")))
        self.assertNotIn("KIF030", codes(wrap("method m() -> result<u8>;", "interface a cxx_only")))

    def test_kif031_nested(self):
        self.assertIn("KIF031", codes(wrap("method m(p: ptr<span<u8>>) -> void;", "interface a cxx_only")))
        self.assertIn("KIF031", codes(wrap("method m(f: fn(span<u8>) -> void) -> void;", "interface a cxx_only")))

    def test_kif032_malformed_c_type(self):
        self.assertIn("KIF032", codes(wrap("method m(x: const) -> void;")))
        self.assertIn("KIF032", codes(wrap("method m(x: void) -> void;")))
        self.assertNotIn("KIF032", codes(wrap("method m(x: ptr<void>) -> void;")))

    def test_kif040_symbol_collision(self):
        text = "interface a_b {\n method c() -> void;\n}\ninterface a {\n method b_c() -> void;\n}\n"
        self.assertIn("KIF040", codes(text))

    def test_kif041_id_collision(self):
        # Ids are 64-bit hashes; force the check path by monkey-patching.
        import kiflang.checker as ck

        real = ck.method_id
        ck.method_id = lambda i, m: 1
        try:
            self.assertIn("KIF041", codes(wrap("method x() -> void; method y() -> void;")))
        finally:
            ck.method_id = real

    def test_kif050_foreign(self):
        self.assertIn("KIF050", codes("foreign class c {\n softc struct s;\n}\n"))
        self.assertIn("KIF050", codes("foreign class c {\n driver a;\n driver b;\n softc struct s;\n}\n"))

    def test_kif051_foreign_cxx_only(self):
        text = OK.replace("interface a", "interface a cxx_only") + "foreign class c {\n driver d;\n softc struct s;\n implements a;\n}\n"
        self.assertIn("KIF051", codes(text))

    def test_warnings(self):
        self.assertIn("KIFW001", codes("interface a {\n}\n"))
        self.assertNotIn("KIFW001", codes("interface a softc struct s {\n}\n"))
        self.assertIn("KIFW002", codes("code {\nint x;\n}\n" + OK.replace("interface a", "interface a cxx_only")))
        self.assertNotIn("KIFW002", codes("code {\nint x;\n}\n" + OK))


class Behaviour(unittest.TestCase):
    def test_recovery_keeps_later_declarations(self):
        mod = analyze("m.kif", "interface a {\n method bad( ;\n method ok() -> void;\n}\ninterface b {\n}\n")
        self.assertEqual([m.name.text for m in mod.interfaces["a"].node.methods], ["ok"])
        self.assertIn("b", mod.interfaces)

    def test_import_makes_names_visible(self):
        files = {"d.kif": "interface d {\n method p() -> int;\n}\n"}
        self.assertEqual(codes('import "d.kif";\nforeign class c {\n driver x;\n softc struct s;\n implements d;\n}\n', files), [])
        self.assertIn("KIF011", codes('foreign class c {\n driver x;\n softc struct s;\n implements d;\n}\n', files))

    def test_fnv1a64_known_vectors(self):
        self.assertEqual(fnv1a64(""), 0xCBF29CE484222325)
        self.assertEqual(fnv1a64("a"), 0xAF63DC4C8601EC8C)
        self.assertEqual(fnv1a64("foobar"), 0x85944171F73967E8)

    def test_signature_text(self):
        mod = analyze("m.kif", "interface mmio {\n method read(o: u32, w: u8, out: ptr<u64>) -> int;\n static method match(id: u32) -> int;\n}\n")
        ms = mod.interfaces["mmio"].node.methods
        self.assertEqual(signature_text("mmio", ms[0]), "mmio::read(u32,u8,ptr<u64>)->int;instance")
        self.assertEqual(signature_text("mmio", ms[1]), "mmio::match(u32)->int;static")
        self.assertEqual(method_id("mmio", "read"), fnv1a64("mmio::read"))

    def test_c_type_spelling(self):
        mod = analyze("m.kif", "interface a {\n method m(p: const struct foo **) -> void;\n}\n")
        self.assertEqual(mod.interfaces["a"].node.methods[0].params[0].type.text(), "const struct foo **")

    def test_verbatim_not_parsed(self):
        self.assertEqual(codes("header {\n} not a closer\n int x = @;\n}\n" + OK), [])

    def test_sample_checks_clean(self):
        path = os.path.join(SAMPLES, "example.kif")
        with open(path, encoding="utf-8") as f:
            mod = analyze(os.path.realpath(path), f.read(), make_resolver([]))
        self.assertEqual([d.format("x") for d in mod.diagnostics], [])


class Highlighters(unittest.TestCase):
    def test_generated_word_lists_are_current(self):
        """The editor grammars' keyword lists come from kiflang/ast.py; run kif-editor/gen_syntax.py after changing them."""
        gen = os.path.join(os.path.dirname(__file__), "..", "kif-editor", "gen_syntax.py")
        r = subprocess.run([sys.executable, gen, "--check"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)


class V1Features(unittest.TestCase):
    def test_clean(self):
        src = (
            "enum mode : u8 { off, on = 5, run }\nstruct lim { lo: i32; hi: i32; }\n"
            "interface a errno negative version 2 {\n  method m(x: mode, l: cptr<lim>) -> cresult<i32>;\n}\n"
            "interface b errno positive {\n  method p() -> cresult<int>;\n}\n"
        )
        self.assertEqual(codes(src), [])

    def test_enum_values_resolve(self):
        mod = analyze("m.kif", "enum e : i8 { a = -2, b, c = 10, d }\n")
        self.assertEqual([m.resolved for m in mod.file.enums[0].members], [-2, -1, 10, 11])

    def test_enum_errors(self):
        self.assertIn("KIF060", codes("enum e : ptr<u8> { a }\n"))
        self.assertIn("KIF061", codes("enum e : u8 { a = 256 }\n"))
        self.assertIn("KIF061", codes("enum e : u8 { a = -1 }\n"))
        self.assertIn("KIF062", codes("enum e { }\n"))
        self.assertIn("KIF010", codes("enum e { a, a }\n"))
        self.assertIn("KIF010", codes("enum e { a }\nstruct e { x: int; }\n"))

    def test_struct_errors(self):
        self.assertIn("KIF062", codes("struct s { }\n"))
        self.assertIn("KIF063", codes("struct s { x: str; }\n"))
        self.assertIn("KIF063", codes("struct s { x: s; }\n"))

    def test_cresult_errors(self):
        self.assertIn("KIF033", codes(wrap("method m() -> cresult<u8>;")))
        self.assertIn("KIF035", codes(wrap("method m(x: cresult<void>) -> void;")))
        self.assertIn("KIF035", codes(wrap("method m(x: ptr<cresult<void>>) -> void;")))
        self.assertEqual(codes(wrap("method m() -> cresult<i32>;")), [])  # a value is fine under either style

    def test_errno_clause(self):
        self.assertIn("KIF037", codes(wrap("method m() -> cresult<void>;", "interface a errno sideways")))
        self.assertIn("KIFW003", codes(wrap("method m() -> int;", "interface a errno negative")))

    def test_version(self):
        self.assertIn("KIF038", codes(wrap("method m() -> void;", "interface a version 0")))
        self.assertIn("KIF001", codes(wrap("method m() -> void;", "interface a version x")))

    def test_str_is_cxx_only(self):
        self.assertIn("KIF030", codes(wrap("method m(s: str) -> void;")))
        self.assertEqual(codes(wrap("method m(s: str) -> void;", "interface a cxx_only")), [])
        self.assertIn("KIF022", codes(wrap("method m() -> str default;", "interface a cxx_only")))

    def test_bare_default_for_types(self):
        self.assertEqual(codes("enum e { a }\ninterface i {\n  method m() -> e default;\n}\n"), [])
        self.assertIn("KIF022", codes("struct s { x: int; }\ninterface i {\n  method m() -> s default;\n}\n"))

    def test_signature_text_suffixes(self):
        mod = analyze("m.kif", "interface a errno negative version 3 {\n  method m() -> cresult<void>;\n}\n")
        m = mod.file.interfaces[0].methods[0]
        self.assertEqual(signature_text("a", m), "a::m()->cresult<void>;instance;errno=positive")
        self.assertEqual(signature_text("a", m, "negative", 3), "a::m()->cresult<void>;instance;errno=negative;v=3")


if __name__ == "__main__":
    unittest.main()
