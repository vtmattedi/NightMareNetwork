#!/usr/bin/env python3
"""Builds and runs the host-side unit tests of the OTA service (no device, no framework).

    python tests/host/run.py            # build and run
    python tests/host/run.py --keep     # keep the build directory (printed)

Needs a C++17 compiler and a C compiler. It looks, in order, at $CXX/$CC, g++/gcc,
clang++/clang, c++/cc, and finally `python -m ziglang` (pip install ziglang), which is
all that is needed on a bare Windows machine. It also checks that the vectors header
is the one tests/vectors/ota_vectors.py generates.
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
SRC = ROOT / "src"

CXX_SOURCES = ["OtaCodec", "OtaSha256", "OtaManifest", "OtaWindow", "OtaProbation", "OtaEngine"]
C_SOURCES = ["monocypher", "monocypher-ed25519"]


def find_compilers():
    if os.environ.get("CXX") and os.environ.get("CC"):
        return [os.environ["CC"]], [os.environ["CXX"]]
    for cc, cxx in (("gcc", "g++"), ("clang", "clang++"), ("cc", "c++")):
        if shutil.which(cc) and shutil.which(cxx):
            return [cc], [cxx]
    try:
        import ziglang  # noqa: F401
        return [sys.executable, "-m", "ziglang", "cc"], [sys.executable, "-m", "ziglang", "c++"]
    except ImportError:
        pass
    sys.exit("no C/C++ compiler found: install one or `pip install ziglang`")


def run(cmd, **kw):
    r = subprocess.run(cmd, **kw)
    if r.returncode != 0:
        sys.exit("command failed (%d): %s" % (r.returncode, " ".join(map(str, cmd))))


def main():
    run([sys.executable, str(ROOT / "tests" / "vectors" / "ota_vectors.py"), "--check"])
    cc, cxx = find_compilers()
    build = pathlib.Path(tempfile.mkdtemp(prefix="nm_ota_host_"))
    flags = ["-DNM_OTA_HOST_TEST=1", "-I" + str(SRC), "-Wall", "-Wextra", "-O1", "-g"]
    objs = []
    for name in C_SOURCES:
        obj = build / (name + ".o")
        run(cc + flags + ["-c", str(SRC / "Ota" / "vendor" / (name + ".c")), "-o", str(obj)])
        objs.append(str(obj))
    for name in CXX_SOURCES:
        obj = build / (name + ".o")
        run(cxx + flags + ["-std=c++17", "-c", str(SRC / "Ota" / (name + ".cpp")), "-o", str(obj)])
        objs.append(str(obj))
    # The serial console writer (lock + single write), tested for line atomicity.
    obj = build / "ConsoleOut.o"
    run(cxx + flags + ["-std=c++17", "-c", str(SRC / "Core" / "ConsoleOut.cpp"), "-o", str(obj)])
    objs.append(str(obj))
    exe = build / ("ota_host_test.exe" if os.name == "nt" else "ota_host_test")
    run(cxx + flags + ["-std=c++17", str(HERE / "ota_host_test.cpp")] + objs + ["-o", str(exe)])
    r = subprocess.run([str(exe)])
    if "--keep" in sys.argv:
        print("build directory:", build)
    else:
        shutil.rmtree(build, ignore_errors=True)
    sys.exit(r.returncode)


if __name__ == "__main__":
    main()
