"""Compares stubs with what happens at run time. Also runs the type checkers that are installed: uv pip install ty mypy pyright"""
import contextlib
import importlib.util
import io
import os
import re
import shutil
import subprocess
import sys
import sysconfig
import tempfile
import unittest

import fastcapnp
from fastcapnp import stubgen

HERE = os.path.dirname(os.path.abspath(__file__))
CHECKERS = {"ty": ["check", "--output-format=concise", "--python", sys.prefix], "mypy": ["--no-incremental"], "pyright": ["--pythonpath", sys.executable]}


def split_bad():
  """The code before "# BAD", the number of the first line after it, and those lines"""
  with open(os.path.join(HERE, "typing_bad.py")) as f:
    start, bad = f.read().split("# BAD\n")
  return start, start.count("\n") + 2, bad.splitlines()


class TestStubgen(unittest.TestCase):
  def setUp(self):
    self.tmp = self.enterContext(tempfile.TemporaryDirectory())

  def generate(self, *args):
    err = io.StringIO()
    with contextlib.redirect_stderr(err):
      stubgen.main(["-o", os.path.join(self.tmp, "stubs"), *args])

  def read(self, name):
    with open(os.path.join(self.tmp, "stubs", name + ".pyi")) as f:
      return f.read()

  def test_all_schemas(self):
    files = ["stubgen", "test", "test_import", "diff", "abs", "old", "sub/imp"]
    self.generate("-I", HERE, *(os.path.join(HERE, f + ".capnp") for f in files))
    for f in files:
      text = self.read(os.path.basename(f))
      compile(text, f, "exec")

  def test_names_match_run_time(self):
    """The stub's classes, fields, enumerants and constants are those of the loaded module"""
    schema = os.path.join(HERE, "stubgen.capnp")
    self.generate(schema)
    lines = self.read("stubgen").splitlines()
    classes, stack = {}, []
    for line in lines:
      depth = (len(line) - len(line.lstrip())) // 2
      if m := re.match(r" *class (\w+)", line):
        stack[depth:] = [m[1]]
        classes[".".join(stack)] = set()
      elif (m := re.match(r" *(\w+): (_t\.Field|_ClassVar)", line)):
        classes[".".join(stack[:depth])].add(m[1])

    module, seen = fastcapnp.load(schema, check=True), set()

    def compare(value, path):
      seen.add(path)
      if hasattr(value, "new_message"):
        self.assertEqual(classes[path], {f for f in value.schema.fieldnames if stubgen.usable(f)} - stubgen.METHODS, path)
        for name in vars(value):
          if name[0].isupper() and stubgen.usable(name):
            compare(getattr(value, name), f"{path}.{name}")
      else:
        self.assertEqual(classes[path], {e for e in value.schema.enumerants if stubgen.usable(e)}, path)
    for name in vars(module):
      if name[0].isupper() and stubgen.usable(name):
        compare(getattr(module, name), name)
    self.assertEqual(seen, set(classes))
    self.assertEqual(stubgen.METHODS, {a for v in (module.Empty.new_message(), module.Empty.new_message().as_reader()) for a in dir(v) if a[0] != "_"} | {"which"})

  def test_errors(self):
    test = os.path.join(HERE, "test.capnp")
    for args, message in ([["-I", HERE, test], "Generate a stub for that too"], [["-I", HERE, "--module", "x", test], "should be like"],
                          [["-I", HERE, "--module", "nope.capnp=a.b", test], "no such file"], [["-I", HERE, os.path.join(HERE, "include/c++.capnp")], "can't be that of a Python module"]):
      with self.subTest(args), self.assertRaises(SystemExit) as e:
        self.generate(*args)
      self.assertIn(message, str(e.exception))
    self.assertFalse(os.path.exists(os.path.join(self.tmp, "stubs")))  # nothing half done

  def test_module(self):
    self.generate("-I", HERE, "--module", f"{HERE}/test_import.capnp=other.pkg.imported", f"{HERE}/test.capnp")
    self.assertIn("from other.pkg import imported as _capnp_other_pkg_imported\n", self.read("test"))
    self.assertEqual(os.listdir(os.path.join(self.tmp, "stubs")), ["test.pyi"])

  @unittest.skipUnless(importlib.util.find_spec("numpy"), "needs numpy")
  def test_run_time(self):
    """What the type checkers accept works, and what they report raises"""
    with open(os.path.join(HERE, "typing_good.py")) as f:
      exec(f.read(), {"__file__": f.name})
    start, _, bad = split_bad()
    namespace = {"__file__": f.name}
    exec(start, namespace)
    for line in bad:
      with self.subTest(line), self.assertRaises(Exception):
        exec(line, namespace)

  def test_type_checkers(self):
    self.generate(os.path.join(HERE, "stubgen.capnp"))
    for f in ("typing_good.py", "typing_bad.py"):
      shutil.copy(os.path.join(HERE, f), self.tmp)
    open(os.path.join(self.tmp, "stubs", "__init__.py"), "w").close()
    _, first, bad = split_bad()
    expected = {i for i, line in enumerate(bad, first)}
    found = {c: p for c in CHECKERS if (p := shutil.which(c, path=sysconfig.get_path("scripts")))}
    if not found:
      self.skipTest("needs ty, mypy or pyright")
    for name, path in found.items():
      def run(target, name=name, path=path):
        r = subprocess.run([path, *CHECKERS[name], target], cwd=self.tmp, capture_output=True, text=True, env={**os.environ, "NO_COLOR": "1"})
        return r.returncode, r.stdout + r.stderr
      with self.subTest(name):
        for target in ("typing_good.py", "stubs"):
          code, out = run(target)
          self.assertEqual(code, 0, out)
        out = run("typing_bad.py")[1]
        self.assertEqual({int(i) for i in re.findall(r"typing_bad\.py:(\d+).*error", out)}, expected, out)


if __name__ == "__main__":
  unittest.main()
