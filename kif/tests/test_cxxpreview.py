# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Tests for the C++ header preview renderer."""

import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from kiflang import analyze  # noqa: E402
from kiflang.cxxpreview import render, render_source  # noqa: E402

SRC = """\
header {
	int dev_write_default(void *obj, const std::uint8_t *v);
}
namespace my::ns;
include <stdint.h>;
interface dev self device_t {
  method read(off: u32, out: ptr<u64>, name: cstr, cb: fn(u8) -> void) -> int;
  method flag() -> bool default;
  method write(v: cptr<u8>) -> int default dev_write_default;
  static method match(id: u32) -> int;
}
interface safe cxx_only {
  method get(n: usize) -> result<u32>;
}
"""


class CxxPreview(unittest.TestCase):
    def setUp(self):
        self.out = render(analyze("d.kif", SRC), "d.kif")

    def test_layout(self):
        self.assertIn("namespace my::ns {", self.out)
        self.assertIn("#include <stdint.h>", self.out)
        self.assertIn("struct dev_if {", self.out)
        self.assertIn("static constexpr std::size_t slots = 4;", self.out)

    def test_signatures(self):
        self.assertIn(
            "using sig = int (std::uint32_t off, std::uint64_t *out, const char *name, void (*cb)(std::uint8_t) noexcept) noexcept;",
            self.out,
        )
        self.assertIn("using sig = reloco::result<std::uint32_t> (std::size_t n) noexcept;", self.out)

    def test_defaults_and_static(self):
        self.assertIn("default_impl = &kif_default_dev_write;  // proxy to 'dev_write_default'", self.out)
        self.assertIn("static bool default_impl(::structo::kobj::kobj_ref) noexcept { return false; }", self.out)
        self.assertIn("static constexpr bool is_static = true;", self.out)

    def test_comments_spacing_dedent_and_file_name(self):
        src = "header {\n\t#include <x.h>\n}\n# the interface\ninterface dev {\n  # reads\n  method a() -> int;\n  method b() -> ptr<void>;\n}\n"
        out = render(analyze("dev_if.kif", src), "dev_if.kif")
        self.assertTrue(out.startswith("// dev_if.hpp -- generated"))
        self.assertIn("\n#include <x.h>\n", out)
        self.assertIn("// the interface\nstruct dev_if {", out)
        self.assertIn("\n\n  // reads\n  struct a {", out)
        self.assertIn("\n\n  struct b {", out)
        self.assertIn("using sig = void *() noexcept;", out)

    def test_default_in_code_block_goes_through_proxy(self):
        src = ("code {\n\tstatic int d(device_t o, int x) { return 0; }\n}\n"
               "interface a self device_t {\n  method m(x: i32) -> int default d;\n  method p() -> ptr<void> default d2;\n}\n")
        mod = analyze("a_if.kif", src)
        hpp, cpp = render(mod, "a_if.kif"), render_source(mod, "a_if.kif")
        self.assertIn('extern "C" {\nKIF_API int kif_default_a_m(::structo::kobj::kobj_ref self, std::int32_t x);', hpp)
        self.assertIn("default_impl = &kif_default_a_m;", hpp)
        self.assertIn("KIF_API void *kif_default_a_p(::structo::kobj::kobj_ref self);", hpp)
        self.assertIn('#ifndef KIF_API\n#define KIF_API __attribute__((visibility("default")))\n#endif', hpp)
        self.assertTrue(cpp.startswith("// a_if.cpp"))
        self.assertIn('#include "a_if.hpp"', cpp)
        self.assertIn("static int d(device_t o, int x)", cpp)
        self.assertIn("KIF_API int kif_default_a_m(::structo::kobj::kobj_ref self, std::int32_t x)\n{\n"
            '  RELOCO_UNSAFE("self is the object the C call dispatched on, of its C self type") '
            "{ return d((device_t)self.obj, x); }\n}", cpp)

    def test_cxx_only_marked_and_deterministic(self):
        self.assertIn("// C++-only interface.\nstruct safe_if {", self.out)
        self.assertEqual(self.out, render(analyze("d.kif", SRC), "d.kif"))

    def test_cxx_only_types_pull_in_their_headers_and_qualify_handle(self):
        self.assertIn("#include <reloco/error.hpp>", self.out)  # result<T>
        self.assertNotIn("#include <reloco/span.hpp>", self.out)  # no span<T> in SRC
        src = "interface b { method size() -> usize; }\ninterface d cxx_only { method f(s: span<u8>, r: ref<b>) -> void; }\n"
        out = render(analyze("d.kif", src), "d.kif")
        self.assertIn("#include <reloco/span.hpp>", out)
        self.assertNotIn("#include <reloco/error.hpp>", out)
        self.assertIn("void (reloco::span<std::uint8_t> s, ::structo::kobj::handle<b_if> r) noexcept;", out)


class NewFeatures(unittest.TestCase):
    SRC = (
        "enum color : u8 { red, green = 3, blue }\n"
        "struct pt { x: int; y: int; }\n"
        "interface a errno negative version 2 { method f(c: color, p: pt) -> cresult<i32> default; }\n"
        "interface b cxx_only { method s(x: str) -> str; method v() -> cresult<void>; }\n"
    )

    def setUp(self):
        self.mod = analyze("n_if.kif", self.SRC)
        self.out = render(self.mod, "n_if.kif")

    def test_clean(self):
        self.assertEqual([d for d in self.mod.diagnostics if d.severity == 1], [])

    def test_enum_and_struct(self):
        self.assertIn("enum class color : std::uint8_t {\n  red = 0,\n  green = 3,\n  blue = 4,\n};", self.out)
        self.assertIn("struct pt {\n  int x = {};\n  int y = {};\n};", self.out)

    def test_cresult_tag(self):
        self.assertIn("using sig = reloco::result<int> (color c, pt p) noexcept;", self.out)
        self.assertIn("using c_sig = int(color c, pt p) noexcept;", self.out)
        self.assertIn("using errno_style = ::structo::kobj::errno_negative;", self.out)
        self.assertIn("using errno_style = ::structo::kobj::errno_positive;", self.out)

    def test_str_version_includes(self):
        self.assertIn("using sig = reloco::string_view (reloco::string_view x) noexcept;", self.out)
        self.assertIn("static constexpr unsigned version = 2;", self.out)
        self.assertIn("#include <reloco/string_view.hpp>", self.out)


if __name__ == "__main__":
    unittest.main()
