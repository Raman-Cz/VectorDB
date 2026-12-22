"""Gives the wheel its platform. Everything else is in pyproject.toml."""
import os

from setuptools import setup
from setuptools.command.bdist_wheel import bdist_wheel


class PlatformWheel(bdist_wheel):
    """The package holds a library for one kind of machine, but it does not depend on a version of
    Python: ctypes loads it. So one wheel is right for every Python 3."""

    def finalize_options(self):
        super().finalize_options()
        self.root_is_pure = False

    def get_tag(self):
        platform = os.environ.get("VECWELL_WHEEL_PLATFORM")
        if not platform:
            raise SystemExit("use tools/build_wheel.sh: it builds the library and knows the platform")
        return "py3", "none", platform


setup(cmdclass={"bdist_wheel": PlatformWheel})
