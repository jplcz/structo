# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Tests for the FreeBSD .m to .kif importer (the .m text here is written for the test, in the makeobjops format)."""

import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from kiflang import analyze  # noqa: E402
from kiflang.mimport import convert  # noqa: E402

SAMPLE = """\
#
# comment line
#
INTERFACE widget;

CODE {
	static int
	widget_attach_default(device_t dev)
	{
		return (0);
	}
}

HEADER {
	#include <sys/types.h>
}

/**
 * @brief Reads a register.
 */
METHOD int read {
	device_t dev;
	uint32_t off;
	uint8_t *out;
	const char *label;
	struct res * const r;
};

METHOD void reset {
	device_t dev;
} DEFAULT widget_reset_default;

STATICMETHOD int match {
	uint32_t id;
	unsigned long flags;
};

METHOD int register {
	device_t dev;
	int default;
	void *_cookie;
	const void *cptr;
};
"""


def kif_of(text):
    return convert(text, "widget_if.m")


class MImport(unittest.TestCase):
    def setUp(self):
        self.res = kif_of(SAMPLE)
        self.kif = self.res.kif

    def test_output_checks_clean(self):
        mod = analyze("w.kif", self.kif)
        self.assertEqual([d.format("w") for d in mod.diagnostics if d.severity == 1], [])

    def test_interface_self_and_methods(self):
        self.assertIn("interface widget self device_t {", self.kif)
        self.assertIn("method read(off: u32, out: ptr<u8>, label: cstr, r: ptr<struct res>) -> int;", self.kif)
        self.assertIn("method reset() -> void default widget_reset_default;", self.kif)

    def test_static_keeps_all_params(self):
        self.assertIn("static method match(id: u32, flags: kif_unsigned_long) -> int;", self.kif)
        self.assertIn("typedef unsigned long kif_unsigned_long;", self.kif)

    def test_keyword_names_renamed_and_reported(self):
        self.assertIn("method register_m(default_arg: int, cookie: ptr<void>, cptr_arg: cptr<void>) -> int;", self.kif)
        msgs = " ".join(m for _, m in self.res.warnings)
        self.assertIn("'register' renamed to 'register_m'", msgs)
        self.assertIn("'default' renamed to 'default_arg'", msgs)
        self.assertNotIn("'_cookie'", msgs)

    def test_doc_comment_becomes_comment(self):
        self.assertIn("# @brief Reads a register.", self.kif)

    def test_verbatim_keeps_indentation(self):
        # A column-1 '}' would end the block early in kif, so the body must stay indented.
        self.assertIn("code {\n\tstatic int\n\twidget_attach_default(device_t dev)\n\t{\n\t\treturn (0);\n\t}\n}\n", self.kif)
        self.assertIn("header {\n\t#include <sys/types.h>\n}\n", self.kif)

    def test_prolog_epilog_reported(self):
        res = kif_of("INTERFACE a;\nPROLOG {\n\tx;\n}\nMETHOD void m {\n\tdevice_t d;\n};\n")
        self.assertTrue(any("PROLOG" in m for _, m in res.warnings))

    def test_function_pointer_parameter_left_as_comment(self):
        res = kif_of("INTERFACE a;\nMETHOD void m {\n\tdevice_t d;\n\tvoid (*cb)(int);\n};\n")
        self.assertIn("# TODO unconverted:", res.kif)
        self.assertEqual([d for d in analyze("a.kif", res.kif).diagnostics if d.severity == 1], [])

    def test_void_pointer_self_is_dropped(self):
        res = kif_of("INTERFACE a;\nMETHOD int m {\n\tvoid *obj;\n};\n")
        self.assertNotIn(" self ", res.kif)
        self.assertEqual([d for d in analyze("a.kif", res.kif).diagnostics if d.severity == 1], [])

    def test_kobj_t_self_is_default(self):
        self.assertNotIn(" self ", kif_of("INTERFACE a;\nMETHOD int m {\n\tkobj_t o;\n};\n").kif)

    def test_invalid_line_warns(self):
        res = kif_of("INTERFACE a;\nBOGUS\n")
        self.assertTrue(any("invalid line" in m for _, m in res.warnings))

    def test_comments_stay_above_their_item(self):
        res = kif_of("# licence\n\n/** group */\nINTERFACE a;\n# about hdr\nHEADER {\n\tx\n}\n"
                     "/** doc m */\nMETHOD int m {\n\tdevice_t d;\n\tvoid (*cb)(int);\n};\n")
        k = res.kif
        self.assertLess(k.index("# group"), k.index("interface a"))
        self.assertLess(k.index("# about hdr"), k.index("header {"))
        self.assertNotIn("licence", k)
        self.assertLess(k.index("# doc m"), k.index("# TODO unconverted: METHOD"))

    def test_blank_lines_between_commented_methods_and_paragraphs(self):
        res = kif_of("INTERFACE a;\n/**\n * first\n *\n * second\n */\nMETHOD int m {\n\tdevice_t d;\n};\n"
                     "/** doc n */\nMETHOD int n {\n\tdevice_t d;\n};\n")
        self.assertIn("  # first\n  #\n  # second\n  method m() -> int;\n\n  # doc n\n  method n() -> int;\n", res.kif)

    def test_second_interface(self):
        res = kif_of("INTERFACE a;\nMETHOD int m {\n\tdevice_t d;\n};\nINTERFACE b;\nMETHOD int m {\n\tdevice_t d;\n};\n")
        self.assertIn("interface a self device_t {", res.kif)
        self.assertIn("interface b self device_t {", res.kif)


if __name__ == "__main__":
    unittest.main()
