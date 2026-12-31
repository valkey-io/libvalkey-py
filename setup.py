#!/usr/bin/env python3

try:
    from setuptools import Extension, setup
except ImportError:
    from distutils.core import setup, Extension

import glob
import importlib.util
import io
import sys
import sysconfig

IS_CPYTHON = sys.implementation.name == "cpython"
IS_FREE_THREADED = bool(sysconfig.get_config_var("Py_GIL_DISABLED"))

# Build against the stable ABI so a single wheel covers every supported CPython
# version. PyPy does not consume abi3 wheels, and free-threaded CPython does not
# support the stable ABI yet, so both keep building against their own ABI.
BUILD_ABI3 = IS_CPYTHON and not IS_FREE_THREADED


def version():
    spec = importlib.util.spec_from_file_location(
        "libvalkey.version", "libvalkey/version.py"
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.__version__


def get_sources():
    libvalkey_sources = (
        "alloc",
        "async",
        "conn",
        "dict",
        "dns",
        "net",
        "read",
        "sds",
        "sockcompat",
        "timer",
        "valkey",
    )
    return sorted(
        glob.glob("src/*.c")
        + ["vendor/libvalkey/src/%s.c" % src for src in libvalkey_sources]
    )


def get_linker_args():
    if "win32" in sys.platform or "darwin" in sys.platform:
        return []
    else:
        return ["-Wl,-Bsymbolic"]


def get_compiler_args():
    if "win32" in sys.platform:
        return []
    else:
        return ["-std=c99"]


def get_libraries():
    if "win32" in sys.platform:
        return ["ws2_32"]
    else:
        return []


ext = Extension(
    "libvalkey.libvalkey",
    sources=get_sources(),
    extra_compile_args=get_compiler_args(),
    extra_link_args=get_linker_args(),
    libraries=get_libraries(),
    define_macros=[("Py_LIMITED_API", "0x030B0000")] if BUILD_ABI3 else [],
    py_limited_api=BUILD_ABI3,
    include_dirs=[
        "vendor/libvalkey/include",
        "vendor/libvalkey/include/valkey",
        # We need to include the src directory because we are building libvalkey
        # from source and not using the pre-built library. Therefore, we need to
        # add the internal dependencies.
        "vendor/libvalkey/src",
    ],
)

setup(
    name="libvalkey",
    version=version(),
    description="Python wrapper for libvalkey",
    long_description=io.open("README.md", "rt", encoding="utf-8").read(),
    long_description_content_type="text/markdown",
    url="https://github.com/valkey-io/libvalkey-py",
    author="libvalkey-py authors",
    author_email="libvalkey-py@lists.valkey.io",
    keywords=["Valkey"],
    license="MIT",
    packages=["libvalkey"],
    package_data={"libvalkey": ["libvalkey.pyi", "py.typed"]},
    ext_modules=[ext],
    # Must be set here rather than in setup.cfg: the option cannot be spelled
    # conditionally there, and it makes setuptools reject free-threaded builds.
    options={"bdist_wheel": {"py_limited_api": "cp311"}} if BUILD_ABI3 else {},
    python_requires=">=3.11",
    project_urls={
        "Changes": "https://github.com/valkey-io/libvalkey-py/releases",
        "Issue tracker": "https://github.com/valkey-io/libvalkey-py/issues",
    },
    classifiers=[
        "Development Status :: 5 - Production/Stable",
        "Intended Audience :: Developers",
        "License :: OSI Approved :: MIT License",
        "Operating System :: MacOS",
        "Operating System :: POSIX",
        "Programming Language :: C",
        "Programming Language :: Python :: 3",
        "Programming Language :: Python :: 3 :: Only",
        "Programming Language :: Python :: 3.11",
        "Programming Language :: Python :: 3.12",
        "Programming Language :: Python :: 3.13",
        "Programming Language :: Python :: 3.14",
        "Programming Language :: Python :: 3.15",
        "Programming Language :: Python :: Free Threading :: 2 - Beta",
        "Programming Language :: Python :: Implementation :: CPython",
        "Programming Language :: Python :: Implementation :: PyPy",
        "Topic :: Software Development",
    ],
)
