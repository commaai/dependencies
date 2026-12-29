# fastcapnp

A small and fast [Cap'n Proto](https://capnproto.org) for C++ and Python: a schema compiler, a C++ runtime and a CPython extension.
It covers what comma's projects need. The API has the names of `capnproto`'s C++ library and of `pycapnp`, and messages are compatible with both.

```python
import fastcapnp as capnp

log = capnp.load("log.capnp", imports=["include"])
with log.Event.from_bytes(log.Event.new_message(logMonoTime=5).to_bytes()) as event:
  print(event.logMonoTime)
```

For C++, generate code with `fastcapnpc -I include -o gen log.capnp` (or `python3 -m fastcapnp.capnpc`), add `fastcapnp.INCLUDE_DIR` to the include
path, and compile `fastcapnp.SOURCES` into your project. There is no prebuilt library, so that the runtime gets your flags.
All output goes to one directory, or with `--src-prefix` keeps that of the schemas. `import "/capnp/c++.capnp"` always works.

`capnp.load` reads the schema and all that it imports, and compiles each struct when it's first used, so there is nothing to generate for Python.
An error in a struct is raised at that time, too. To test schemas, use `capnp.load(..., check=True)`, which compiles everything at once.

## Type stubs

`python3 -m fastcapnp.stubgen -I include -o pkg log.capnp` writes `pkg/log.pyi`, so that type checkers and editors know all structs, fields, enums and
what can be assigned to them. It takes a fraction of a second, so run it before the type checker rather than committing the output. Then:

```python
if TYPE_CHECKING:
  from pkg import log
else:
  log = capnp.load("log.capnp", imports=["include"])
```

Imported schemas need a stub as well. List them in the same command, or use `--module car.capnp=other.package.car` if another package has it.
Not everything is reported: readers and builders have the same type, enum fields pass as the numbers that they are in C++, and fields of a type parameter's
type can be anything.

## Supported

- Schemas: everything but interfaces, `List(AnyPointer)` and named type parameters. C++ has no struct or list constants, no `AnyStruct` and `AnyList`, and can only
  read `AnyPointer` fields.
- C++17: generated readers and builders, `FlatArrayMessageReader`, `MallocMessageBuilder`, `messageToFlatArray`, `writeMessage`, orphans that refer to
  external data, `kj::str`, and read-only reflection (`toDynamic`, `Schema::from`). No RPC, packed encoding, streams, dynamic builders or other orphans.
- Python: `load`, `new_message`, `from_bytes`, `read_multiple_bytes`, `to_bytes`, `to_dict`, `from_dict`, readers, builders, `schema`, pickling. No RPC,
  files or packed encoding. Lists of floats also take numpy arrays.
- 64 bit little endian. CPython with the GIL.

## Limits

- Messages can come from anyone: all pointers are checked against their segment, and errors are a `kj::Exception` or `fastcapnp.KjException`.
- Reading is limited to 8M words and 64 levels of nesting per message by default, like upstream. In C++ the nesting limit can't be more than 254.
- Getters of union members in C++ don't check `which()`, like upstream's in optimized builds.
- C++ builders lay out messages differently from upstream. The content is the same, the bytes are not. The Python ones give the same bytes.

## Development

`./build.sh` builds the extension and runs the tests, with `ALL_PYTHONS=1` for every supported Python version. In `src/`, `compiler.cpp` is the schema compiler,
`wire.h` reads and writes messages and `core.cpp` makes Python objects of them. `fastcapnp/capnpc.py` generates C++ from the same compiler's output.

- `UPSTREAM=<dir> python3 tests/test_diff.py` compares with `pycapnp`, installed with `uv pip install --target <dir> pycapnp==2.3.0`.
  `tests/test_schema.py` compares with upstream's compiler if `comma-deps-capnproto` is installed.
- `TEST_CXXFLAGS="-g -fsanitize=address,undefined" python3 -m unittest tests/test_cpp.py` runs the C++ tests with sanitizers.
- `tests/fuzz_compiler.cpp` compiles damaged schemas in different orders. Build it with sanitizers:
  `c++ -std=c++17 -g -O1 -fsanitize=address,undefined -Isrc tests/fuzz_compiler.cpp src/compiler.cpp`.
