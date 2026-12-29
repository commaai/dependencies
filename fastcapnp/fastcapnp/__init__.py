import os

from .lib.capnp import *  # noqa: F403
from .lib.capnp import (  # noqa: F401  # "as" tells type checkers that they are public
  _DynamicEnum as _DynamicEnum,
  _DynamicListBuilder as _DynamicListBuilder,
  _DynamicListReader as _DynamicListReader,
  _DynamicStructBuilder as _DynamicStructBuilder,
  _DynamicStructReader as _DynamicStructReader,
  _StructModule as _StructModule,
  _StructSchema as _StructSchema,
  _StructSchemaField as _StructSchemaField,
)

DIR = os.path.dirname(__file__)
INCLUDE_DIR = os.path.join(DIR, "include")
SOURCES = [os.path.join(DIR, "src", f) for f in ("lite.c++", "dynamic.c++")]  # the C++ runtime. Compile it with your project's flags


def smoketest():
  import subprocess
  import sys
  import tempfile

  with tempfile.TemporaryDirectory() as tmp:
    schema = os.path.join(tmp, "test.capnp")
    with open(schema, "w") as f:
      f.write("@0xd12f9faaa6e3fdec; struct Test { value @0 :UInt32; }\n")
    subprocess.run([sys.executable, "-m", f"{__name__}.capnpc", "-o", tmp, schema], check=True)
    assert os.path.getsize(schema + ".h") and os.path.getsize(schema + ".c++") and all(map(os.path.isfile, SOURCES))
    test = load(schema).Test  # noqa: F405
    with test.from_bytes(test.new_message(value=5).to_bytes()) as msg:
      assert msg.value == 5
