"""Every line from the first BAD one on has to be reported by type checkers and to raise, see test_stubgen.py"""
from typing import TYPE_CHECKING

import numpy as np

if TYPE_CHECKING:
  from stubs import stubgen as s
else:
  import os
  import fastcapnp
  s = fastcapnp.load(os.path.join(os.path.dirname(os.path.abspath(__file__)), "stubgen.capnp"), check=True)

m = s.Main.new_message()
m.init("numbers", 2)
# BAD
m.numbr
m.numbr = 1
m.child.numbr
m.number = "1"
m.number = None
m.number = np.int32(1)
m.ratio = "1"
m.ratio = np.float32(1)
m.flag = 1
m.flag = np.bool_(1)
m.text = 1
m.data = 1
m.nothing = 1
m.color = "gren"
m.color = 1.5
s.Color.gren
m.numbers = 1
m.numbers = ["a"]
m.numbers = np.zeros(2, int)
m.flags = np.zeros(2, bool)
m.colors = ["gren"]
m.child = 1
m.child = None
m.numbers[0:1]
m.numbers[0] = "a"
m.init("numbr")
m.init("numbers")
m.init("child", 3)
m.position.z
m.choice.c
s.Main(numbr=1)
s.Main.new_message(number="1")
s.Mian
