"""Has to pass type checking and to run, see test_stubgen.py"""
from typing import TYPE_CHECKING, assert_type

import numpy as np

if TYPE_CHECKING:
  from stubs import stubgen as s
else:
  import os
  import fastcapnp
  s = fastcapnp.load(os.path.join(os.path.dirname(os.path.abspath(__file__)), "stubgen.capnp"), check=True)

m = s.Main.new_message(8, number=1, methodName="x")
m = s.Main(number=1)
m.number = 2
m.ratio = 1
m.ratio = 1.5
m.flag = True
m.nothing = None
m.text = "a"
m.text = b"a"
m.data = b"a"
m.data = "a"
m.data = memoryview(b"a")
m.color = "green"
m.color = s.Color.green
m.color = 1
m.color = m.color
m.numbers = [1, 2]
m.numbers = (1, 2)
m.numbers = m.numbers
m.ratios = [1, 2.5]
m.ratios = np.zeros(2, np.float32)
m.flags = [True]
m.texts = ["a", b"b"]
m.colors = ["red", "green"]
m.nested = [[1], [2, 3]]
m.child = {"number": 5}
m.child = s.Main.Child(number=5)
m.children = [{"number": 5}, s.Main.Child.new_message(number=6)]
m.children[1].number = 7
m.position = {"x": 1}
m.position.x = 1
m.choice.a = 1
m.anything = "a"
m.numbers[0] = 3
m.colors[0] = "red"
m.children[0] = {"number": 4}
m.box.init("value", 3)
m.box.value = "abc"

def read(m: s.Main) -> None:
  assert_type(m.number, int)
  assert_type(m.ratio, float)
  assert_type(m.flag, bool)
  assert_type(m.text, str)
  assert_type(m.data, bytes)
  assert_type(m.color, s.Color)
  assert_type(m.numbers[-1], int)
  assert_type(m.texts[0], str)
  assert_type(m.nested[1][0], int)
  assert_type(m.child, s.Main.Child)
  assert_type(m.position, s.Main.Position)
  assert_type([c.number for c in m.children], list[int])


read(m)
read(m.as_reader())
assert_type(s.answer, int)
assert_type(s.names[0], str)

assert_type(m.init("children", 3)[0], s.Main.Child)
assert_type(m.init("child"), s.Main.Child)
assert_type(m.init("position"), s.Main.Position)
assert_type(m.init("text", 3), str)
assert m.choice.which() == "a" and m.which() == "one"
assert m.color == s.Color.green == 1 and m.color == "green"

data = m.to_bytes()
with s.Main.from_bytes(data) as r:
  assert_type(r, s.Main)
  assert_type(r.as_builder().copy().as_reader(), s.Main)
for r in s.Main.read_multiple_bytes(data):
  assert r.number == 2 and np.array(r.ratios).tolist() == [0, 0]
