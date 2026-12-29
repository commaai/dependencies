#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null && pwd)"
cd "$ROOT_DIR"

if [[ $# -gt 0 ]]; then
  echo "usage: MANYLINUX=1 ./build.sh" >&2
  exit 2
fi

USE_MANYLINUX="${MANYLINUX:-0}"

if [[ -z "${BUILD_SH_IN_MANYLINUX:-}" ]] && ! command -v uv >/dev/null 2>&1; then
  ./setup.sh
fi

if [[ "$USE_MANYLINUX" == "1" && -z "${BUILD_SH_IN_MANYLINUX:-}" ]]; then
  UV_BIN="$(command -v uv)"
  docker run --rm \
    -e BUILD_SH_IN_MANYLINUX=1 \
    -e BUILD_SH_REUSE_MANYLINUX_ARTIFACTS="${BUILD_SH_REUSE_MANYLINUX_ARTIFACTS:-}" \
    -e BUILD_SH_HOST_UID="$(id -u)" \
    -e BUILD_SH_HOST_GID="$(id -g)" \
    -e HOME=/tmp \
    -e UV_CACHE_DIR=/work/.uv-cache \
    -e CCACHE_DIR=/work/.ccache \
    -e UV_PYTHON=/opt/python/cp312-cp312/bin/python3 \
    -v "$ROOT_DIR:/work" \
    -v "$UV_BIN:/usr/local/bin/uv:ro" \
    -w /work \
    "quay.io/pypa/manylinux_2_28_$(uname -m)" \
    bash build.sh
  exit 0
fi

if [[ -n "${BUILD_SH_IN_MANYLINUX:-}" ]]; then
  export PATH="/opt/python/cp312-cp312/bin:$PATH"

  # cached *-src repos may be owned by the host runner user; tell git to trust them
  git config --global --add safe.directory '*'

  ./setup.sh

  if [[ -z "${BUILD_SH_REUSE_MANYLINUX_ARTIFACTS:-}" ]]; then
    for toml in */pyproject.toml; do
      pkg="${toml%/pyproject.toml}"
      module="${pkg//-/_}"
      rm -rf "$pkg/$module/install" "$pkg/$module/toolchain" "$pkg/$module/bin"
    done
  fi

  # Install all manylinux system deps upfront — individual build.sh scripts
  # run in parallel via uv, so concurrent dnf calls would race on the cache.
  if command -v dnf &>/dev/null; then
    dnf install -y -q \
      libX11-devel libXcursor-devel libXrandr-devel libXinerama-devel libXi-devel \
      mesa-libGL-devel mesa-libEGL-devel \
      wayland-devel wayland-protocols-devel libxkbcommon-devel
  fi
fi

export CMAKE_C_COMPILER_LAUNCHER=ccache
export CMAKE_CXX_COMPILER_LAUNCHER=ccache
# Build with the oldest Python we support: 3.15 names stable ABI extensions so that older ones can't load them.
export UV_PYTHON="${UV_PYTHON:-3.12}"
export ALL_PYTHONS=1  # for packages with Python extensions, see fastcapnp/build.sh
export CCACHE_DIR="${CCACHE_DIR:-$ROOT_DIR/.ccache}"

restore_build_versions() {
  python3 build_versions.py restore */pyproject.toml
}

trap restore_build_versions EXIT

echo "Building workspace packages into dist"
START_SECS=$SECONDS

mkdir -p dist/
rm -rf dist/*

# PyPI files are immutable, so each build gets a fresh .postN version. The
# committed pyproject.toml files keep the clean upstream version; the suffix
# only exists while the wheels are built.
POST_N="${DEPENDENCIES_POST_VERSION_N:-$(git rev-list --count HEAD)}"
echo "Applying .post$POST_N package versions for this build"
python3 build_versions.py apply "$POST_N" */pyproject.toml
uv build --all-packages --wheel --out-dir dist --no-create-gitignore
restore_build_versions

if [[ -n "${BUILD_SH_IN_MANYLINUX:-}" ]]; then
  VENV_DIR="$ROOT_DIR/.venv-manylinux"
else
  VENV_DIR="$ROOT_DIR/.venv"
fi

echo
echo "Running smoketests"

# the oldest and newest Python we support
for v in 3.12 3.15; do
  uv venv --clear --quiet --python "$v" "$VENV_DIR"
  uv pip install --python "$VENV_DIR/bin/python" --quiet "cffi>=1.17.1" numpy >/dev/null
  uv pip install --python "$VENV_DIR/bin/python" --reinstall --no-deps --quiet dist/*.whl >/dev/null

  for toml in */pyproject.toml; do
    module="$(basename "$(dirname "$toml")" | tr '-' '_')"
    "$VENV_DIR/bin/python" -c "import $module; $module.smoketest()" >/dev/null
  done
  echo "Python $v: OK"
done

du -hs dist/* | sort -hr

echo
echo "Done in $((SECONDS - START_SECS))s"

# Hand workspace ownership back to the host runner so actions/cache can
# tar everything we just produced (manylinux runs as root).
if [[ -n "${BUILD_SH_IN_MANYLINUX:-}" && -n "${BUILD_SH_HOST_UID:-}" ]]; then
  chown -R "$BUILD_SH_HOST_UID:${BUILD_SH_HOST_GID:-0}" "$ROOT_DIR"
fi
