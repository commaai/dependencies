#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null && pwd)"
cd "$DIR"

PYTHON="${PYTHON:-python3}"
CXX="${CXX:-c++}"
if command -v ccache >/dev/null; then
  CXX="ccache $CXX"
fi

# The extension uses more than the limited API for speed, so every Python version needs its own.
# The wheels we publish have all of them, an install from git only the one it's for.
PYTHONS=("$PYTHON")
if [ -n "${ALL_PYTHONS:-}" ]; then
  PYTHONS=()
  export UV_PYTHON_INSTALL_DIR="$DIR/build/python" UV_PYTHON_PREFERENCE=only-managed
  for v in 3.12 3.13 3.14 3.15; do
    p="/opt/python/cp${v/./}-cp${v/./}/bin/python3"  # manylinux
    if [ "$("$PYTHON" -c 'import sys; print("%d.%d" % sys.version_info[:2])')" = "$v" ]; then
      p="$PYTHON"  # has numpy for the tests
    elif [ ! -x "$p" ]; then
      uv python install --no-bin "$v"
      p="$(uv python find --no-project "$v")"
    fi
    PYTHONS+=("$p")
  done
fi

rm -rf build/ext fastcapnp/_core.*.so
mkdir -p build/ext

CXXFLAGS="-std=c++17 -O3 -fPIC -fvisibility=hidden -Wall -Wextra -Wno-missing-field-initializers -Wno-cast-function-type -Isrc ${CXXFLAGS:-}"
if [ "$(uname)" = "Darwin" ]; then
  export MACOSX_DEPLOYMENT_TARGET=11.0
  LDFLAGS="-bundle -undefined dynamic_lookup"
else
  CXXFLAGS="$CXXFLAGS -fno-plt"
  LDFLAGS="-shared -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,--gc-sections -Wl,-s"  # minimal distros have no libstdc++
fi

$CXX $CXXFLAGS -c src/compiler.cpp -o build/ext/compiler.o
for p in "${PYTHONS[@]}"; do
  read -r suffix include < <("$p" -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"), sysconfig.get_path("include"))')
  $CXX $CXXFLAGS "-I$include" -c src/core.cpp -o "build/ext/core$suffix.o"
  $CXX $LDFLAGS "build/ext/core$suffix.o" build/ext/compiler.o -o "fastcapnp/_core$suffix"
  "$p" -W error -m unittest discover -s tests
done

du -sh fastcapnp
