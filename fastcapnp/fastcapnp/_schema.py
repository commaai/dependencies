"""Schemas as Python objects, for the C++ code generator. Made of the Nodes that the extension compiles, see schema.capnp."""
import os
import struct
from dataclasses import dataclass, field
from typing import Any

from . import _core  # ty: ignore
from .lib import capnp

NO_DISCRIMINANT = 0xffff
CXX_NAMESPACE_ID = 0xb9c6f99ebf805f2c
CXX_NAME_ID = 0xf264a779fef191ce
SIZES = {"Void": None, "Bool": 0, "Int8": 3, "Int16": 4, "Int32": 5, "Int64": 6, "UInt8": 3, "UInt16": 4, "UInt32": 5, "UInt64": 6,
         "Float32": 5, "Float64": 6, "enum": 4}  # log2 of the number of bits
KINDS = {k.lower(): k for k in SIZES} | {"text": "Text", "data": "Data"}


@dataclass
class Type:
  kind: str                    # Void, Bool, .. as in schemas, or "List", "enum", "struct", "param"
  node: "Node | None" = None   # for enum and struct
  elem: "Type | None" = None   # for List
  args: tuple = ()             # for enum and struct: (param name, Type) bindings of a generic
  param: str = ""              # for param

  @property
  def lg_size(self):
    return SIZES.get(self.kind, -1)

  @property
  def is_pointer(self):
    return self.lg_size == -1

  @property
  def is_blob(self):
    return self.kind in ("Text", "Data")

  def bind(self, args):
    """This type with its type parameters replaced, by name"""
    if self.kind == "param":
      return args.get(self.param) or Type("AnyPointer")
    return Type(self.kind, self.node, self.elem and self.elem.bind(args), tuple((n, a.bind(args)) for n, a in self.args))


@dataclass
class Field:
  name: str
  discriminant: int
  annotations: dict            # ID -> str
  group: Any = None            # Node, set for groups and named unions, else type and offset are
  type: Any = None             # Type
  offset: int = 0              # in multiples of the field's size
  default: object = None       # number, content of Text and Data, or a segment for structs and lists. None: no explicit default


@dataclass(eq=False)
class Node:
  kind: str                    # file, struct, enum, const, annotation
  id: int
  name: str
  display_name: str
  parent: Any = None           # Node
  nested: list = field(default_factory=list)
  annotations: dict = field(default_factory=dict)
  params: tuple = ()           # type parameters
  # struct
  data_words: int = 0
  pointers: int = 0
  is_group: bool = False
  discriminant_count: int = 0
  discriminant_offset: int = 0
  fields: list = field(default_factory=list)
  # enum
  enumerants: list = field(default_factory=list)
  enumerant_annotations: list = field(default_factory=list)
  # const
  type: Type | None = None
  value: object = None         # like Field.default
  # file
  path: str = ""
  imports: list = field(default_factory=list)  # [(file, what the import says)]


def type_params(node):
  """Names of the type parameters of a node and what encloses it, outermost first"""
  return (type_params(node.parent) if node.parent else ()) + node.params


def scalar_bits(t, v):
  """The value as an unsigned integer of the type's size"""
  if t.kind.startswith("Float"):
    f = "f" if t.kind == "Float32" else "d"
    return int.from_bytes(struct.pack("<" + f, v), "little")
  return int(v) & ((1 << (1 << t.lg_size)) - 1)


def load(path, import_paths):
  """Compiles a file and all that it imports. Returns the Node of the file"""
  info = _core.load(os.path.abspath(path), [os.path.abspath(p) for p in import_paths] + [capnp.STANDARD])
  compiled = info.nodes()
  protos = {i: capnp.read_node(data) for i, (_, data, _) in compiled.items()}
  nodes = {}
  for i, p in protos.items():
    which = p.which()
    name = p.displayName[p.displayNamePrefixLength:]
    nodes[i] = Node(which, i, name, p.displayName, None, annotations=annotations(p), params=tuple(x.name for x in p.parameters))
  for file_id, file_path, imports in info.files():
    nodes[file_id].path, nodes[file_id].imports = file_path, [(nodes[i], target) for i, target in imports]
  for i, p in protos.items():
    nodes[i].parent = nodes.get(p.scopeId)
    nodes[i].nested = [nodes[n.id] for n in p.nestedNodes]
  for i, p in protos.items():
    n, values = nodes[i], compiled[i][2]
    if n.kind == "struct":
      s = p.struct
      n.data_words, n.pointers, n.is_group = s.dataWordCount, s.pointerCount, s.isGroup
      n.discriminant_count, n.discriminant_offset = s.discriminantCount, s.discriminantOffset
      n.fields = [make_field(nodes, f, values.get(k)) for k, f in enumerate(s.fields)]
    elif n.kind == "enum":
      n.enumerants = [e.name for e in p.enum.enumerants]
      n.enumerant_annotations = [annotations(e) for e in p.enum.enumerants]
    elif n.kind == "const":
      n.type = make_type(nodes, p.const.type)
      n.value = value(n.type, p.const.value, values.get(0))
  return nodes[info.describe()[0]]


def annotations(proto):
  return {a.id: a.value.text for a in proto.annotations if a.value.which() == "text"}


def make_field(nodes, f, segment):
  out = Field(f.name, f.discriminantValue, annotations(f))
  if f.which() == "group":
    out.group = nodes[f.group.typeId]
  else:
    out.type, out.offset = make_type(nodes, f.slot.type), f.slot.offset
    if f.slot.hadExplicitDefault:
      out.default = value(out.type, f.slot.defaultValue, segment)
  return out


def value(t, v, segment):
  if t.is_blob:
    size = int.from_bytes(segment[:8], "little") >> 35
    return segment[8:8 + size - (t.kind == "Text")]
  return segment if t.is_pointer else getattr(v, v.which())


def make_type(nodes, t):
  which = t.which()
  if which == "list":
    return Type("List", elem=make_type(nodes, t.list.elementType))
  if which in ("enum", "struct"):  # an enum in a generic struct has type parameters too
    ref = getattr(t, which)
    node, args = nodes[ref.typeId], {}
    for scope in ref.brand.scopes:
      params = nodes[scope.scopeId].params
      if scope.which() == "inherit":
        args |= {p: Type("param", param=p) for p in params}
      else:
        args |= {p: make_type(nodes, b.type) for p, b in zip(params, scope.bind, strict=True) if b.which() == "type"}
    return Type(which, node, args=tuple((p, args[p]) for p in type_params(node) if p in args))
  if which == "anyPointer":
    if t.anyPointer.which() == "parameter":
      return Type("param", param=nodes[t.anyPointer.parameter.scopeId].params[t.anyPointer.parameter.parameterIndex])
    if t.anyPointer.unconstrained.which() != "anyKind":
      raise capnp.KjException(f"{t.anyPointer.unconstrained.which()} is not supported in C++")
    return Type("AnyPointer")
  return Type(KINDS[which])
