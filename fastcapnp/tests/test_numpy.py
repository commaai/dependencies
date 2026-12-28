"""Lists as numpy arrays and the other way around"""
import os
import unittest
import warnings

try:
  import numpy as np
except ImportError:
  raise unittest.SkipTest("needs numpy") from None
import fastcapnp as capnp

HERE = os.path.dirname(os.path.abspath(__file__))
Diff = capnp.load(os.path.join(HERE, "diff.capnp"), imports=[HERE])
Lists, Pointers = Diff.Lists, Diff.Pointers

FLOATS = [0., -0., 1.5, -1e30, 1e-40, float("inf"), float("-inf"), float("nan"), 3.4e38]


def lists():
  for n in (0, 1, 9, 1000):
    f = (FLOATS * (n // 9 + 1))[:n]
    m = Lists.new_message(f32=f)
    yield m.f32
    yield Lists.from_bytes(m.to_bytes()).__enter__().f32
  for name, v in {"t": ["a", "bc"], "i32": [-3, 7], "u8": [1, 255], "u16": [1, 65535], "i8": [-1, 100], "b": [True, False], "u64": [1, 2**64 - 1],
                  "e": [], "f64": FLOATS}.items():
    yield getattr(Lists.new_message(**{name: v}), name)


class TestNumpy(unittest.TestCase):
  def setUp(self):
    self.enterContext(warnings.catch_warnings(action="ignore"))

  def test_lists_to_arrays(self):
    """np.array(list) must be what numpy makes of the elements."""
    for x in lists():
      for dtype in (None, float, np.float32, np.float64, "f4", ">f4", np.float16, np.int32, np.longdouble, object):
        for f in (lambda v, dtype=dtype: np.array(v, dtype=dtype), lambda v, dtype=dtype: np.asarray(v, dtype),
                  lambda v, dtype=dtype: np.array([v, v], dtype=dtype), lambda v, dtype=dtype: np.array(v, dtype=dtype, copy=True, ndmin=2)):
          if dtype is np.int32 and f(np.zeros(1)).shape == (2, 1):
            continue  # numpy asks for floats and converts them itself, without errors for what doesn't fit
          results = []
          for v in (x, list(x)):
            try:
              a = f(v)
              results.append((a.dtype, a.shape, [str(y) for y in a.ravel()] if a.dtype in (object, np.longdouble) else a.tobytes(), a.flags.writeable))
            except (TypeError, ValueError, OverflowError) as e:
              results.append(type(e))
          assert results[0] == results[1], (x._type, len(x), dtype, results)
    x = next(v for v in lists() if len(v) == 9)
    a = np.array(x)
    a[0] = 7
    assert x[0] == 0 and np.dot(x, np.ones(9)) != 0 and (x + a).dtype == float and np.concatenate([x, [1]]).shape == (10,)

  def test_sizes(self):
    for n in (np.int64(3), np.uint8(3)):
      m = Lists.new_message(num_first_segment_words=n)
      self.assertEqual(len(m.init("f32", n)), 3)
      self.assertEqual(len(Diff.Nested.new_message().init("i32", 1).init(0, n)), 3)
      with self.assertRaises(capnp.KjException), Lists.from_bytes(m.to_bytes(), traversal_limit_in_words=n) as r:
        r.to_dict()
    with self.assertRaises(TypeError):
      m.init("f32", np.float32(3))

  def test_arrays_as_values(self):
    """The same message as with lists"""
    big = np.random.default_rng(0).normal(size=(40, 6))
    def message(v): return Lists.new_message(f32=v).to_bytes()
    def assigned(v):
      m = Lists.new_message(f32=[1., 2.])
      m.f32 = v
      return m.to_bytes()
    for a in (big[0], big[:, 2], big[::-3, 1], big[:0, 0], np.array(FLOATS), np.array([1e300, -1e300, 5e-324])):
      for v in (a, np.asfortranarray(a), a.astype(np.float32)):
        assert message(v) == message(v.tolist()) and assigned(v) == assigned(v.tolist())
    for v in (big, np.zeros(()), np.zeros(3, int), np.zeros(3, ">f4"), np.zeros(3, np.float16), np.zeros(3, complex), np.zeros(3, bool),
              b"abcdefgh", bytearray(8), memoryview(b"12345678")):
      for f in (message, assigned):
        try:
          f(v)
        except Exception as e:
          assert type(e).__name__ == "KjException", (v, e)
        else:
          raise AssertionError(v)
    try:
      Pointers.new_message(t=big[0])
      raise AssertionError
    except TypeError:
      pass
    except Exception as e:
      assert type(e).__name__ == "KjException"


if __name__ == "__main__":
  unittest.main()
