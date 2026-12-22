"""Gives the wheel its platform. Everything else is in pyproject.toml."""
import os

from setuptools import Distribution, setup
from setuptools.command.bdist_wheel import bdist_wheel


class WithLibrary(Distribution):
    """Tells setuptools that this package holds machine code, although Python did not compile it."""

    def has_ext_modules(self):
        return True


class PlatformWheel(bdist_wheel):
    """The library is for one kind of machine, but it does not depend on a version of Python, because
    ctypes loads it. So one wheel is right for every Python 3."""

    def get_tag(self):
        platform = os.environ.get("VECWELL_WHEEL_PLATFORM")
        if not platform:
            raise SystemExit("use tools/build_wheel.sh: it builds the library and knows the platform")
        return "py3", "none", platform


setup(distclass=WithLibrary, cmdclass={"bdist_wheel": PlatformWheel})
