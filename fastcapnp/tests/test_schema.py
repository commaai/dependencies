"""The schema compiler: bad schemas, types that are made in any order, and the same nodes as upstream's `capnp`, if it is installed."""
import importlib.util
import os
import pickle
import random
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest

import fastcapnp as capnp
from fastcapnp import KjException, _core, capnpc

HERE = os.path.dirname(os.path.abspath(__file__))
ID = "@0xb1234567890abcde;\n"

STRUCT = "struct A { a @0 :%s; }"
BROKEN = [  # (line of the error, schema)
  (1, ""), (2, "struct A {"), (2, "struct A {}}"), (2, "foo"), (2, "@5;"), (2, "struct A { a :Int8; }"), (2, "struct A { a @0 :Int8 }"),
  (2, STRUCT % "Foo"), (2, STRUCT % "List"), (2, STRUCT % "List(Int8, Int8)"), (2, STRUCT % "Text(Int8)"), (2, STRUCT % "List(AnyPointer)"),
  (2, STRUCT % "import"), (2, STRUCT % 'import "nope.capnp".A'), (2, STRUCT % 'import "/nope.capnp".A'), (2, STRUCT % 'import "\\xff\\0".A'),
  (3, "struct A {\n a @1 :Int8; }"), (4, "struct A {\n a @0 :Int8;\n b @0 :Int8; }"), (2, "struct A { a @99999 :Int8; }"), (2, "struct A { a @1.5 :Int8; }"),
  (4, "struct A {\n a @0 :Int8;\n a @1 :Int8; }"), (3, "struct A {}\nstruct A {}"), (2, "enum E { a @0; b @2; }"), (2, "enum E { a @0; a @1; }"),
  (2, "struct A { union { a @0 :Int8; } }"), (2, "struct A { union { a @0 :Int8; union { b @1 :Int8; c @2 :Int8; } } }"), (2, "struct A { g :group {} }"),
  (2, "struct A { union { a @0 :Int8; b @1 :Int8; } union { c @2 :Int8; d @3 :Int8; } }"), (2, "struct A { u @0 :union { a @1 :Int8; b @2 :Int8; } }"),
  (3, "struct A {\n a @0 :Int8 = 128; }"), (2, STRUCT % "Int8 = 1.5"), (2, STRUCT % "UInt8 = -1"), (2, STRUCT % 'Int8 = "a"'), (2, STRUCT % "Text = 5"),
  (2, STRUCT % "Bool = 1"), (2, STRUCT % "Int8 = true"), (2, STRUCT % 'Text = "a'), (2, STRUCT % 'Text = "\\q"'), (2, STRUCT % 'Data = 0x"123"'),
  (2, STRUCT % "Void = 0"), (2, STRUCT % "Int8 = 99999999999999999999999"), (2, STRUCT % "AnyPointer = 5"), (2, STRUCT % "Int8 = 09"),
  (3, "struct A { a @0 :List(Int8) = [1,\n 1000]; }"), (2, STRUCT % "List(Int8) = 5"), (2, STRUCT % "List(Int8) = (a = 5)"), (2, STRUCT % "A = (b = 5)"),
  (2, STRUCT % "A = (5, 6)"), (2, STRUCT % "A = [5]"), (2, STRUCT % "List(A) = [5]"), (2, STRUCT % "Int8 = foo"), (2, STRUCT % "Int8 = .foo"),
  (2, STRUCT % "Int8 = .A"), (3, "const c :Int8 = 5;\n" + STRUCT % "Int8 = c"), (2, "const c :Int8 = .d; const d :Int8 = .c;"), (2, "const c :Int8 = .c;"),
  (2, "struct A { a @0 :A = .c; } const c :A = (a = .c);"), (2, "const c :Text = \"a\"; const d :Data = .c;"), (2, "const c :Int8;"),
  (2, "using B = C; using C = B;"), (2, "using B = B;"), (2, "using B = List(B); " + STRUCT % "B"), (2, "using B;"),
  (2, "using B = C; using C = B; " + STRUCT % "B"),
  (2, "struct G(T) { a @0 :T; } " + STRUCT % "G(Int8)"), (2, "struct G(T) { a @0 :T; } " + STRUCT % "G(Text, Text)"), (2, "struct G(T) { a @0 :List(T); }"),
  (2, "$foo(5);"), (2, "annotation x(struct) :Int8; struct A $x {}"), (2, "annotation x(field) :Int8; struct A $x(5) {}"),
  (2, "annotation x(struct) :Int8; struct A $x(500) {}"),
  (2, "interface I { }"), (2, "struct a {}"), (2, "struct A { B @0 :Int8; }"),
  (2, "struct A { a_b @0 :Int8; }"), (2, "struct A { g :group { a @0 :Int8; struct B {} } }"),
  (2, "`"), (2, "struct A { a @0 :Int8 = -; }"), (2, "struct A { a @0 :Int8 = --5; }"), (2, "struct A { a @-0 :Int8; }"), (2, "struct A @0x5 {}"),
  (2, "struct A { a @0 :" + "List(" * 5000 + "Int8" + ")" * 5000 + "; }"), (2, "struct A { a @0 :" + "List(" * 5000), (2, "struct A {" * 5000),
  (2, "struct A { a @0 :A = " + "(a = " * 5000 + "()" + ")" * 5000 + "; }"), (2, '"' + "\\101" * 5000), (2, '0x"' + "10 " * 5000),
]


# ***** comparing with upstream *****

def upstream(path, imports):
  """({node ID: node}, None), or (None, error message)"""
  import capnproto  # ty: ignore
  cmd = [os.path.join(capnproto.BIN_DIR, "capnp"), "compile", "--no-standard-import", *(f"-I{i}" for i in imports),
         f"--src-prefix={os.path.dirname(path)}", "-o-", path]
  r = subprocess.run(cmd, capture_output=True, cwd=os.path.dirname(path), env=os.environ | {"PWD": os.path.dirname(path)})
  if r.returncode:
    return None, r.stderr.decode(errors="replace")
  nodes = tree(r.stdout)[1][1:]
  return {n[0][0]: n for n in nodes}, None


def tree(message):
  """The content of a message as nested tuples. Structs are (words, *pointers), lists start with their kind"""
  words = [int.from_bytes(message[i:i + 8], "little") for i in range(0, len(message), 8)]
  n = (words[0] & 0xffffffff) + 1
  sizes = [int.from_bytes(message[4 + 4 * i:8 + 4 * i], "little") for i in range(n)]
  starts = [n // 2 + 1 + sum(sizes[:i]) for i in range(n)]

  def struct(at, data, pointers):
    return tuple(words[at:at + data]), *(visit(at + data + k) for k in range(pointers))

  def offset(w):
    return ((w & 0xffffffff) >> 2 ^ 1 << 29) - (1 << 29)

  def visit(at):
    w = words[at]
    if not w:
      return None
    target = at + 1 + offset(w)
    if w & 3 == 2:
      pad = starts[w >> 32] + ((w & 0xffffffff) >> 3)
      far, w = words[pad], words[pad + (w >> 2 & 1)]
      target = starts[far >> 32] + ((far & 0xffffffff) >> 3) if far & 3 == 2 else pad + 1 + offset(w)
    if w & 3 == 0:
      return struct(target, w >> 32 & 0xffff, w >> 48)
    size, count = w >> 32 & 7, w >> 35
    if size == 7:
      tag = words[target]
      data, pointers = tag >> 32 & 0xffff, tag >> 48
      return size, *(struct(target + 1 + i * (data + pointers), data, pointers) for i in range((tag & 0xffffffff) >> 2))
    if size == 6:
      return size, *(visit(target + i) for i in range(count))
    return size, count, tuple(words[target:target + (count * (0, 1, 8, 16, 32, 64)[size] + 63) // 64])
  return visit(starts[0])


def difference(a, b, path=""):
  if isinstance(a, tuple) and isinstance(b, tuple) and len(a) == len(b):
    return next(difference(x, y, f"{path}/{k}") for k, (x, y) in enumerate(zip(a, b, strict=True)) if x != y)
  return f"at {path}: {str(a)[:300]} instead of {str(b)[:300]}"


def compare(path, imports):
  """Returns None if both reject the file, else the number of nodes"""
  expected, message = upstream(path, imports)
  try:
    got = {i: (name, tree(node)) for i, (name, node, _) in _core.load(path, imports).nodes().items()}
  except KjException as e:
    assert expected is None, f"{path}: only ours fails: {e}"
    return None
  assert expected is not None, f"{path}: only upstream fails: {message}"
  missing = set(expected) - set(got)  # upstream leaves out what the file doesn't need
  assert not missing, f"{path}: nodes are missing: {missing}"
  for i, node in expected.items():
    assert got[i][1] == node, f"{path}: {got[i][0]} differs: " + difference(got[i][1], node)
  return len(expected)


def use(module, r):
  """Makes all types of a schema in random order and uses them. Returns the errors"""
  errors, todo = [], [module]

  def once(f, *args):
    try:
      return f(*args), None
    except KjException as e:
      return None, str(e)
    except RecursionError:  # printing a struct that has itself for a default
      return None, None

  def attempt(f, *args):
    result, error = once(f, *args)
    _, again = once(f, *args)
    assert error == again, f"{error!r}, then {again!r}"  # an error must not leave anything behind that makes the next try different
    errors.extend([error] * bool(error))
    return result

  while todo:
    m = todo.pop(r.randrange(len(todo)))
    todo += [x for x in (attempt(vars, m) or {}).values() if isinstance(x, capnp._StructModule)]
    if isinstance(m, capnp._StructModule):
      attempt(lambda m=m: (m.schema.fieldnames, m.schema.node.displayName, m.new_message().to_bytes()))
      attempt(lambda m=m: m.schema.fields and [f.schema for f in m.schema.fields_list if f.proto.which() == "group" or f.proto.slot.type.which() == "struct"])
      message = attempt(lambda m=m: m.new_message())
      if message is not None and attempt(lambda m=m: m.schema.union_fields) == ():
        attempt(lambda message=message: (str(message.as_reader()), message.as_reader().to_dict()))
  return errors


class TestSchema(unittest.TestCase):
  def setUp(self):
    self.dir = os.path.realpath(tempfile.mkdtemp())
    self.addCleanup(shutil.rmtree, self.dir)
    self.path = self.dir + "/test.capnp"

  def write(self, name, text):
    path = f"{self.dir}/{name}.capnp"
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + ".tmp", "wb") as f:
      f.write(text.encode() if isinstance(text, str) else text)
    os.replace(path + ".tmp", path)  # another inode
    return path

  def check(self, text, line=None, seed=0):
    """line: where the error must be, None if there may be one anywhere"""
    self.write("test", text)
    try:
      capnp.load(self.path, imports=[self.dir], check=True)
      error = None
    except KjException as e:
      error = str(e)
    where = re.fullmatch(re.escape(self.path) + r":(\d+):\d+: error: [^\n]+", error or "")
    self.assertTrue((line is None and not error) or (where and line in (None, int(where[1]))), f"{text[:100]!r}: expected an error in line {line}, got {error}")

    self.write("test", text)  # the same without `check`
    try:
      errors = use(capnp.load(self.path, imports=[self.dir]), random.Random(seed))
    except KjException as e:
      errors = [str(e)]
    if not error:  # but not the other way around: what isn't needed for messages, like annotations, is only compiled by `check`
      self.assertEqual(errors, [])

  def test_errors(self):
    for line, text in BROKEN:
      with self.subTest(text[:80]):
        self.check(ID * bool(text) + text, line)

  def test_damaged_schemas(self):
    r = random.Random(0)
    with open(os.path.join(HERE, "test.capnp"), encoding="utf8") as f:
      tokens = re.findall(r"\s+|\w+|.", f.read(), re.DOTALL)
    os.mkdir(os.path.join(self.dir, "include"))
    shutil.copy(os.path.join(HERE, "test_import.capnp"), self.dir)
    shutil.copy(os.path.join(HERE, "include/c++.capnp"), os.path.join(self.dir, "include"))
    for seed in range(200):
      t, i, j = list(tokens), r.randrange(len(tokens)), r.randrange(len(tokens))
      edit = r.randrange(4)
      if edit == 0:
        t = t[:i]
      elif edit == 1:
        del t[i]
      elif edit == 2:
        t[i], t[j] = t[j], t[i]
      else:
        t.insert(i, tokens[j])
      self.check("".join(t), seed=seed)

  @unittest.skipUnless(importlib.util.find_spec("capnproto"), "needs comma-deps-capnproto")
  def test_like_upstream(self):
    files = [(os.path.join(capnp.DIR, "schema.capnp"), [])]
    files += [(os.path.join(HERE, f"{x}.capnp"), [HERE]) for x in ("abs", "diff", "new", "old", "test", "test_import")]
    for path, imports in files:
      with self.subTest(path):
        self.assertTrue(compare(os.path.realpath(path), imports))

  def test_errors_come_at_first_use(self):
    self.write("test", ID + "struct A { a @0 :Int8 }\nstruct B { b @0 :A; c @1 :Int8; }\nstruct C { c @0 :Nope; }\nstruct D { d @0 :Int8 = 500; }")
    m = capnp.load(self.path)
    for _ in range(3):
      for name, where in (("A", "2:23"), ("C", "4:18"), ("D", "5:25")):
        for f in (lambda t: t.new_message(), lambda t: t.schema, lambda t: t.from_bytes(bytes(16)).__enter__()):
          with self.assertRaisesRegex(KjException, f"^{re.escape(self.path)}:{where}: error: "):
            f(getattr(m, name))
      b = m.B.new_message(c=5)
      with self.assertRaises(KjException):
        b.init("b")
      self.assertEqual(b.as_reader().c, 5)
    with self.assertRaises(AttributeError):
      _ = m.E
    with self.assertRaises(KjException):
      capnp.load(self.path, check=True)

  def test_generics(self):
    m = capnp.load(self.write("test", ID + """struct G(T) { a @0 :T; b @1 :G(G(T)); struct In { x @0 :T; } i @2 :In; g :group { y @3 :List(Text) = ["z"]; z @4 :T; } }
struct A { t @0 :G(Text); s @1 :G(A); u @2 :G(AnyPointer); v @3 :G; w @4 :G(Text).In; }"""), check=True)
    a = m.A.new_message(t={"a": "x", "b": {"a": {"a": "y"}}, "i": {"x": "i"}, "g": {"z": "zz"}}, s={"a": {"t": {"a": "deep"}}}, w={"x": "w"}).as_reader()
    self.assertEqual((a.t.a, a.t.b.a.a, a.t.i.x, a.t.g.z, list(a.t.g.y), a.s.a.t.a, a.w.x), ("x", "y", "i", "zz", ["z"], "deep", "w"))
    self.assertIs(type(a.t.i), type(a.w))
    self.assertIs(type(a.u), type(a.v))
    self.assertIs(type(a.v), m.G.Reader)
    self.assertIsNot(type(a.t), type(a.s))

  def test_embed(self):
    with open(self.dir + "/data", "wb") as f:
      f.write(b"x\0y")
    m = capnp.load(self.write("test", ID + 'struct A { x @0 :Data = embed "data"; } const c :Data = embed "/data";'), imports=[self.dir])
    os.unlink(self.dir + "/data")
    self.assertEqual((m.A.new_message().x, m.c), (b"x\0y", b"x\0y"))
    self.check('@0xb1234567890abcde; struct A { x @0 :Data = embed "nope"; }', 1)

  def test_schemas_share_types(self):
    self.write("a", "@0xe7a5147cbbecf40d; struct A { x @0 :Bool; }")
    self.write("sub/c", '@0xe7a5147cbbecf40f; using A = import "/a.capnp"; struct C { a @0 :A.A; }')
    self.write("sub/d", '@0xe7a5147cbbecf40e; using A = import "../a.capnp"; struct D { a @0 :A.A; }')
    for order in (("a", "sub/c", "sub/d"), ("sub/d", "sub/c", "a", "a")):
      m = {n: capnp.load(f"{self.dir}/{n}.capnp", imports=[self.dir]) for n in order}
      self.assertIs(type(m["sub/c"].C.new_message().init("a")), type(m["a"].A.new_message()))
      self.assertIs(type(m["sub/d"].D.new_message().init("a")), type(m["a"].A.new_message()))

  def test_files_that_import_each_other(self):
    self.write("p", '@0xe7a5147cbbecf40d; struct P { q @0 :import "q.capnp".Q; self @1 :import "p.capnp".P; x @2 :Int8 = .c; } const c :Int8 = import "q.capnp".c;')
    self.write("q", '@0xe7a5147cbbecf40e; using P = import "p.capnp"; struct Q { p @0 :P.P; } const c :Int8 = 5;')
    for check in (False, True):
      p, q = (capnp.load(f"{self.dir}/{n}.capnp", check=check) for n in "pq")
      m = p.P.new_message(q={"p": {"self": {}}})
      self.assertEqual((m.q.p.self.x, type(m.q)), (5, type(q.Q.new_message())))
    self.write("r", '@0xe7a5147cbbecf40f; const c :Int8 = import "s.capnp".c;')
    self.write("s", '@0xe7a5147cbbecf410; const c :Int8 = import "r.capnp".c;')
    with self.assertRaises(KjException):
      capnp.load(self.dir + "/r.capnp", check=True)

  def test_order_of_use_makes_no_difference(self):
    text = ID + "struct S { struct T { v @0 :Void; } x @0 :Text = \"a\"; } struct U { f @0 : .A0; } using A100 = .S.T;"
    text += "".join(f"using A{i} = .A{i + 1};" for i in range(100))
    for order in ("US", "SU"):
      m = capnp.load(self.write(order, text))
      for name in order:
        getattr(m, name).new_message()

  def test_files_of_different_versions_do_not_mix(self):
    self.write("a", '@0xe7a5147cbbecf40d; struct A { c @0 :import "c.capnp".C; b @1 :import "b.capnp".B; }')
    self.write("c", '@0xe7a5147cbbecf40e; struct C { b @0 :import "b.capnp".B; }')
    for fields in ("x @0 :Bool;", "x @0 :Bool; y @1 :Text;"):
      self.write("b", f"@0xe7a5147cbbecf40f; struct B {{ {fields} }}")
      m = capnp.load(self.dir + "/a.capnp").A.new_message(b={}, c={"b": {}})
      self.assertIs(type(m.b), type(m.c.b))
      self.assertEqual(len(m.b.schema.fields), fields.count("@"))

  def test_all_imports_are_read_by_load(self):
    self.write("i", "@0xe7a5147cbbecf40d; struct A { x @0 :Text; }")
    for n, target in enumerate(('"i.capnp"', r'"\x69.capnp"', '# "x"\n  # y\n "i.capnp"', '\ufeff "i.capnp"', '"i.cap" "np"')):
      text = f"@0xe7a5147cbbecf4{n + 16:x}; struct M {{ i @0 :import {target}.A; t @1 :Text = embed {target}; }}"
      m = capnp.load(self.write(f"m{n}", text))
      os.rename(self.dir + "/i.capnp", self.dir + "/moved")
      self.assertEqual(m.M.new_message(i={"x": "y"}).i.x, "y")
      with self.assertRaises(KjException):
        capnp.load(self.write(f"m{n}", text + " "))
      os.rename(self.dir + "/moved", self.dir + "/i.capnp")

  def test_what_looks_like_an_import(self):
    self.write("o", "@0xe7a5147cbbecf40d; struct B { x @0 :Text; }")
    for i, line in enumerate(('const s :Text = "a" # import\n "b";', 'const s :Text = "a" # embed\n "b";', 'const s :Text =\n `import\n "b";',
                              'const s :Text = "import" "b";', 'x @0 :import \ufeff \ufeff "o.capnp".B;')):
      m = capnp.load(self.write(f"l{i}", ID + f"struct A {{ {line} }}"), check=True)
      self.assertTrue(i == 4 or m.A.s.endswith("b"))

  def test_limits(self):
    os.mkfifo(self.dir + "/pipe")
    big = "[" + "1," * 4000 + "1]"
    for text in ('struct S { a @0 :Text = embed "pipe"; }',
                 f"const l :List(Int64) = {big}; const m :List(List(Int64)) = [{'.l,' * 3000} .l]; struct S {{ a @0 :List(List(Int64)) = .m; }}",
                 "struct S { " + "g :group { " * 60 + "x @0 :S; " + "} " * 60 + "} " +
                 "".join(f"const c{i} :S = {'(g = ' * 60}(x = .c{i + 1}){')' * 60};" for i in range(100)) + "const c100 :S = ();"):
      with self.assertRaises(KjException):
        capnp.load(self.write("big", ID + text), check=True)
    fields = "".join(f"f{i} @{i + 1} :UInt64; " for i in range(1000))
    capnp.load(self.write("fine", ID + f"struct S {{ union {{ a @0 :Text; g :group {{ union {{ {fields} }} }} }} }}"), check=True)

  def test_output_paths(self):
    sources = [self.write("a/x", """@0xe7a5147cbbecf420; using Cxx = import "/capnp/c++.capnp"; $Cxx.namespace("ns");
                                    using Y = import "sub/y.capnp"; using Z = import "../b/y.capnp"; struct X { y @0 :Y.Y; z @1 :Z.Z; }"""),
               self.write("a/sub/y", "@0xe7a5147cbbecf421; struct Y { a @0 :Int8; }"), self.write("b/y", "@0xe7a5147cbbecf422; struct Z { a @0 :Int8; }")]
    out = self.dir + "/out"
    for some in (sources[:1], sources[1:]):
      with self.assertRaisesRegex(SystemExit, "use --src-prefix"):
        capnpc.main([*some, "-o", out])
    capnpc.main([*sources, "-o", out, "--src-prefix", self.dir])
    text = ""
    for s in sources:
      for ext in (".h", ".c++"):
        with open(s.replace(self.dir, out) + ext) as f:
          text += f.read()
    self.assertIn('#include "sub/y.capnp.h"\n#include "../b/y.capnp.h"\n', text)
    self.assertIn("namespace ns {", text)
    self.assertNotIn(self.dir, text)

  def test_links_import_from_their_own_directory(self):
    for name, field in (("p", "x"), ("q", "y")):
      self.write(f"{name}/i", f"@0xe7a5147cbbecf410; struct I {{ {field} @0 :Bool; }}")
    path = self.write("p/l", '@0xe7a5147cbbecf411; struct L { i @0 :import "i.capnp".I; }')
    os.symlink(path, self.dir + "/q/l.capnp")
    os.symlink(self.dir + "/p", self.dir + "/r")
    p, q, r = (capnp.load(f"{self.dir}/{d}/l.capnp").L for d in "pqr")
    self.assertEqual([[str(f) for f in m.new_message(i={}).i.schema.fields] for m in (p, q, r)], [["x"], ["y"], ["x"]])
    self.assertIs(type(p.new_message()), type(r.new_message()))

  def test_file_name_that_is_not_utf8(self):
    path = os.fsencode(self.write("n", ID + "struct S { a @0 :Text; }"))
    try:
      os.rename(path, path.replace(b"n.capnp", b"\xff.capnp"))
    except OSError:
      self.skipTest("not on this file system")
    s = capnp.load(self.dir + "/\udcff.capnp", check=True).S
    self.assertIn("\ufffd.capnp:S", repr(s.schema))

  def test_import_paths_make_a_difference(self):
    for name, field in (("p", "x"), ("q", "y")):
      self.write(f"{name}/i", f"@0xe7a5147cbbecf410; struct I {{ {field} @0 :Bool; }}")
    path = self.write("m", '@0xe7a5147cbbecf411; struct M { i @0 :import "/i.capnp".I; }')
    p, q = (capnp.load(path, imports=[f"{self.dir}/{x}"]) for x in "pq")
    self.assertEqual((p.M.new_message(i={"x": True}).to_dict(), q.M.new_message(i={"y": True}).to_dict()), ({"i": {"x": True}}, {"i": {"y": True}}))
    with self.assertRaises(KjException):
      capnp.load(path)
    p.M.new_message().i = q.M.new_message(i={"y": True}).i  # the same ID

  def test_files_that_change(self):
    a = "@0xe7a5147cbbecf40d; struct A { x @0 :%s; } const c :Text = \"%s\";"
    self.write("i", a % ("Text", "old"))
    path = self.write("m", '@0xe7a5147cbbecf411; struct M { i @0 :import "i.capnp".A; }')
    old = capnp.load(path)
    self.write("i", a % ("UInt8", "new"))
    os.unlink(path)
    self.assertEqual(old.M.new_message(i={"x": "y"}).to_dict(), {"i": {"x": "y"}})  # was read when it was loaded
    self.write("m", '@0xe7a5147cbbecf411; struct M { i @0 :import "i.capnp".A; }')
    new = capnp.load(path)
    self.assertEqual(new.M.new_message(i={"x": 5}).to_dict(), {"i": {"x": 5}})
    self.assertEqual(old.M.new_message(i={"x": "y"}).to_dict(), {"i": {"x": "y"}})
    self.assertIs(type(capnp.load(path).M.new_message()), type(new.M.new_message()))
    # only the import changes
    self.write("i", a % ("List(Bool)", "newer"))
    self.assertEqual(capnp.load(path).M.new_message(i={"x": [True]}).to_dict(), {"i": {"x": [True]}})
    self.assertEqual([capnp.load(self.dir + "/i.capnp").c, new.M.new_message(i={"x": 5}).i.x], ["newer", 5])

  def test_files_that_change_within_a_clock_tick(self):
    """Same inode, size and probably time stamp"""
    for i in range(1000, 1300):
      with open(f"{self.dir}/b.capnp", "w") as f:
        f.write(f"@0xbf5147cbbecf40c9; struct B {{ x{i} @0 :Bool; }}")
      with open(f"{self.dir}/a.capnp", "w") as f:
        f.write(f'{ID} struct A {{ b @0 :import "b.capnp".B; const k :Int32 = {i}; }}')
      m = capnp.load(f"{self.dir}/a.capnp")
      self.assertEqual((m.A.k, m.A.new_message().init("b").schema.fieldnames), (i, (f"x{i}",)))

  def test_module_attributes(self):
    m = capnp.load(self.write("test", ID + """
struct A { struct B { struct C {} } enum E { x @0; } const k :Int8 = 3; g :group { v @0 :Bool; } using D = B; b @1 :B; }
const v :Void = void;"""))
    self.assertEqual([x for x in dir(m.A) if x in ("B", "E", "k", "G", "g", "D", "b")], ["B", "E", "G", "k"])
    self.assertEqual([x for x in vars(m) if x[0] != "_"], ["A", "v"])
    self.assertIs(m.A.B, m.A.B)
    self.assertIs(m.A.B.C.Reader, m.A.B.C.Reader)
    self.assertEqual({type(x) for x in (m.A, m.A.B)}, {capnp._StructModule})
    self.assertEqual((m.v, m.A.k, m.A.E.x, m.A.G.schema.fieldnames), (None, 3, 0, ("v",)))
    self.assertFalse(any(hasattr(x, n) for x in (m, m.A) for n in ("g", "D", "b", "Nope", "__wrapped__", "")))
    self.assertEqual(m.A.B.C().to_dict(), {})

  def test_pickle_finds_the_newest_version(self):
    text = "@0xe7a5147cbbecf412; struct P @0xe7a5147cbbecf413 { x @0 :Int32; %s }"
    data = pickle.dumps(capnp.load(self.write("v", text % "")).P.new_message(x=5).as_reader())
    capnp.load(self.write("v", text % "y @1 :Int32;"))
    self.assertEqual(pickle.loads(data).to_dict(), {"x": 5, "y": 0})

  def test_pickle_builders(self):
    b = capnp.load(self.write("b", ID + "struct A { x @0 :Int8; a @1 :A; }")).A.new_message(x=1, a={"x": 2})
    for part, want in ((b, {"x": 1, "a": {"x": 2}}), (b.a, {"x": 2})):
      self.assertEqual(pickle.loads(pickle.dumps(part)).to_dict(), want)
    b.to_bytes()  # doesn't warn that it was written before

  def test_pickle_finds_unused_types(self):
    path = self.write("test", ID + "struct A { struct B { x @0 :Int8; } } struct Bad { x @0 :Nope; }")
    data = pickle.dumps(capnp.load(path).A.B.new_message(x=5).as_reader())
    code = "import sys, pickle, fastcapnp; fastcapnp.load(sys.argv[1]); print(pickle.loads(bytes.fromhex(sys.argv[2])).x)"
    env = os.environ | {"PYTHONPATH": os.pathsep.join([os.path.dirname(capnp.DIR), *filter(None, sys.path)])}
    self.assertEqual(subprocess.run([sys.executable, "-P", "-c", code, path, data.hex()], capture_output=True, text=True, env=env, check=True).stdout, "5\n")

  def test_import_is_light(self):
    # every process that uses messages pays for these. Standard library modules are often much slower to import than all of this package
    code = "import sys; before = set(sys.modules); import fastcapnp; print(*sorted(set(sys.modules) - before))"
    env = os.environ | {"PYTHONPATH": os.path.dirname(capnp.DIR)}
    out = subprocess.run([sys.executable, "-P", "-c", code], capture_output=True, text=True, env=env, check=True).stdout.split()
    self.assertEqual(set(out) - {"binascii"}, {"fastcapnp", "fastcapnp._core", "fastcapnp.lib", "fastcapnp.lib.capnp"})

  def test_threads_get_the_same_schema(self):
    fields = "".join(f"f{i} @{i} :Int32; " for i in range(50))
    m = capnp.load(self.write("test", ID + "".join(f"struct S{i} {{ {fields} }}" for i in range(20))))
    interval = sys.getswitchinterval()
    sys.setswitchinterval(1e-6)
    try:
      for i in range(20):
        message, barrier, got = getattr(m, f"S{i}").new_message(), threading.Barrier(4), []

        def work(message=message, barrier=barrier, got=got):
          barrier.wait()
          got.append(message.schema)
        threads = [threading.Thread(target=work) for _ in range(4)]
        for t in threads:
          t.start()
        for t in threads:
          t.join()
        self.assertEqual([x is message.schema for x in got], [True] * 4)
    finally:
      sys.setswitchinterval(interval)

  def test_threads_and_fork(self):
    text = ID + "".join(f"struct S{i} {{ a @0 :S{(i * 7 + 1) % 300}; b @1 :List(S{(i * 3) % 300}); t @2 :Text = \"{i}\"; }}\n" for i in range(300))
    interval = sys.getswitchinterval()
    sys.setswitchinterval(1e-6)
    try:
      for _ in range(5):
        m, results = capnp.load(self.write("test", text)), []

        def work(seed, m=m, results=results):
          order = list(range(300))
          random.Random(seed).shuffle(order)
          mine = [None] * 300
          results.append(mine)
          for i in order:
            x = getattr(m, f"S{i}").new_message(a={"b": [{}, {}]})
            mine[i] = type(x), type(x.a), type(x.a.b[1]), x.t
        threads = [threading.Thread(target=work, args=(k,)) for k in range(4)]
        for t in threads:
          t.start()
        for t in threads:
          t.join()
        self.assertEqual(len(results), 4)
        self.assertEqual(results[0], results[1])
        self.assertEqual(results[0], results[3])
        self.assertEqual([x[3] for x in results[2]], [str(i) for i in range(300)])
    finally:
      sys.setswitchinterval(interval)

    m = capnp.load(self.write("test", text))
    m.S0.new_message()
    pid = os.fork()
    if not pid:
      ok = all(getattr(m, f"S{i}").new_message().t == str(i) for i in range(300))
      os._exit(0 if ok else 1)
    self.assertEqual([getattr(m, f"S{i}").new_message().t for i in range(300)], [str(i) for i in range(300)])
    self.assertEqual(os.waitpid(pid, 0)[1], 0)


if __name__ == "__main__":
  unittest.main()
