#!/usr/bin/env python3
"""Reference counts, leaks and lifetimes. Best also run with ASAN, see the README."""
import gc
import mmap
import os
import pickle
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
import warnings
import weakref
from typing import Any

import fastcapnp as capnp

DIFF = os.path.join(os.path.dirname(os.path.abspath(__file__)), "diff.capnp")
Unions = capnp.load(DIFF, imports=[os.path.dirname(DIFF)]).Unions
with tempfile.TemporaryDirectory() as tmp:
  with open(f"{tmp}/memory.capnp", "w") as out:
    out.write("""@0xe7a5147cbbecf40d; enum E { a @0; b @1; }
      struct M { next @0 :M; x @1 :Int32; kids @2 :List(M); any @3 :AnyPointer; t @4 :Text = "abc"; d @5 :Data; e @6 :E;
        ll @7 :List(List(Int8)); f @8 :List(Float32);
        union { n @9 :Void; g :group { s @10 :M; h @11 :UInt64; } } es @12 :List(E); bits @13 :List(Bool); ds @14 :List(Data); }""")
  M = capnp.load(out.name).M

FULL = {"next": {"x": 70000, "any": "text"}, "x": -70000, "kids": [{"x": 1}, {"t": "héllo"}], "t": "text" * 9, "d": b"\0data" * 9, "e": "b", "ll": [[1, 2], []],
        "f": [1.5, 2.5], "g": {"s": {"x": 3}, "h": 2**63}, "es": ["a", "b"], "bits": [True, False, True], "ds": [b"x" * 99, "QUJD"]}


class Odd:
  def __bool__(self):
    raise ZeroDivisionError

  __index__ = __str__ = __bool__


def make(x=5):
  b = M.new_message(**FULL)
  b.kids[0].next = b.next
  b.kids[0].x = x
  return b


def raises(fn, *args, **kwargs):
  try:
    fn(*args, **kwargs)
  except Exception:
    return
  raise AssertionError(f"{fn} did not raise")

# ***** every entry point, with its error paths *****

DATA = make().to_bytes()
TRUNCATED = DATA[:len(DATA) // 16 * 8]
HOSTILE = [DATA[:i] + bytes([255 - DATA[i]]) + DATA[i + 1:] for i in range(8, len(DATA), 11)]
ODD = Odd()
SPLIT = M.from_bytes(DATA).as_builder(1).to_bytes()  # one segment per object


def reading():
  for data in (DATA, SPLIT, bytearray(DATA), memoryview(DATA)):
    with M.from_bytes(data, traversal_limit_in_words=9999, nesting_limit=20) as m:
      for name in set(m.schema.fieldnames) - {"n"}:
        m._get(name), m._has(name), getattr(m, name), m._get_by_field(m.schema.fields[name])
      m.g.s.x, m.kids[-1].t, list(m.kids), [list(inner) for inner in m.ll], list(m.f), list(m.es), list(m.bits), list(m.ds)
      m.next.any.as_text()
      raises(m.next.any.as_struct, M), m.any.as_struct(M).x, m.any.as_text()
      str(m), repr(m), str(m.kids), m.total_size.word_count, dir(m), m.schema.fields["x"].proto.name, m.schema.node.displayName
      m.which(), m.which == "g", m.which == m.which, m.which != 3, m.which.raw, repr(m.which), str(m.which), raises(m.which, 1), raises(hash, m.which)
      m.e == "b", m.e == 1, m.e == m.es[1], m.e.raw, hash(m.e), repr(m.e), {m.e: 1}
      m.to_dict(), raises(m.to_dict, True), m.to_dict(encode_bytes_as_base64=True), m.as_builder(), m.as_builder(3), pickle.loads(pickle.dumps(m))
  assert len(list(M.read_multiple_bytes(DATA * 3))) == 3
  e = Unions.new_message(plain={}).as_reader()
  e.to_dict(True), e.to_dict(verbose=True, encode_bytes_as_base64=True)


def reading_errors():
  m = M.from_bytes(DATA)
  raises(m.any.as_struct, m), raises(m._get, "nope"), raises(getattr, m, "nope"), raises(m._get, 1), raises(m._has, "nope"), raises(m._has, 1)
  raises(m._get_by_field, "x"), raises(getattr, m, "n")
  raises(m._get_by_field, Unions.schema.fields["plain"]), raises(setattr, m, "x", 1), raises(m.to_dict, 1, 2, 3, 4), raises(m.to_dict, nope=1)
  raises(m.kids.__getitem__, 2), raises(m.kids.__getitem__, "x"), raises(m.kids.__getitem__, ODD), raises(m.as_builder, "x"), raises(m.as_builder, 1, 2)
  for args in ((), (1,), ("x",), (DATA[1:],), (b"",), (TRUNCATED,), (memoryview(DATA * 2)[::2],), (DATA, "x"), (DATA, None, "x"), (DATA, ODD, ODD), (DATA,
      1), (DATA, -1),
               (DATA, None, 0), (DATA, 1, 2, 3, 4)):
    raises(lambda *a: M.from_bytes(*a).to_dict(), *args)
    if args[:1] != (b"",):  # no messages
      raises(lambda *a: [m.to_dict() for m in M.read_multiple_bytes(*a)], *args)
  raises(M.from_bytes, DATA, nope=1), raises(M.read_multiple_bytes, DATA, nope=1)
  for data in HOSTILE:
    for op in (lambda m: m.to_dict(verbose=True), str, lambda m: m.as_builder().to_dict(), lambda m: m.total_size,
        lambda m: [m._get(n) for n in m.schema.fieldnames]):
      try:
        op(M.from_bytes(data, traversal_limit_in_words=500))
      except (capnp.KjException, UnicodeDecodeError, RuntimeError):
        pass


def building():
  b: Any = make()
  other = make()
  for name in b.schema.fieldnames:
    if name != "n":
      setattr(b, name, getattr(other, name)), b._set(name, getattr(other.as_reader(), name)), b._set_by_field(b.schema.fields[name], getattr(b, name))
  b.any = other.kids
  b.any = other.next.any
  b.any = b"blob"
  b.t, b.d = b"bytes", memoryview(b"view")
  b.kids = (b.kids[1], {"kids": [other]})
  kids: Any = b.kids
  kids[0] = kids[1]
  b.f = [1.5, 2, 3]
  b.e = b.e
  b.es[0] = b"b"
  b.kids = b.kids
  b.init("ll", 3).init(1, 4)[-1] = 7
  b.init("kids", size=300)[5].init("g").init("s").init("d", 3000)
  b.init("ds", 2).init(0, 5), b.init("t", 4)
  b._init_by_field(b.schema.fields["next"]).from_dict(FULL)
  b.total_size, raises(make().to_dict, verbose=True), str(b), repr(b), b.copy(), pickle.loads(pickle.dumps(b)), b.as_reader().kids[0].to_dict()
  b.to_bytes(), b.to_bytes(), b.clear_write_flag()
  M.new_message(1, x=3), M.new_message(num_first_segment_words=5), M.new_message(None), M(x=4), M.from_bytes(DATA, builder=True).to_bytes()


def building_errors():
  b = make()
  released = memoryview(b"x")
  released.release()
  for name in b.schema.fieldnames:
    for v in (ODD, object, 2**70, -2**70, 1e300, "\ud800", "nope", b"\xff", released, memoryview(b"abcd")[::2], [ODD], [[ODD]], [2**70], {"nope": 1}, {1: 1},
        {"x": ODD}, {"d": "?"}):
      for fn in (lambda n, v: setattr(b, n, v), b._set, lambda n, v: b.from_dict({n: v}), lambda n, v: M.new_message(**{n: v})):
        try:
          fn(name, v)
        except (capnp.KjException, TypeError, ValueError, AttributeError, OverflowError, BufferError, ZeroDivisionError):
          pass
    raises(b.init, name, 2**29), raises(b.init, name, -1), raises(b.init, name, ODD), raises(b._set, b.schema.fields[name], ())
  b = make()
  raises(b.init, "x"), raises(b.init, "nope"), raises(b.init), raises(b.init, 1, 2, 3), raises(b.init, "x", 3), raises(delattr, b, "x")
  raises(setattr, b, "nope", 1), raises(b._set, 1)
  raises(b.kids.__setitem__, 9, {}), raises(b.kids.__setitem__, 0, 1), raises(b.kids.__setitem__, "x", 1), raises(b.kids.__delitem__, 0)
  raises(b.kids.__setitem__, 0, {"x": ODD})
  raises(b.ll.init, 0), raises(b.ll.init, 9, 1), raises(b.ll.init, 0, 2**29), raises(b.ll.init, 0, "x"), raises(b.ll.init, "x", 0), raises(b.kids.init, 0, 1)
  raises(b.next.to_bytes), raises(b.from_dict, 1), raises(M.new_message, 1, 2), raises(M.new_message, "x"), raises(M.new_message, -1), raises(b.copy, "x")
  raises(capnp._StructSchemaField), raises(capnp._StructSchemaField, 1, 2), raises(object.__new__, type(b)), raises(type(b)), raises(pickle.dumps, b.e)


def scribble():
  """Reuse what was freed too early."""
  gc.collect()
  return [M.new_message(d=b"\xee" * n) for n in (8, 4000, 9000)] + [bytes([238]) * n for n in range(16, 2000, 16)]


def check(m, x=5):
  scribble()
  assert m.kids[0].x == x and m.kids[1].t == "héllo" and m.d == FULL["d"] and m.g.h == 2**63 and list(m.f) == [1.5, 2.5] and m.ll[0][1] == 2


class TestMemory(unittest.TestCase):
  def setUp(self):
    self.enterContext(warnings.catch_warnings(action="ignore"))  # about messages that are written twice

  def test_no_leaks(self):
    watched = [None, True, False, ODD, DATA, SPLIT, FULL, *FULL, FULL["kids"], *HOSTILE, M, M.schema, *map(sys.intern, M.schema.fieldnames), make().e,
        make().which, type(make())]

    def growth(fn):
      sys._clear_type_cache()  # it holds on to names
      gc.collect()
      refs, blocks = [sys.getrefcount(o) for o in watched], sys.getallocatedblocks()
      for _ in range(10):
        fn()
      sys._clear_type_cache()
      gc.collect()
      blocks = sys.getallocatedblocks() - blocks
      now = [sys.getrefcount(o) for o in watched]
      return blocks, [(o, n - before) for o, before, n in zip(watched, refs, now, strict=True) if abs(n - before) > 2]

    for fn in (reading, reading_errors, building, building_errors):
      for _ in range(3):
        fn()
      rounds = [growth(fn) for _ in range(3)]  # what leaks does so in each round, unlike the interpreter's own caches
      assert not all(refs for _, refs in rounds), f"{fn.__name__}: {str(rounds)[:500]}"
      assert min(blocks for blocks, _ in rounds) < 10, f"{fn.__name__} leaks {[blocks for blocks, _ in rounds]} objects"

  def test_new_objects_have_one_reference(self):
    """Whatever was in their memory before. Python's debug allocator fills it with a pattern that looks immortal."""
    code = f"import sys, fastcapnp; P = fastcapnp.load({DIFF!r}, imports=[{os.path.dirname(DIFF)!r}]).Pointers; m = P.new_message(ls=[{{}}]); " + \
           "r = P.from_bytes(m.to_bytes()); assert all(0 < sys.getrefcount(o) < 9 for o in (r.ls, r.ls[0], iter(r.ls), m.ls, m, r))"
    subprocess.run([sys.executable, "-c", code], env=os.environ | {"PYTHONMALLOC": "debug"}, check=True)

  @unittest.skipUnless(sys.platform == "linux", "needs /proc")
  def test_rss_is_flat(self):
    """Segments and segment tables aren't Python's memory."""
    big = {"d": b"x" * 100000, "kids": [{}] * 100}

    def churn(n):
      for _ in range(n):
        M.from_bytes(M.new_message(1, **big).to_bytes(), builder=True).copy().init("kids", 1000)
        raises(lambda: M.from_bytes(SPLIT[:-8]))
        raises(lambda: M.new_message(1, d=b"x" * 100000, x="x"))
      with open("/proc/self/statm") as f:
        return int(f.read().split()[1]) * mmap.PAGESIZE
    before = churn(300)
    if "PYTHONMALLOC" not in os.environ:  # ASAN quarantines freed memory
      assert churn(3000) - before < 20e6

  def test_children_outlive_root(self):
    for new in (make, lambda: M.from_bytes(bytes(bytearray(DATA))), lambda: M.from_bytes(bytearray(SPLIT)), lambda: make().as_reader(),
        lambda: M.from_bytes(DATA).as_builder(1)):
      kid, group, element, any_, lists = new().kids[1], new().g.s, new().kids[0].next, new().next.any, new().ll[0]
      scribble()
      assert kid.t == "héllo" and group.x == 3 and element.x == 70000 and any_.as_text() == "text" and list(lists) == [1, 2]
      it = iter(new().kids)
      scribble()
      assert next(it).x == 5
      scribble()
      assert next(it).t == "héllo" and next(it, None) is None and next(it, None) is None
      check(new())
      opaque = new().to_dict()["next"]["any"]
      scribble()
      assert opaque.as_text() == "text"
    many = M.read_multiple_bytes(bytes(bytearray(DATA * 3)))
    first = next(many)
    scribble()
    check(next(many)), check(next(many)), check(first)

  def test_buffers(self):
    source = bytearray(DATA)
    m = M.from_bytes(source)
    raises(source.clear)  # it's exported
    kid = m.kids[0]
    del m
    raises(source.append, 1)
    del kid
    source.clear()

    view = memoryview(bytearray(b"\0" * 8 + DATA))
    m = M.from_bytes(view[8:])
    view.release()
    check(m)
    with tempfile.TemporaryFile() as f:
      f.write(DATA)
      f.flush()
      mapped = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
      m = M.from_bytes(mapped)
      raises(mapped.close)
      del mapped
      check(m)

    source = bytearray(DATA)  # changing the bytes under a reader is allowed to give garbage, but no more than that
    m = M.from_bytes(source)
    handles = [m.kids, m.next, m.ll, m.next.any, m.kids[0].next, m.f]
    for i in range(8, len(source)):
      source[i] ^= 0xff
      for h in handles:
        try:
          str(h), h.to_dict() if hasattr(h, "to_dict") else h.as_text() if hasattr(h, "as_text") else list(h)
        except (capnp.KjException, UnicodeDecodeError, RuntimeError):
          pass
      source[i] ^= 0xff
    check(m)

  def test_aliasing(self):
    b = make()
    r = b.as_reader()
    b.kids[0].x = 6
    check(r, 6)
    old = [b.kids, b.kids[0], b.next, b.ll[0], b.f, r.kids, r.next, b.next.any, iter(b.kids)]
    for _ in range(3):
      b.init("kids", 2000), b.init("next"), b.init("ll", 50), b.init("f", 4000)
      b.kids[1999].x = 9
      for h in old:
        str(h)
      old[0][1].t = "stale" * 1000
      old[0][0] = b.kids[1999]
      old[2].init("kids", 5)
      old[3][0] = 100
    assert b.kids[0].x == 0 and b.kids[1999].x == 9 and not b.next._has("kids") and list(b.f) == [0] * 4000 and len(b.ll[0]) == 0
    assert M.from_bytes(b.to_bytes()).kids[1999].x == 9
    b = make()
    for fn in (lambda: setattr(b, "next", b), lambda: setattr(b, "any", b), lambda: b.kids.__setitem__(0, b), lambda: setattr(b, "kids", [b, b.kids])):
      try:
        fn()
      except capnp.KjException:
        pass
      try:
        str(b.as_reader().to_dict())
      except capnp.KjException:
        pass
      b.to_bytes()

  def test_containers_changed_during_assignment(self):
    class Evil:
      def __str__(self):  # for the error message
        victim.clear()
        scribble()
        return "evil"

    for victim, assign in (([{"d": Evil(), "x": i} for i in range(9)], lambda v: M.new_message(kids=v)), ({"d": Evil(), "kids": [{}], "x": 3},
        M.new_message().from_dict),
                           ([[{"d": Evil()}], 1, 2], lambda v: setattr(make(), "kids", v[0]))):
      try:
        assign(victim)
      except (RuntimeError, capnp.KjException):
        pass

  def test_recursion_is_bounded(self):
    b = leaf = M.new_message()
    for _ in range(100000):
      leaf = leaf.init("next")
    for op in (b.copy, b.to_dict, lambda: b.total_size, lambda: str(b), lambda: b.as_reader().to_dict(), lambda: M.new_message(next=b),
        lambda: M.from_bytes(DATA).to_dict(verbose=True)):
      raises(op)
    nested: dict = {}
    for _ in range(100000):
      nested = {"next": nested}
    threading.stack_size(2**28)  # ASAN's frames are large
    deep = threading.Thread(target=raises, args=(M.new_message().from_dict, nested))
    deep.start()
    deep.join()
    threading.stack_size(0)
    while nested:
      nested = nested.get("next", {})

  def test_exceptions_from_bool_are_raised(self):
    for fn in (lambda: make().to_dict(ODD), lambda: M.from_bytes(DATA, builder=ODD), lambda: M.from_bytes(DATA).to_dict(encode_bytes_as_base64=ODD)):
      try:
        fn()
      except ZeroDivisionError:
        continue
      raise AssertionError("not raised")

  def test_threads(self):
    shared: list = [make(), M.from_bytes(DATA)]
    errors: list = []

    def work(seed):
      try:
        for i in range(150):
          check(M.from_bytes(make(seed * 1000 + i).to_bytes()), seed * 1000 + i)
          shared[0].kids = [{"x": seed, "d": "QUJD"}, {"t": "héllo"}] * (i % 40 + 1)
          str(shared[1]), shared[0].kids[-1].x, shared[0].to_dict()  # may be half done, as decoding base64 can switch threads  # ty: ignore
          shared[i % 2] = make(0) if i % 2 == 0 else M.from_bytes(shared[0].to_bytes())
      except Exception as e:
        errors.append(repr(e))
    interval = sys.getswitchinterval()
    sys.setswitchinterval(1e-5)
    threads = [threading.Thread(target=work, args=(i,)) for i in range(4)]
    for t in threads:
      t.start()
    for t in threads:
      t.join()
    sys.setswitchinterval(interval)
    assert not errors, errors

  def test_reused_bound_methods(self):
    """Attribute access hands out the same method object again if nobody can tell."""
    first, second = make(1), make(2)
    method = weakref.ref(first.to_bytes)
    del first
    alive = method()
    assert alive is None or alive.__self__ is not None
    del alive
    held, expected = second.to_bytes, second.to_bytes()
    del second
    scribble()
    assert make(3).to_bytes() != expected
    assert held() == expected == held.__self__.to_bytes()

  def test_with_keeps_the_message(self):
    data = bytearray(DATA)
    with M.from_bytes(data):  # without `as`
      gc.collect()
      raises(data.extend, b"12345678")
    data.extend(b"12345678")
    b = make()
    count = lambda: sys.getrefcount(b)  # reads b in the same way each time: Python 3.14 borrows some locals  # noqa: E731
    refs = count()
    leave = type(b).__exit__.__get__(b)
    assert count() == refs + 1 and leave(None, None, None) is None and b.__exit__(None, None, None) is None
    del leave
    assert count() == refs
    try:
      with b as x:
        raise KeyError
    except KeyError:
      assert x is b
    del x
    assert count() == refs

  def test_to_dict_of_unreadable_union_members(self):
    """pycapnp leaves them out, unless its error message is not UTF-8: that has the byte in place of the text's NUL."""
    for wrap in (lambda t: {"c": t}, lambda t: {"named": {"o": {"r": t}}}, lambda t: {"g": {"p": {}}, "named": {"o": {"r": t}}}):
      data = Unions.new_message(**wrap("Q" * 11)).to_bytes()
      for last, raised in ((b"Z", False), (b"\x7f", False), (b"\x80", True), (b"\xff", True)):
        m = Unions.from_bytes(data.replace(b"Q" * 11 + b"\0", b"Q" * 11 + last)).__enter__()
        for verbose in (False, True):
          if raised:
            with self.assertRaisesRegex(capnp.KjException, "NUL-terminated"):
              m.to_dict(verbose=verbose)
          else:
            assert "Q" not in str(m.to_dict(verbose=verbose))

  def test_methods_that_the_stack_borrows(self):
    """Python 3.14 calls a method in a local variable without its own reference."""
    a, b, name = make(1), make(2), sys.intern("kids")
    get, slot = a._get, b._get
    del a
    for _ in range(100):  # until specialized
      assert get(make(3)._get("t") and name)[0].x == 1 and slot(name)[0].x == 2 and make(4)._get(slot("t") and name)[0].x == 4
      slot = make(5)._get
      assert [f(name)[0].x for f in (get, slot, make(6)._get)] == [1, 5, 6]
      slot = b._get
    scribble()
    check(get.__self__, 1), check(slot.__self__, 2)

  def test_weakref_callbacks_that_bind_methods(self):
    a, b, held = make(1), make(2), []
    for _ in range(50):
      m = make(3)
      wr = weakref.ref(m.to_bytes, lambda _: held.append(b.to_dict))  # rebinds the other slot while m dies
      keep = m.to_dict
      del m
      assert keep()["kids"][0]["x"] == 3
      del wr
      m = make(4)
      wr = weakref.ref(m.to_bytes, lambda _: held.append(make(5).to_bytes))  # refills the slot while it is emptied
      assert a.to_bytes() == make(1).to_bytes()
      del m, wr
    assert all(h() for h in held)

  def test_type_methods_with_other_objects(self):
    for t in (type(make()), type(make().as_reader())):
      raises(t.__enter__.__get__, Odd())
      raises(t.__delattr__, make(), 5)
      t.__exit__.__get__(Odd())(None, None, None)

  def test_buffers_cannot_be_released(self):
    data = bytearray(DATA)
    r = M.from_bytes(data)
    assert not any(type(o) is memoryview and o.obj is data for o in gc.get_objects())
    raises(data.clear)
    assert r.kids[0].x == 5

  def test_failed_list_upgrade_keeps_the_list(self):
    n, slot = M.schema.node.struct, M.schema.fields["kids"].proto.slot.offset
    pointers = [0] * n.pointerCount
    pointers[slot] = (n.pointerCount - slot - 1) << 2 | 1 | 7 << 32
    words = [n.dataWordCount << 32 | n.pointerCount << 48, *[0] * n.dataWordCount, *pointers, 1 << 29]  # 2^27 structs of no size
    words = struct.pack(f"<II{len(words)}Q", 0, len(words), *words)
    b = M.from_bytes(words, builder=True, traversal_limit_in_words=2**64 - 1)
    for _ in range(2):
      raises(lambda: b.kids)
    assert len(b.as_reader().kids) == 1 << 27


if __name__ == "__main__":
  unittest.main()
