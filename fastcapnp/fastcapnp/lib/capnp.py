"""Cold half of the bindings: loading, schema introspection, printing. Messages are handled by _core."""
import os
import sys
from binascii import a2b_base64, b2a_base64

from .. import _core  # ty: ignore
from .._core import (  # noqa: F401  # ty: ignore
  _DynamicEnum, _DynamicEnumField, _DynamicListBuilder, _DynamicListReader, _DynamicObjectReader, _DynamicStructBuilder, _DynamicStructReader,
)

ModuleType = type(sys)  # without the types module, which is slow to import
__all__ = ("KjException", "load", "remove_import_hook")


class KjException(Exception):
  type = "FAILED"

  @property
  def message(self):
    return str(self)

  description = message


class _MessageSize:
  __slots__ = ("cap_count", "word_count")

  def __init__(self, word_count, cap_count):
    self.word_count = word_count
    self.cap_count = cap_count


# ***** schemas *****

KINDS = ("void", "bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "float32", "float64",
         "text", "data", "list", "enum", "struct", "interface", "anyPointer", "group")
LIST, ENUM, STRUCT, GROUP = 14, 15, 16, 19


def read_node(data):
  """The Node of schema.capnp in a message from the extension"""
  if not hasattr(read_node, "type"):
    read_node.type = load(os.path.join(os.path.dirname(os.path.dirname(__file__)), "schema.capnp")).Node  # ty: ignore
  return read_node.type.from_bytes(data, traversal_limit_in_words=2**64 - 1, nesting_limit=512)  # ty: ignore


def _type_schema(kind, info):
  if kind in (STRUCT, GROUP):
    return info.empty().schema
  if kind == ENUM:
    return _EnumSchema(info)
  if kind == LIST:
    return _ListSchema(info)
  raise KjException("Schema type is unknown")


class _StructSchema:
  def __init__(self, info):
    self._info = info
    self._id, self._name, self._is_group, self._fields = info.describe()
    self.fieldnames = tuple(f[0] for f in self._fields)
    self.union_fields = tuple(f[0] for f in sorted((f for f in self._fields if f[1] >= 0), key=lambda f: f[1]))
    self.non_union_fields = tuple(f[0] for f in self._fields if f[1] < 0)
    self.fields_list = [_StructSchemaField(info, i) for i in range(len(self._fields))]
    self.fields = dict(zip(self.fieldnames, self.fields_list, strict=True))
    for i, f in enumerate(self.fields_list):
      f._schema, f._index = self, i

  @property
  def node(self):
    if "_node" not in self.__dict__:
      self._node = read_node(self._info.node())
    return self._node

  def __eq__(self, other):
    return isinstance(other, _StructSchema) and self._id == other._id

  def __hash__(self):
    return hash(self._id)

  def __repr__(self):
    return f'<schema for {self._name}>'


class _StructSchemaField(_core._FieldBase):
  @property
  def proto(self):
    return self._schema.node.struct.fields[self._index]

  @property
  def schema(self):
    return _type_schema(*self._schema._fields[self._index][2:])

  def __repr__(self):
    return f'<field schema for {self._schema.fieldnames[self._index]}>'


class _EnumSchema:
  def __init__(self, info):
    self._info = info
    self._id, self._names = info.describe()

  @property
  def enumerants(self):
    return {n: i for i, n in enumerate(self._names)}

  @property
  def node(self):
    return read_node(self._info.node())


class _ListSchema:
  def __init__(self, info):
    self._info = info

  @property
  def elementType(self):
    return _type_schema(*self._info.describe())


# ***** modules *****

class _StructModule:
  def __init__(self, info):
    self._info = info
    # bound C functions, so calls skip a Python frame
    self.new_message = info.new_message
    self.from_bytes = info.from_bytes
    self.read_multiple_bytes = info.read_multiple_bytes
    _add_members(self, info)

  @property
  def schema(self):
    return self._info.empty().schema

  @property
  def Reader(self):
    return self._info.types()[0]

  @property
  def Builder(self):
    return self._info.types()[1]

  def __call__(self, num_first_segment_words=None, **kwargs):
    return self.new_message(num_first_segment_words, **kwargs)


class _UnusedStructModule(_StructModule):
  """Compiles the struct when an attribute is needed, and becomes a normal _StructModule"""
  def __init__(self, info):
    self._info = info

  def __getattr__(self, name):
    _use(self)
    return getattr(self, name)

  @property
  def __dict__(self):
    _use(self)
    return self.__dict__


_attributes = _StructModule.__dict__["__dict__"].__get__  # ty: ignore


def _use(module):
  attributes = _attributes(module)
  used = _StructModule(attributes["_info"])  # may fail. Needed until the end: without it, its dict may be emptied
  for name, value in _attributes(used).items():
    attributes.setdefault(name, value)  # another thread may be here too
  module.__class__ = _StructModule


class _EnumModule:
  def __init__(self, schema):
    self.__dict__ = {"schema": schema} | schema.enumerants  # a dict of its own: attributes of ones that share keys can be slower


def _add_members(module, info):
  """The structs, enums, constants and groups in a file or struct"""
  for name, value in info.members().items():
    if isinstance(value, _core._StructInfo):
      value = _UnusedStructModule(value)
    elif isinstance(value, _core._TypeInfo):
      value = _EnumModule(_EnumSchema(value))
    module.__dict__[name] = value


STANDARD = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "include")  # imports like "/capnp/c++.capnp" always work


def load(file_name, display_name=None, imports=(), check=False):
  """Load a schema file as a module, like pycapnp's load().

  The file and all that it imports are read now, but structs are only compiled when they are first used. So that is when an error in one is
  raised, unless `check` is set: then everything is compiled now, which takes a while. Use it to test schemas.
  """
  if not os.path.isfile(file_name):
    raise OSError("File not found: " + file_name)
  if not file_name.endswith(".capnp"):
    raise ValueError(f"File does not end with .capnp, {file_name}")

  path = os.path.abspath(file_name)
  info = _core.load(path, [os.path.abspath(i) for i in imports if os.path.isdir(i)] + [STANDARD])
  if check:
    info.nodes()
  module = ModuleType(display_name or os.path.basename(file_name))
  module.__file__ = path
  module.__path__ = [os.path.dirname(path)]
  _add_members(module, info)
  return module


def remove_import_hook():
  """There is no import hook to remove; kept for compatibility."""


# ***** printing, following capnproto's stringify.c++ (MIT, see LICENSE) *****

_ESCAPES = {7: r"\a", 8: r"\b", 12: r"\f", 10: r"\n", 13: r"\r", 9: r"\t", 11: r"\v", 39: r"\'", 34: r"\"", 92: r"\\"}


def _quote(v):
  raw = v.encode() if isinstance(v, str) else v
  last = 0x7f if isinstance(v, str) else 0xff
  out = b"".join(_ESCAPES[c].encode() if c in _ESCAPES else b"\\%03o" % c if c < 0x20 or 0x7f <= c <= last else bytes([c]) for c in raw)
  return '"' + out.decode(errors="replace") + '"'


def _float(v, single):
  import math  # not at the top: every import adds to openpilot's start
  import struct
  if not math.isfinite(v):
    return "nan" if math.isnan(v) else "inf" if v > 0 else "-inf"
  if single:
    s = f"{v:.6g}"
    s = s if struct.unpack("f", struct.pack("f", _clamp(float(s))))[0] == v else f"{v:.8g}"
  else:
    s = f"{v:.15g}"
    s = s if float(s) == v else f"{v:.17g}"
  return s.replace("e+", "e")


def _clamp(v):
  return max(min(v, 3.4028234663852886e38), -3.4028234663852886e38)


def _delimit(items, mode, indent, record):
  inline = all(len(i.encode()) <= 24 and "\n" not in i for i in items) and not (record and sum(len(i.encode()) for i in items) > 64)
  if not indent or inline:
    return ", ".join(items)
  sep = "\n" + "  " * indent
  return (" " if mode == "bare" else sep) + ("," + sep).join(items) + " "


def _item(get, key, errors):
  try:
    return get(key)
  except UnicodeDecodeError as e:  # upstream decodes the finished text, so any other error comes first
    errors.append(e)
    return ""


def _print(value, kind, indent, mode, errors):
  nested = indent and indent + 1
  if value is None:
    return "void"
  if isinstance(value, bool):
    return "true" if value else "false"
  if isinstance(value, float):
    return _float(value, kind == "float32")
  if isinstance(value, (str, bytes)):
    return _quote(value)
  if isinstance(value, _DynamicEnum):
    try:
      return str(value)
    except RuntimeError:
      return f"({value.raw})"
  if isinstance(value, (_DynamicListReader, _DynamicListBuilder)):
    kind = KINDS[value._type.describe()[0]]
    return "[" + _delimit([_print(_item(value._get, i, errors), kind, nested, "bare", errors) for i in range(len(value))], mode, indent, False) + "]"
  if isinstance(value, (_DynamicStructReader, _DynamicStructBuilder)):
    if isinstance(value, _DynamicStructBuilder):
      value = value.as_reader()
    schema = value.schema
    active = None
    if schema.union_fields:
      try:
        active = value.which()
      except KjException:
        pass
    items = []
    for name, disc, kind_index, _ in schema._fields:
      if name == active if disc >= 0 else value._has(name):
        if disc == 0 and not value._has(name):
          continue
        items.append(f"{name} = " + _print(_item(value._get, name, errors), KINDS[kind_index], nested, "prefixed", errors))
    return "(" + _delimit(items, mode, indent, True) + ")"
  if isinstance(value, _DynamicObjectReader):
    return "<opaque pointer>"
  return str(value)


def _text(value, indent=1):
  errors = []
  text = _print(value, None, indent, "bare", errors)
  if errors:
    raise errors[0]
  return text


def _repr(value):
  text = _text(value, 0)
  builder = isinstance(value, (_DynamicStructBuilder, _DynamicListBuilder))
  what = "builder" if builder else "reader"
  if isinstance(value, (_DynamicListReader, _DynamicListBuilder)):
    return f"<capnp list {what} {text}>"
  return f"<{value.schema._name} {what} {text}>"


# ***** pickling *****

def _struct_reducer(schema_id, data):
  return _core.find(schema_id).from_bytes(data)


def _reduce(value):
  if value.schema._is_group:
    raise KjException("groups cannot be pickled")
  message = value.copy() if isinstance(value, _DynamicStructBuilder) else value.as_builder()  # it may be a part of another
  return _struct_reducer, (value.schema._id, message.to_bytes())


_core.init(KjException, _StructSchema, _text, _repr, _MessageSize,
           lambda v: b2a_base64(v, newline=False).decode(), a2b_base64, _reduce)
