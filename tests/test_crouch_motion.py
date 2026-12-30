"""Compiles and runs test_crouch_motion.cpp (crouched steps and rolls: no game needed)."""
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CXX = shutil.which("clang++") or shutil.which("g++")


class CrouchMotion(unittest.TestCase):
    @unittest.skipUnless(CXX, "no clang++ or g++")
    def test_motion(self):
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "t.exe")
            subprocess.run([CXX, "-std=c++20", "-I", os.path.join(ROOT, "src"), os.path.join(ROOT, "tests", "test_crouch_motion.cpp"),
                            "-o", exe], check=True)
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout)


if __name__ == "__main__":
    unittest.main()
