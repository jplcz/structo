import os
import shutil
import subprocess
import tempfile
import unittest

EXAMPLES = os.path.join(os.path.dirname(__file__), "..", "examples")


@unittest.skipUnless(shutil.which("cc") and shutil.which("c++"), "needs C and C++ compilers")
class Examples(unittest.TestCase):
    def test_demo_script_runs_and_legacy_matches_ported(self):
        with tempfile.TemporaryDirectory() as out:
            r = subprocess.run(["sh", os.path.join(EXAMPLES, "demo.sh"), "-o", out], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn("uart status=1 output=hi", r.stdout)
            self.assertIn("rom write: 30", r.stdout)
            self.assertIn("legacy and ported output are identical", r.stdout)
            self.assertIn("write to id: -1", r.stdout)
            self.assertIn("C++ c_invoke -> same method: 12", r.stdout)

    def test_run_script_converts_kif_and_m(self):
        with tempfile.TemporaryDirectory() as out:
            r = subprocess.run(["sh", os.path.join(EXAMPLES, "run.sh"), "-o", out], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            for f in ("mmio/cpp/mmio_if.hpp", "mmio/freebsd/mmio_if.c", "led/led_if.kif", "led/freebsd/led_if.h"):
                self.assertTrue(os.path.exists(os.path.join(out, f)), f)


if __name__ == "__main__":
    unittest.main()
