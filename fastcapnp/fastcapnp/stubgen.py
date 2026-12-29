"""Generates Python type stubs from .capnp files, for type checkers and editors. Nothing uses them at run time.

The stub of a schema is a module in the output directory, which has to be a package. Import it instead of loading the schema when type checking.
"""
import argparse
import keyword
import os
import re
import sys

from ._schema import NO_DISCRIMINANT, load
from .lib.capnp import KjException

SCALARS = {"Void": "None", "Bool": "_t.bool_", "AnyPointer": "_t.Any_"}
METHODS = {"schema", "is_root", "total_size", "as_reader", "as_builder", "copy", "clear_write_flag", "from_dict", "to_bytes", "to_dict", "init", "which"}
PARAMETERS = {"self", "cls", "num_first_segment_words"}


def usable(name):
  return name.isidentifier() and not keyword.iskeyword(name)


def class_name(node):
  return node.name[0].upper() + node.name[1:] if node.is_group else node.name


def reachable(node):
  """Whether Python code can name it: an enum called None can't be"""
  return node.kind == "file" or (usable(class_name(node)) and reachable(node.parent))


def literal(names):
  return f"_Literal[{', '.join(map(repr, names))}]" if names else "_Never"


def stem(path):
  return os.path.basename(path).removesuffix(".capnp")


class Stub:
  def __init__(self, file, modules):
    self.file = file
    self.modules = modules  # path of a schema -> module of its stub
    self.imports = set()
    self.out = []

  def ref(self, node):
    """The class of a node, by module: nested classes and fields can have the names of others"""
    names = []
    while node.kind != "file":
      names.append(class_name(node))
      node = node.parent
    path = os.path.realpath(node.path)
    if path not in self.modules:
      raise KjException(f"{self.file.path} uses {names[-1]} from {node.path}. Generate a stub for that too, or say which module has it with --module")
    parent, _, module = self.modules[path].rpartition(".")
    alias = "_capnp_" + re.sub(r"\W", "_", self.modules[path])
    self.imports.add(f"from {parent or '.'} import {module} as {alias}")
    return ".".join([alias, *reversed(names)])

  def types(self, t):
    """What a field reads as, and what it accepts"""
    k = t.kind
    if k in SCALARS:
      return SCALARS[k], SCALARS[k]
    if "Int" in k:
      return "_t.int_", "_t.int_"
    if "Float" in k:
      return "_t.float_", "_t.float_"
    if k == "Text":
      return "_t.str_", "_t.Text"
    if k == "Data":
      return "_t.bytes_", "_t.Data"
    if k == "param" or (k == "enum" and not reachable(t.node)):
      return "_t.Any_", "_t.Any_"
    if k == "enum":
      r = self.ref(t.node)
      return r, f"{r} | {r}.Names | _t.int_"
    if k == "struct":
      return self.struct_types(t.node)
    read, write = self.types(t.elem)
    if t.elem.kind == "enum" and reachable(t.elem.node):
      write = f"{read}.Names"  # no numbers in lists
    return f"_t.List[{read}, {write}]", "_t.FloatListLike" if "Float" in t.elem.kind else f"_t.ListLike[{write}]"

  def struct_types(self, node):
    if not reachable(node):
      return "_t.Any_", "_t.Any_"
    r = self.ref(node)
    return r, f"{r} | dict[_t.str_, _t.Any_]"

  def enum(self, n, ind):
    self.out += [f"{ind}class {n.name}(_t.Enum):", f"{ind}  type Names = {literal(n.enumerants)}"]
    self.out += [f"{ind}  {e}: _ClassVar[{self.ref(n)}]" for e in n.enumerants if usable(e)]

  def struct(self, n, ind):
    self.out.append(f"{ind}class {class_name(n)}(_t.Struct):")
    ind += "  "
    for c in n.nested + [f.group for f in n.fields if f.group]:
      self.node(c, ind)

    fields = [(f, *(self.struct_types(f.group) if f.group else self.types(f.type))) for f in n.fields]
    self.out += [f"{ind}{f.name}: _t.Field[{read}, {write}]" for f, read, write in fields if usable(f.name) and f.name not in METHODS]

    kwargs = [f"{f.name}: {write} = ..." for f, _, write in fields if usable(f.name) and f.name not in PARAMETERS]
    args = ", ".join(["num_first_segment_words: _t.int_ | None = None"] + ["*"] * bool(kwargs) + kwargs)
    self.out += [f"{ind}def __init__(self, {args}) -> None: ...", f"{ind}@_classmethod", f"{ind}def new_message(cls, {args}) -> {self.ref(n)}: ..."]

    inits = [f for f in fields if f[0].group or f[0].type.kind in ("struct", "List", "Text", "Data", "param")]
    for f, read, _ in inits:
      size = "" if f.group or f.type.kind == "struct" else ", size: _t.int_ | None = None" if f.type.kind == "param" else ", size: _t.int_"
      self.out += [f"{ind}@_overload"] * (len(inits) > 1) + [f"{ind}def init(self, field: {literal([f.name])}{size}) -> {read}: ..."]
    union = [f.name for f in n.fields if f.discriminant != NO_DISCRIMINANT]
    if union:
      self.out.append(f"{ind}def which(self) -> {literal(union)}: ...")

  def node(self, n, ind=""):
    if not reachable(n):
      return
    if n.kind == "enum":
      self.enum(n, ind)
    elif n.kind == "struct":
      self.struct(n, ind)
    elif n.kind == "const":
      self.out.append(f"{ind}{n.name}: {self.types(n.type)[0]}")

  def text(self):
    for n in self.file.nested:
      self.node(n)
    return "\n".join(["# ruff: noqa", "# mypy: ignore-errors", f"# Generated by stubgen.py from {os.path.basename(self.file.path)}, do not edit",
                      "from builtins import classmethod as _classmethod",
                      "from typing import ClassVar as _ClassVar, Literal as _Literal, Never as _Never, overload as _overload", "",
                      "from fastcapnp import stub_types as _t", *sorted(self.imports), "", *self.out]) + "\n"


def main(argv=None):
  p = argparse.ArgumentParser(description=__doc__)
  p.add_argument("sources", nargs="+")
  p.add_argument("-I", "--import-path", action="append", default=[])
  p.add_argument("-o", "--output", required=True, help="output directory")
  p.add_argument("--module", action="append", default=[], metavar="FILE=MODULE", help="the stub of this imported schema already exists as a module")
  args = p.parse_args(argv)
  try:
    files = {}
    for s in args.sources:
      f = load(s, args.import_path)
      if not usable(stem(f.path)):
        raise KjException(f"{s}: its name can't be that of a Python module")
      if files.setdefault(stem(f.path), f).path != f.path:
        raise KjException(f"{s} and {files[stem(f.path)].path} would both be written to {stem(f.path)}.pyi")
    modules = {os.path.realpath(f.path): name for name, f in files.items()}
    for m in args.module:
      path, sep, module = m.rpartition("=")
      if not sep or not all(map(usable, module.split("."))):
        raise KjException(f"--module {m}: should be like dir/file.capnp=package.module")
      if not os.path.isfile(path):
        raise KjException(f"--module {m}: no such file")
      modules[os.path.realpath(path)] = module
    stubs = {name: Stub(f, modules).text() for name, f in files.items()}
    os.makedirs(args.output, exist_ok=True)
    for name, text in stubs.items():
      with open(os.path.join(args.output, name + ".pyi"), "w", encoding="utf8") as out:
        out.write(text)
  except KjException as e:
    sys.exit(f"error: {e}")


if __name__ == "__main__":
  main()
