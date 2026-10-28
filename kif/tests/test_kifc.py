# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Tests for the kifc command line compiler and both generated backends (compiled with the stub headers)."""

import contextlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(__file__)
sys.path.insert(0, os.path.join(HERE, ".."))

from kiflang import kifc  # noqa: E402

STUBS = os.path.join(HERE, "stubs")
SRC = """\
header {
	typedef struct device *device_t;
	int dev_write_default(void *o, const uint8_t *v);
}
code {
	static int dev_reset_default(device_t d) { return 0; }
}

interface dev self device_t {
  # Reads a register.
  method read(off: u32, out: ptr<u64>) -> int;
  method write(v: cptr<u8>) -> int default dev_write_default;
  method reset() -> int default dev_reset_default;
  method nop() -> void default;
  static method match(id: u32) -> int;
}

interface safe cxx_only {
  method get(n: usize) -> result<u32>;
}
"""

CC = shutil.which("cc")
CXX = shutil.which("c++")


def run(args):
    err = io.StringIO()
    with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
        rc = kifc.main(args)
    return rc, err.getvalue()


class Kifc(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.src = os.path.join(self.tmp, "dev_if.kif")
        with open(self.src, "w") as f:
            f.write(SRC)
        self.out = os.path.join(self.tmp, "out")

    def read(self, *p):
        with open(os.path.join(self.out, *p)) as f:
            return f.read()

    def test_file_names_strip_if_suffix(self):
        rc, _ = run(["--cpp", self.out, "--freebsd", self.out, self.src])
        self.assertEqual(rc, 0)
        self.assertEqual(sorted(os.listdir(self.out)), ["dev_if.c", "dev_if.cpp", "dev_if.h", "dev_if.hpp"])

    def test_freebsd_skips_cxx_only_and_has_descriptors(self):
        run(["--freebsd", self.out, self.src])
        h, c = self.read("dev_if.h"), self.read("dev_if.c")
        self.assertIn("static __inline int DEV_READ(device_t obj, uint32_t off, uint64_t *out)", h)
        self.assertIn("static __inline int DEV_MATCH(kobj_class_t cls, uint32_t id)", h)
        self.assertNotIn("safe_get", h)
        self.assertIn("dev_write_desc = { 0, { &dev_write_desc, (kobjop_t)dev_write_default } }", c)
        self.assertIn("dev_read_desc = { 0, { &dev_read_desc, (kobjop_t)kobj_error_method } }", c)
        self.assertIn("kobj_default_dev_nop", c)
        self.assertIn("static int dev_reset_default(device_t d)", c)

    def test_cpp_output_has_no_preview_banner(self):
        run(["--cpp", self.out, self.src])
        self.assertNotIn("Preview", self.read("dev_if.hpp"))
        self.assertIn("kif_default_dev_reset", self.read("dev_if.cpp"))

    def test_output_is_deterministic_and_untouched_when_unchanged(self):
        run(["--cpp", self.out, self.src])
        p = os.path.join(self.out, "dev_if.hpp")
        before = os.stat(p).st_mtime_ns
        run(["--cpp", self.out, self.src])
        self.assertEqual(before, os.stat(p).st_mtime_ns)

    def test_errors_write_nothing_and_fail(self):
        bad = os.path.join(self.tmp, "bad.kif")
        with open(bad, "w") as f:
            f.write("interface x { method m(")
        rc, err = run(["--cpp", self.out, bad])
        self.assertEqual(rc, 1)
        self.assertIn("error KIF", err)
        self.assertFalse(os.path.exists(self.out))

    def test_werror(self):
        w = os.path.join(self.tmp, "w.kif")
        with open(w, "w") as f:
            f.write("interface empty { }\n")
        self.assertEqual(run(["--cpp", self.out, w])[0], 0)
        self.assertEqual(run(["--Werror", "--cpp", self.out, w])[0], 1)

    def test_manifest_and_check_with(self):
        man = os.path.join(self.tmp, "m.json")
        run(["--cpp", self.out, "--manifest", man, self.src])
        with open(man) as f:
            data = json.load(f)
        self.assertEqual(data["interfaces"]["dev"]["c_symbols"][0], "dev_read")
        self.assertTrue(data["interfaces"]["safe"]["cxx_only"])
        clash = os.path.join(self.tmp, "clash.kif")
        with open(clash, "w") as f:
            f.write("interface dev { method x() -> int; }\n")
        rc, err = run(["--cpp", self.out, "--check-with", man, clash])
        self.assertEqual(rc, 1)
        self.assertIn("KIF040", err)
        # a_b + c and a + b_c both make the C symbol a_b_c
        first = os.path.join(self.tmp, "first.kif")
        with open(first, "w") as f:
            f.write("interface a_b { method c() -> int; }\n")
        man2 = os.path.join(self.tmp, "m2.json")
        run(["--cpp", self.out, "--manifest", man2, first])
        second = os.path.join(self.tmp, "second.kif")
        with open(second, "w") as f:
            f.write("interface a { method b_c() -> int; }\n")
        rc, err = run(["--cpp", self.out, "--check-with", man2, second])
        self.assertEqual(rc, 1)
        self.assertIn("a_b_c", err)

    def test_depfile_lists_imports(self):
        other = os.path.join(self.tmp, "base.kif")
        with open(other, "w") as f:
            f.write("interface base { method m() -> int; }\n")
        main = os.path.join(self.tmp, "use_if.kif")
        with open(main, "w") as f:
            f.write('import "base.kif";\ninterface use { method m() -> int; }\n')
        dep = os.path.join(self.tmp, "d.d")
        rc, _ = run(["--freebsd", self.out, "--depfile", dep, main])
        self.assertEqual(rc, 0)
        with open(dep) as f:
            text = f.read()
        self.assertIn("use_if.h", text)
        self.assertIn("base.kif", text.split(":", 1)[1])

    def test_list_outputs(self):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            kifc.main(["--cpp", "o", "--freebsd", "f", "--list-outputs", self.src])
        self.assertEqual(buf.getvalue().split(), ["o/dev_if.hpp", "o/dev_if.cpp", "f/dev_if.h", "f/dev_if.c"])

    @unittest.skipUnless(CC, "no C compiler")
    def test_generated_c_compiles(self):
        run(["--freebsd", self.out, self.src])
        r = subprocess.run([CC, "-std=gnu11", "-Wall", "-Werror", "-fsyntax-only", f"-I{STUBS}", f"-I{self.out}",
                            os.path.join(self.out, "dev_if.c")], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    @unittest.skipUnless(CXX, "no C++ compiler")
    def test_generated_cpp_compiles(self):
        run(["--cpp", self.out, self.src])
        # code {} is C; the C++ source is only syntax-checked with the header (the dev_reset_default body is plain C++ too).
        r = subprocess.run([CXX, "-std=c++20", "-Wall", "-fsyntax-only", f"-I{STUBS}", f"-I{self.out}",
                            os.path.join(self.out, "dev_if.cpp")], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)


    def test_status_types_in_c_output(self):
        src = (
            "include <stdint.h>;\nenum mode : u8 { off, run = 3 }\nstruct lim { lo: i32; hi: i32; }\n"
            "interface dev errno negative version 4 {\n  method read(m: mode, l: cptr<lim>) -> cresult<i32>;\n}\n"
        )
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "dev_if.kif")
            with open(path, "w") as fh:
                fh.write(src)
            out = os.path.join(d, "out")
            self.assertEqual(kifc.main(["--freebsd", out, "--manifest", os.path.join(d, "m.json"), path]), 0)
            h = open(os.path.join(out, "dev_if.h")).read()
            c = open(os.path.join(out, "dev_if.c")).read()
            man = open(os.path.join(d, "m.json")).read()
        self.assertIn("typedef uint8_t mode;\n#define MODE_OFF ((mode)0)\n#define MODE_RUN ((mode)3)", h)
        self.assertIn("struct lim {\n\tint32_t lo;\n\tint32_t hi;\n};\ntypedef struct lim lim;", h)
        self.assertIn("#define DEV_VERSION 4", h)
        self.assertIn("#define DEV_ERRNO_NEGATIVE 1", h)
        self.assertIn("#define DEV_FAILED(rc) ((rc) < 0)", h)
        self.assertIn("typedef int dev_read_t(kobj_t obj, mode m, const lim *l);", h)
        self.assertIn("static int kobj_error_dev_read(", c)  # kobj_error_method would return +ENXIO, a "value"
        self.assertIn('"errno": "negative"', man)
        self.assertIn('"mode": "enum"', man)


if __name__ == "__main__":
    unittest.main()
