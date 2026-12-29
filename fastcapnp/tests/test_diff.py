#!/usr/bin/env python3
"""Behaves like pycapnp, on awkward schemas. Every case prints the result of many steps, in a subprocess.

Without upstream, the results must have the recorded DIGESTS. To record new ones, or to see what differs, compare with it:
`uv pip install --target DIR pycapnp==2.3.0; UPSTREAM=DIR test_diff.py`. A step that kills the process is recorded as "aborts" and
skipped in a rerun. Results must be equal, unless upstream aborts or KNOWN says why not.
"""
import ctypes
import hashlib
import json
import math
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import warnings
from collections import defaultdict

if sys.argv[1:3] != ["--child", "upstream"]:
  import fastcapnp

HERE = os.path.dirname(os.path.abspath(__file__))
CASES, LOADED = {}, {}
DIGESTS = {
  "any_pointer": "0183f0872dd9f51c", "builders": "030ae3b6390fbe8d", "defaults": "eb103a6cbfd1a263", "evolution": "c69cc454f9a0ccd8",
  "generics": "5aa532c08c9c9d36", "lists": "f872e328e39c2b38", "loading": "e92a5e242974774c",
  "recursion": "aaa8fd19d3948ba5", "schemas": "b2700bac165b4877",
  "shadows": "c742f130402f6938", "wire": "8b784b521d592f2e",
}
KNOWN = {  # deliberate differences
  r"schemas/sub/imp\.": "display names are relative to the cwd if a file imports from above its directory",
  r"schemas/.*(Named|\.G|Which|Moved)": "modules of groups with a union are a Python Enum upstream; ours are like any other",
  r"evolution/\d+ get( donor)? (ts|ds)": "upstream builders read pointers from the data section if a newer schema made the elements structs",
  r"evolution/mixed": "structs of any version can be assigned, as they are matched by id",
  r"generics/bare": "structs are matched by id, not by type parameters",
  r"any_pointer/data as_text": "upstream stops at NUL",
  r"any_pointer/(list set|init)": "other exception type; no AnyPointer builders",
  r"wire/double far to double far: has t": "_has only looks at the pointer itself",
  r"wire/amplified .*: size": "total_size has limits too",
  r"recursion/": "upstream overflows the stack or raises something else",
}


def case(fn):
  CASES[fn.__name__] = fn


def norm(v):
  from capnp.lib import capnp as c
  if isinstance(v, (c._DynamicStructReader, c._DynamicStructBuilder)):
    v = v.as_reader() if isinstance(v, c._DynamicStructBuilder) else v
    recursive = re.search("Pointers|Generic|Lists", v.schema.node.displayName)
    return [norm(v.to_dict()), None if recursive else norm(v.to_dict(verbose=True)), str(v), repr(v), v.total_size.word_count]
  if isinstance(v, (c._DynamicListReader, c._DynamicListBuilder)):
    return [[norm(x) for x in v], str(v)]
  if isinstance(v, c._DynamicEnum):
    return [v.raw, str(v) if v.raw < 3 else "?"]
  if isinstance(v, (list, tuple)):
    return [norm(x) for x in v]
  if isinstance(v, dict):
    return {k: norm(x) for k, x in v.items()}
  if isinstance(v, (bytes, float)):
    return v.hex() if isinstance(v, bytes) else repr(v)
  return v if v is None or isinstance(v, (bool, int, str)) else type(v).__name__.replace("Builder", "Reader")


class Steps:
  def __init__(self, name, skip):
    self.name, self.skip, self.seen = name, skip, defaultdict(int)

  def __call__(self, name, fn, *args, **kwargs):
    """Record what fn returns or raises, and return the former, even if it can't be printed."""
    self.seen[name] += 1
    key, v = f"{self.name}/{name}#{self.seen[name]}".removesuffix("#1"), None
    if key in self.skip:
      return None
    print(json.dumps([key]), flush=True)
    try:
      out = norm(v := fn(*args, **kwargs))
    except Exception as e:
      out = "!" + type(e).__name__
      if "VERBOSE" in os.environ:
        print(key, e, file=sys.stderr)
    print(json.dumps([key, out]), flush=True)
    return v


def load_alone(path, imports=()):
  import capnp
  parser = capnp.SchemaParser() if hasattr(capnp, "SchemaParser") else capnp  # two versions can't share one upstream
  return parser.load(path, imports=list(imports)), parser


def load(name):
  if name not in LOADED:
    LOADED[name] = load_alone(f"{HERE}/{name}.capnp", [HERE])
  return LOADED[name][0]


def read(struct_type, dat, **kwargs):
  with struct_type.from_bytes(dat, **kwargs) as r:
    return r


def kind_of(f):
  return "group" if f.proto.which() == "group" else str(f.proto.slot.type.which())


# ***** random values and operations *****

TEXTS = ["", "a", "héé", "nul\0nul", "12345678", "日本語" * 5, "x" * 300]
FLOATS = [0.0, -0.0, 1.5, 0.1, 1e300, 1e-30, 1e17, math.inf, -math.inf, math.nan]


def gen(rng, typ, schema, depth):
  """A random value of a schema.capnp Type. `schema`: function returning its schema, which only some have"""
  kind = str(typ.which())
  if m := re.fullmatch(r"(u?)int(\d+)", kind):
    lo, hi = (0, 2**int(m[2])) if m[1] else (-2**int(m[2]) // 2, 2**int(m[2]) // 2)
    return rng.choice([lo, hi - 1, 0, 1, rng.randrange(lo, hi)])
  if kind == "list":
    return [gen(rng, typ.list.elementType, lambda: schema().elementType, depth - 1) for _ in range(rng.choice([0, 1, 2, 3, 9]) if depth > 0 else 0)]
  if kind == "struct":
    return gen_dict(rng, schema(), depth - 1)
  return {"void": lambda: None, "bool": lambda: rng.random() < .5, "text": lambda: rng.choice(TEXTS), "data": lambda: rng.choice(TEXTS).encode(),
          "enum": lambda: rng.choice(list(schema().enumerants)), "anyPointer": lambda: rng.choice(TEXTS)}.get(kind, lambda: rng.choice(FLOATS))()


def gen_field(rng, f, depth):
  return gen_dict(rng, f.schema, depth) if kind_of(f) == "group" else gen(rng, f.proto.slot.type, lambda: f.schema, depth)


def gen_dict(rng, schema, depth):
  names = [n for n in schema.non_union_fields if rng.random() < .6 and depth > 0] + rng.sample(schema.union_fields, min(1, len(schema.union_fields)))
  return {n: gen_field(rng, schema.fields[n], depth) for n in names if n != "which"}


def mutate(step, rng, b, schema, n, donor=None, depth=3):
  """Random operations on a struct builder."""
  for name in rng.choices(schema.fieldnames or [None], k=n):
    if name is None:
      return
    f, op = schema.fields[name], rng.randrange(6)
    kind = kind_of(f)
    if op < 2:
      step(f"set {name}", b._set, name, gen_field(rng, f, 2))
    elif op == 2 and kind in ("struct", "group", "list", "text", "data"):  # others fail, but switch the union upstream
      step(f"init {name}", b.init, name, *([] if kind in ("struct", "group") else [rng.choice([0, 1, 5, 40])]))
    elif op == 3 and donor is not None and kind != "group":
      v = step(f"get donor {name}", donor._get, name)
      if v is not None:
        step(f"set {name} from donor", b._set, name, v)
    elif depth and (v := step(f"get {name}", b._get, name)) is not None:
      if kind in ("struct", "group"):
        mutate(step, rng, v, f.schema, 2, None, depth - 1)
      elif kind == "list" and len(v):
        i, elem = rng.randrange(len(v)), f.proto.slot.type.list.elementType
        if elem.which() == "struct" and rng.random() < .7:
          mutate(step, rng, v[i], f.schema.elementType, 2, None, depth - 1)
        elif elem.which() == "list" and rng.random() < .3:
          step(f"init {name} element", v.init, i, 3)
        else:
          step(f"set {name} element", v.__setitem__, i, gen(rng, elem, lambda f=f: f.schema.elementType, 1))


def finish(step, name, t, b):
  step(f"{name} value", lambda: b)
  dat = step(f"{name} bytes", b.to_bytes)
  r = step(f"{name} read", read, t, dat)
  if r is not None:
    step(f"{name} compact", lambda: r.as_builder().to_bytes())
    step(f"{name} spread", lambda: r.as_builder(num_first_segment_words=1).to_bytes())


# ***** cases *****

STRUCTS = "Scalars", "Pointers", "Lists", "Nested", "Unions", "UsesGeneric", "Shadows", "WhichUnion"


@case
def defaults(step):
  d = load("diff")
  for name in ("answer", "hello", "blob", "color", "numbers", "point"):
    step(name, getattr, d, name)
  for name, t in ((n, getattr(d, n)) for n in STRUCTS):
    for what, m in {"builder": t.new_message(), "reader": t.new_message().as_reader(), "null root": read(t, bytes(4) + b"\1" + bytes(11))}.items():
      step(f"{name} {what}", lambda m=m: m)
      for f in t.schema.fieldnames:
        step(f"{name}.{f} {what}", lambda m=m, f=f: [m._has(f), m._get(f)])
    b = t.new_message()
    for f in t.schema.fieldnames:
      step(f"{name}.{f} touch", b._get, f)
    step(f"{name} touched", b.to_bytes)
  b = d.Pointers.new_message()
  b.s.x, b.ls[1].y, b.l[0], b.lt[1], b.ll[0][1], b.deep.i8 = 100, 5, 9, "changed", True, 2
  finish(step, "mutated", d.Pointers, b)
  step("defaults are intact", d.Pointers.new_message)


@case
def schemas(step):
  def describe(s):
    out = [s.fieldnames, s.union_fields, s.non_union_fields, s.node.displayName, s.node.id, s.node.isGeneric, [a.id for a in s.node.annotations], repr(s)]
    for n, f in s.fields.items():
      p, kind = f.proto, kind_of(f)
      out.append([n, kind, p.discriminantValue, p.codeOrder, repr(f)] + ([] if kind == "group" else [p.slot.offset, p.slot.hadExplicitDefault]))
      if kind in ("struct", "group"):
        out.append([f.schema.node.id, f.schema.fieldnames])
    return out

  def walk(name, m):
    for k, v in sorted(vars(m).items()):
      if k[0].isupper() and k not in ("Reader", "Builder") and hasattr(v, "schema"):
        step(f"{name}.{k}", lambda v=v: describe(v.schema) if hasattr(v, "new_message") else [v.schema.enumerants, v.schema.node.id])
        if hasattr(v, "new_message") and not v.schema.node.struct.isGroup:
          step(f"{name}.{k} dir", lambda v=v: [x for x in dir(v.new_message()) if x in v.schema.fieldnames])
        walk(f"{name}.{k}", v)
  for name in ("diff", "old", "new", "sub/imp", "abs"):
    walk(name, load(name))


@case
def shadows(step):
  d = load("diff")
  b = d.Shadows.new_message(schema="s", toDict=3, init=5, copy=[1], totalSize=True, get=1)
  for v in (9, 10):
    step("_set which", b._set, "which", v)
    step("set which", setattr, b, "which", v + 9)
  for n in d.Shadows.schema.fieldnames:
    step(f"get {n}", lambda n=n: [b._get(n), n == "which" or callable(getattr(b, n)) or getattr(b, n)])
  w = d.WhichUnion.new_message(which={"b": "x"})
  step("which group", lambda: w.which())
  step("which group init", lambda: w.init("which")._set("b", "yy"))
  for x in (b, w):
    step("all", lambda x=x: [x, x.to_bytes()])


@case
def generics(step):
  d = load("diff")
  b = d.UsesGeneric.new_message()
  b.m.k, b.m.g.inner.x, b.m.twice.k.x, b.m.twice.g.inner, b.m.twice.twice.k = "key", 3, 5, "swapped", "again"
  vs, lg = b.m.init("vs", 2), b.init("lg", 2)
  vs[0].key, vs[0].value = "a", {"x": 1}
  own = vs[1].init("own")
  own.a, own.b.y, b.nest.key, b.nest.value = "own", 8, b"\0\1", ["red", "blue"]
  lg[1].k.k, lg[1].k.g.inner, lg[1].g.inner.b, b.fa.t.x, b.fa.s.name = "deep", b"data", [True] * 9, 5, "far"
  finish(step, "all", d.UsesGeneric, b)
  r = b.as_reader()
  step("reads", lambda: [b.fixed, b.fa.i.k, r.m.vs[1].own.b.y, r.m.twice.k.x, r.m.twice.twice.k, r.lg[1].k.k, r.lg[0].k, r.bare.k, r.m.as_builder().to_bytes()])
  step("unbound pair", lambda: d.Generic.Pair.new_message(key="t").as_reader().key.as_text())
  step("bare from bound", setattr, b, "bare", r.m)


@case
def any_pointer(step):
  d = load("diff")
  for name, v in {"text": "téxt", "data": b"ab\0", "struct": d.Point.new_message(x=4), "reader": d.Point.new_message(x=5).as_reader(), "int": 5, "none": None,
                  "list": [1], "caplist": d.Pointers.new_message().l, "dict": {"x": 1}, "pointer": d.Pointers.new_message(a="inner").as_reader().a}.items():
    b = d.Pointers.new_message()
    for _ in range(2):  # empty the first time
      step(f"{name} as_text", lambda b=b: b.as_reader().a.as_text())
      step(f"{name} as_struct", lambda b=b: b.as_reader().a.as_struct(d.Point))
      step(f"{name} set", setattr, b, "a", v)
    step(f"{name} bytes", b.to_bytes)
  step("init", b.init, "a")


@case
def recursion(step):
  t = load("diff").Pointers
  step("verbose reader", lambda: t.new_message().as_reader().to_dict(verbose=True))
  step("verbose builder", lambda: t.new_message().to_dict(verbose=True))
  d = {}
  for _ in range(100000):
    d = {"n": d}
  step("dict", lambda: t.new_message(**d))
  b = b0 = t.new_message()
  for _ in range(20000):
    b = b.init("n")
  step("copy", lambda: b0.copy().to_bytes())
  step("size", lambda: b0.total_size.word_count)
  step("str", lambda: str(b0))
  step("replace", b0.init, "n")


@case
def lists(step):
  d = load("diff")
  rng = random.Random(1)
  for t in (d.Lists, d.Nested):
    for name, f in t.schema.fields.items():
      for n in (0, 1, 7, 8, 64, 65):
        b = t.new_message()
        step(f"{name} init {n}", b.init, name, n)
        step(f"{name} bytes {n}", b.to_bytes)
      step(f"{name} set", lambda f=f, t=t, name=name: t.new_message(**{name: gen_field(rng, f, 3)}).to_bytes())
  b = d.Lists.new_message()
  for f, n in (("v", 2**29 - 1), ("z", 2**29 - 1), ("v", 2**29), ("z", 2**29), ("i8", 2**29), ("i64", 2**29 - 1), ("b", 1000003), ("v", -1), ("v", 2**64)):
    step(f"huge {f} {n}", lambda f=f, n=n: len(b.init(f, n)))
  step("huge bytes", lambda: len(b.to_bytes()))
  b.init("v", 2**28)
  step("amplified", lambda: len(read(d.Lists, b.to_bytes()).v))
  step("unlimited", lambda: len(read(d.Lists, b.to_bytes(), traversal_limit_in_words=2**64 - 1).v))
  s = d.Lists.new_message(s=[{"x": i} for i in range(5)])
  step("struct element", lambda: s.s.__setitem__(1, s.s[3]))
  step("struct element from itself", lambda: s.s.__setitem__(2, s.s[2]))
  step("struct elements", lambda: s)


@case
def builders(step):
  """The same random operations must give the same bytes, for all sizes of the first segment."""
  for name, t in ((n, getattr(load("diff"), n)) for n in STRUCTS):
    for seed in range(24):
      rng = random.Random(f"{name}{seed}")
      donor = t.new_message(num_first_segment_words=rng.choice([1, 9, None]))
      sub = lambda what, *args, pre=f"{name} {seed}": step(f"{pre} {what}", *args)  # noqa: E731
      sub("from_dict", donor.from_dict, gen_dict(rng, t.schema, 3))
      b = t.new_message(num_first_segment_words=[1, 2, 3, 7, 20, 100, None, 1024][seed % 8])
      mutate(sub, rng, b, t.schema, 12, donor.as_reader() if seed % 2 else donor)
      finish(step, f"{name} {seed}", t, b)


@case
def evolution(step):
  old, new = load("old"), load("new")
  for seed in range(60):
    rng = random.Random(seed)
    writer, reader = (old.Root, new.Root) if seed % 2 else (new.Root, old.Root)
    w = writer.new_message(num_first_segment_words=rng.choice([1, 8, 30, None]))
    w.from_dict(gen_dict(rng, writer.schema, 3))
    r = step(f"{seed} read", read, reader, w.to_bytes())
    for f in reader.schema.fieldnames:
      step(f"{seed} {f}", r._get, f)
    step(f"{seed} copied", lambda r=r: r.as_builder().to_bytes())
    b = r.as_builder(num_first_segment_words=rng.choice([1, 8, 50, None]))
    mutate(lambda what, *args, pre=seed: step(f"{pre} {what}", *args), rng, b, reader.schema, 12, r)
    finish(step, f"{seed} mutated", reader, b)

  # unknown enumerants and discriminants
  r = read(old.Root, new.Root.new_message(e="c", es=[{"v": "c"}, {"v": "a"}], r={"x": 3}).to_bytes())
  b = r.as_builder()
  step("which", lambda: r.which())
  step("enum", lambda: [r.e, r.es[0].raw, r.e == 2, r.e == r.es[0], str(r)])
  step("enum str", lambda: str(r.e))
  step("copy enum", b._set, "e", r.e)
  for f, v in {"p": 4, "e": 5, "q": "x"}.items():
    step(f"set {f}", b._set, f, v)
  for v in (65535, 65536, -1, "nope"):
    step(f"set e {v}", b._set, "e", v)
  finish(step, "odd enum", old.Root, b)

  def mixed(src, dst):
    a, b = src.Root.new_message(item={"x": 3}, items=[{"x": 4}, {"x": 5}]), dst.Root.new_message()
    b.item = a.item
    b.items = a.items
    b.item.x += 1
    b.items[0].x += 1
    b.items[1] = a.item
    assert [read(m.Root, b.to_bytes()).to_dict()["items"][i]["x"] for m in (src, dst) for i in (0, 1)] == [5, 3, 5, 3] and b.item.x == 4
  step("mixed old to new", mixed, old, new)
  step("mixed new to old", mixed, new, old)


# ***** wire data by hand: a message is a list of segments, which are lists of words *****

def word(v):
  return v.ljust(8, b"\0") if isinstance(v, bytes) else struct.pack("<Q", v)


def message(*segments):
  head = struct.pack(f"<{len(segments) + 1}I", len(segments) - 1, *map(len, segments))
  return head + bytes(-len(head) % 8) + b"".join(word(w) for s in segments for w in s)


def sp(off, data, ptrs):
  return (off & 0x3fffffff) << 2 | data << 32 | ptrs << 48


def lp(off, esize, n):
  return (off & 0x3fffffff) << 2 | 1 | esize << 32 | n << 35


def far(seg, off, double=0):
  return 2 | double << 2 | off << 3 | seg << 32


HI, P5, Z2, Z3, Z4 = (lp(0, 2, 3), b"hi"), 5 | 6 << 32, [0] * 2, [0] * 3, [0] * 4  # text; Point(x=5, y=6^-1); null pointers
T, L, S, LS, LT = sp(0, 0, 1), [sp(0, 0, 3), *Z2], [sp(0, 0, 4), *Z3], [sp(0, 0, 5), *Z4], [sp(0, 0, 6), 0, *Z4]  # up to that field of Pointers
WIRE = {
  "near": [[T, *HI]], "far root": [[far(1, 0)], [T, *HI]], "far root in own segment": [[far(0, 1), T, *HI]],
  "double far root": [[far(1, 0, 1)], [far(2, 1), T], [0, *HI]], "pad at segment end": [[far(1, 3)], [0, *HI, sp(-3, 0, 1)]],
  "double pad at segment end": [[far(1, 1, 1)], [0, far(0, 1), T]], "double pad with offset in tag": [[far(1, 0, 1)], [far(2, 0), sp(5, 0, 1)], [*HI]],
  "double pad, empty target at end": [[sp(0, 0, 9), *Z4, *Z4, far(1, 0, 1)], [far(2, 1), sp(0, 0, 0)], [0]],
  "pad past the end": [[far(1, 4)], [0, *HI, 0]], "half a double pad": [[far(1, 0, 1)], [far(0, 0)]], "far to far": [[far(1, 0)], [far(2, 0)], [T, *HI]],
  "double far to double far": [[far(1, 0, 1)], [far(2, 0, 1), T], [far(0, 0), 0]], "double pad without far": [[far(1, 0, 1)], [sp(0, 0, 0), T]],
  "double pad with far tag": [[far(1, 0, 1)], [far(0, 0), far(0, 0)]], "far to itself": [[far(0, 0)]], "unknown segment": [[far(7, 0)], [0]],
  "double far, unknown segment": [[far(1, 0, 1)], [far(9, 0), sp(0, 0, 0)]], "far null": [[T, far(1, 0)], [0]],
  "empty segments": [[far(3, 0)], [], [], [T, *HI], []],
  "far text": [[sp(0, 0, 2), far(1, 0), far(2, 0, 1)], [*HI], [far(1, 1), lp(0, 2, 2)]], "far struct": [[*S, far(1, 1)], [P5, sp(-2, 1, 0)]],
  "double far struct": [[*S, far(1, 1, 1)], [P5, far(1, 0), sp(0, 1, 0)]], "far list": [[*LS, far(1, 0)], [lp(0, 7, 2), sp(2, 1, 0), P5, P5]],
  "double far list": [[*LS, far(1, 0, 1)], [far(1, 2), lp(0, 7, 2), sp(2, 1, 0), P5, P5]],
  "list of far pointers": [[*LT, far(1, 0)], [lp(0, 6, 3), far(2, 0), 0, far(2, 2, 1)], [*HI, far(2, 1), lp(0, 2, 3)]],
  "list tag count too big": [[*LS, lp(0, 7, 1), sp(2, 1, 0), P5]], "list tag count small": [[*LS, lp(0, 7, 3), sp(1, 1, 0), P5, P5, P5]],
  "list tag is a list": [[*LS, lp(0, 7, 1), lp(1, 1, 0), P5]], "words as structs": [[*LS, lp(0, 5, 2), P5, P5]],
  "bytes as structs": [[*LS, lp(0, 2, 9), P5, P5]],
  "pointers as structs": [[*LS, lp(0, 6, 1), 0]], "bits as structs": [[*LS, lp(0, 1, 3), 7]], "voids as structs": [[*LS, lp(0, 0, 3)]],
  "structs as int16s": [[*L, lp(0, 7, 4), sp(2, 1, 1), P5, 0, P5, 0]], "structs without data as int16s": [[*L, lp(0, 7, 2), sp(2, 0, 1), 0, 0]],
  "int8s as int16s": [[*L, lp(0, 2, 4), P5]], "int64s as int16s": [[*L, lp(0, 5, 2), P5, 7]],
  "structs as texts": [[*LT, lp(0, 7, 4), sp(2, 1, 1), 1, lp(2, 2, 3), 2, 0, b"hi"]], "zero size structs": [[*LS, lp(0, 7, 0), sp(1000, 0, 0)]],
  "amplified structs": [[*LS, lp(0, 7, 0), sp(2**29 - 1, 0, 0)]], "amplified voids": [[*L, lp(0, 0, 2**29 - 1)]], "text without nul": [[T, lp(0, 2, 2), b"hi"]],
  "text of no bytes": [[T, lp(0, 2, 0)]], "text of int16s": [[T, lp(0, 3, 2), b"hi"]], "text in structs": [[T, lp(0, 7, 1), sp(1, 1, 0), b"hi"]],
  "text not utf8": [[T, lp(0, 2, 3), b"\xff\xfe"]], "text is a struct": [[T, sp(0, 1, 0), b"hi"]], "text is a capability": [[T, 3, b"hi"]],
  "text past the end": [[T, lp(0, 2, 9), b"hi"]], "text before the start": [[T, lp(-9, 2, 3), b"hi"]], "data past the end": [[sp(0, 0, 2), 0, lp(5, 2, 0)]],
  "struct is a list": [[*S, lp(0, 2, 3), b"hi"]], "struct past the end": [[*S, sp(0, 2, 0), P5]], "empty struct": [[sp(-1, 0, 0)]],
  "empty struct far off": [[sp(99, 0, 0)]],
  "root is a list": [[lp(0, 2, 3), b"hi"]], "root is a capability": [[3]], "cycle": [[sp(0, 0, 8), *Z4, *Z3, sp(-9, 0, 8)]],
  "longer than the schema": [[sp(0, 3, 14), 1, 2, 3, lp(13, 2, 3), *[0] * 12, lp(1, 2, 3), b"hi", b"hi"]],
  "any far": [[sp(0, 0, 10), 0, *Z4, *Z4, far(1, 0)], [*HI]], "any capability": [[sp(0, 0, 10), 0, *Z4, *Z4, 3]],
}


@case
def wire(step):
  def change(r, f):
    b = r.as_builder()
    b._set(f, r._get(f))
    b._get("ls")
    return b.to_bytes()
  t = load("diff").Pointers
  for name, segments in WIRE.items():
    r = step(name, read, t, message(*segments))
    if r is not None:
      for f in t.schema.fieldnames:
        step(f"{name}: {f}", r._get, f)
        step(f"{name}: has {f}", r._has, f)
      step(f"{name}: size", lambda r=r: r.total_size.word_count)
      for n in (None, 1):
        step(f"{name}: copy {n}", lambda r=r, n=n: r.as_builder(num_first_segment_words=n).to_bytes())
      for f in "tls":
        step(f"{name}: change {f}", change, r, f)


BAD = {
  "missing import": 'using X = import "nope.capnp"; struct B { x @0 :X.Y; }', "missing absolute": 'using X = import "/nope.capnp"; struct B { x @0 :X.Y; }',
  "syntax": "struct {", "unknown type": "struct B { x @0 :Nope; }", "ordinals": "struct B { x @1 :Int8; }", "empty": "", "duplicate": "struct B {} struct B {}",
  # not bad, but might look so
  "comment import": '# import "nope.capnp"\nstruct B { x @0 :Text = "import \\"nope\\""; }',
  "hash in string": 'struct B { x @0 :Text = "#"; y @1 :Text = "é"; }',
  "interface": "interface I { f @0 (); } struct B { i @0 :I; x @1 :Int8; }", "embed": 'struct B { x @0 :Data = embed "embed.capnp"; }',
  "enums": "struct B { e @0 :E = b; enum E { a @0; b @1; struct @2; } }", "keywords": "struct B { class @0 :Int8; def @1 :Text; self @2 :Bool; }",
}


def write(path, text):
  os.makedirs(os.path.dirname(path), exist_ok=True)
  with open(path, "w") as f:
    f.write(text)
  return path


@case
def loading(step):
  import capnp
  with tempfile.TemporaryDirectory() as tmp:
    grow = write(f"{tmp}/grow.capnp", "@0xd1ff000000000009; struct A { a @0 :Int8; }")
    step("same twice", lambda: [capnp.load(grow).A.schema == capnp.load(grow).A.schema, capnp.load(grow, "other name").__name__])
    os.chdir(tmp)
    step("relative path", lambda: capnp.load("grow.capnp").A.new_message(a=4))
    write(f"{tmp}/dir/include/c.capnp", "@0xd1ff000000000011; struct C {}")
    write(f"{tmp}/dir/b.capnp", '@0xd1ff000000000012; using C = import "/include/c.capnp"; struct B { c @0 :C.C; }')
    step("relative dir", lambda: capnp.load("./dir/b.capnp", imports=["dir"]).__name__)
    for path in ("none.capnp", "dir", write(f"{tmp}/a.txt", "@0xd1ff000000000010;")):
      step("bad path", capnp.load, path)
    step("no id", lambda: load_alone(write(f"{tmp}/noid.capnp", "struct B {}"))[0].B.new_message())
    for i, (n, text) in enumerate(BAD.items()):
      step(n, lambda p: load_alone(p)[0].B.new_message(), write(f"{tmp}/{n}.capnp", f"@0xd1ff0000000001{i:02x};\n{text}\n"))


# ***** comparing *****

def run(lib, name):
  env = os.environ | {"PYTHONPATH": os.path.abspath(os.environ["UPSTREAM"] if lib == "upstream" else os.path.dirname(fastcapnp.DIR))}
  results, skip = {}, []
  while True:
    r = subprocess.run([sys.executable, os.path.abspath(__file__), "--child", lib, name, json.dumps(skip)], env=env, capture_output=True, text=True)
    lines = [json.loads(x) for x in r.stdout.splitlines()]
    results.update(x for x in lines if len(x) == 2)
    if r.returncode == 0:
      return results
    if lib == "ours" or not lines or len(lines[-1]) == 2 or len(skip) > 200:
      raise RuntimeError(f"{lib}: {name} failed\n{r.stderr[-3000:]}")
    skip.append(lines[-1][0])
    results[skip[-1]] = "aborts"


class TestDiff(unittest.TestCase):
  maxDiff = None

  def check(self, name):
    ours = run("ours", name)
    if "UPSTREAM" in os.environ:
      theirs = run("upstream", name)
      same = {k for k in ours | theirs if theirs.get(k) == "aborts" or any(re.match(p, k) for p in KNOWN)}
      self.assertEqual({k: v for k, v in ours.items() if k not in same}, {k: v for k, v in theirs.items() if k not in same})
    self.assertEqual(hashlib.sha256(json.dumps(ours, sort_keys=True).encode()).hexdigest()[:16], DIGESTS[name], "see the top of this file")


for case_name in CASES:
  setattr(TestDiff, f"test_{case_name}", lambda self, name=case_name: self.check(name))


if __name__ == "__main__":
  if sys.argv[1:2] == ["--child"]:
    warnings.simplefilter("ignore")
    if sys.platform == "linux":
      ctypes.CDLL(None).prctl(4, 0)  # PR_SET_DUMPABLE: aborts are expected, and dumping core is slow
    lib, name, skip = sys.argv[2:]
    if lib == "ours":  # the cases import both under pycapnp's name
      sys.modules |= {"capnp": fastcapnp, "capnp.lib": fastcapnp.lib, "capnp.lib.capnp": fastcapnp.lib.capnp}
    CASES[name](Steps(name, set(json.loads(skip))))
  else:
    unittest.main()
