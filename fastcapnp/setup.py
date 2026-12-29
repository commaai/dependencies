import glob
import os
import platform
import re
import shutil
import subprocess
import sys

from setuptools import Distribution, setup
from setuptools.command.bdist_wheel import bdist_wheel
from setuptools.command.build_py import build_py

PKG_DIR = os.path.dirname(os.path.abspath(__file__))


class BuildFastcapnp(build_py):
  """Run build.sh to compile and test the extension before collecting package data."""

  def run(self):
    subprocess.check_call(["bash", "build.sh"], cwd=PKG_DIR, env=dict(os.environ, PYTHON=sys.executable))
    shutil.rmtree(os.path.join(self.build_lib, "fastcapnp"), ignore_errors=True)  # may have files that no longer exist
    super().run()


class BinaryDistribution(Distribution):
  """The extension is built by build.sh, not setuptools: still a platform wheel, installed to platlib."""

  def has_ext_modules(self):
    return True


class PlatformWheel(bdist_wheel):
  """One wheel for all Python versions that build.sh made an extension for."""

  def get_tag(self):
    if platform.system() == "Linux":
      # manylinux images set AUDITWHEEL_PLAT (e.g. manylinux_2_28_x86_64);
      # PyPI rejects bare linux_* tags, so use it when building in one.
      plat = os.environ.get("AUDITWHEEL_PLAT", f"linux_{platform.machine()}")
    else:
      plat = "macosx_11_0_arm64"
    versions = sorted(re.search(r"cpython-(\d+)", f)[1] for f in glob.glob(os.path.join(PKG_DIR, "fastcapnp", "_core.*.so")))
    python = ".".join(f"cp{v}" for v in versions)
    return python, python, plat


setup(distclass=BinaryDistribution, cmdclass={"build_py": BuildFastcapnp, "bdist_wheel": PlatformWheel})
