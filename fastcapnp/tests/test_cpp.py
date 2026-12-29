"""Compiles and runs the C++ tests"""
import hashlib
import os
import shutil
import subprocess
import tempfile
import unittest

import fastcapnp
from fastcapnp import capnpc

HERE = os.path.dirname(os.path.abspath(__file__))
CXX = os.environ.get("CXX", "c++").split()


@unittest.skipUnless(shutil.which(CXX[0]), "needs a C++ compiler")
class TestCpp(unittest.TestCase):
  @classmethod
  def setUpClass(cls):
    cls.tmp = cls.enterClassContext(tempfile.TemporaryDirectory())
    schemas = [os.path.join(HERE, f"{s}.capnp") for s in ("test", "test_import", "generic")]
    capnpc.main(["-I", HERE, "-o", cls.tmp, *schemas])
    sources = [*fastcapnp.SOURCES, *(os.path.join(cls.tmp, os.path.basename(s) + ".c++") for s in schemas)]
    cls.compile(["-c", *sources], cwd=cls.tmp)

  @classmethod
  def compile(cls, args, **kwargs):
    flags = ["-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{fastcapnp.INCLUDE_DIR}", f"-I{cls.tmp}"]
    subprocess.run([*CXX, *flags, *os.environ.get("TEST_CXXFLAGS", "").split(), *args], check=True, **kwargs)

  def run_test(self, name):
    path = os.path.join(self.tmp, name)
    objects = [os.path.join(self.tmp, f) for f in os.listdir(self.tmp) if f.endswith(".o")]
    self.compile([os.path.join(HERE, f"{name}.c++"), *objects, "-pthread", "-o", path])
    return subprocess.run([path], check=True, capture_output=True).stdout

  def test_generic(self):
    self.assertEqual(self.run_test("test_generic"), b"value 1 2 1 group 3 top\ninner inners last lasts 1 1\n")

  def test_codegen(self):
    # what the program prints if it's built with capnproto 1.0.1 and capnpc-c++
    self.assertEqual(hashlib.sha256(self.run_test("test_codegen")).hexdigest(), "1216eca97f5ed1e60244c325d6cf4442bb3bce95d09cd12e06e9824b807e6fc5")

  def test_lifetime(self):
    self.assertEqual(self.run_test("test_lifetime"), b"rejected message ok\nexit ok\n")

  def test_malformed(self):
    self.run_test("test_malformed")

  def test_no_namespace(self):
    schema = os.path.join(self.tmp, "global.capnp")
    with open(schema, "w") as f:
      f.write("@0xd12f9faaa6e3fded; struct T { x @0 :T; }")  # T was a name in the generated code once
    capnpc.main(["-I", self.tmp, "-o", self.tmp, schema])
    self.compile(["-fsyntax-only", schema + ".c++"])


if __name__ == "__main__":
  unittest.main()
