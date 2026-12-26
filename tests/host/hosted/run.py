#!/usr/bin/env python3
"""Builds and runs the hosted-node test on this PC.

    python tests/host/hosted/run.py

Needs g++ and ArduinoJson 7: $ARDUINOJSON (the folder with ArduinoJson.h), or a copy that
PlatformIO has downloaded for the smoke projects.
"""
import os
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent.parent
SRC = ROOT / "src"


def arduinojson():
    if os.environ.get("ARDUINOJSON"):
        return os.environ["ARDUINOJSON"]
    for header in (ROOT / "tests").glob("pio_smoke_*/.pio/libdeps/*/ArduinoJson/src/ArduinoJson.h"):
        return str(header.parent)
    sys.exit("ArduinoJson not found: set ARDUINOJSON to the folder that has ArduinoJson.h")


with tempfile.TemporaryDirectory() as build:
    exe = os.path.join(build, "hosted_test")
    subprocess.run(["g++", "-std=gnu++17", "-Wall", "-O1", "-g", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-DNM_ENABLE_GATEWAY=1", "-DNM_ENABLE_HOSTED_NODES=1",
                    '-DNM_ESPNOW_PSK="host-test-network-key-32-bytes!!"', "-DARDUINOJSON_ENABLE_STD_STRING=1",
                    "-I" + str(HERE.parent / "espnow" / "stubs"), "-I" + str(HERE.parent / "tcp" / "stubs"),
                    "-I" + str(SRC), "-isystem", arduinojson(), str(HERE / "hosted_test.cpp"),
                    str(SRC / "Gateway" / "HostedNodes.cpp"), str(SRC / "Core" / "Types" / "ColourType.cpp"),
                    str(SRC / "Core" / "Types" / "TimeType.cpp"), "-o", exe], check=True)
    sys.exit(subprocess.run([exe]).returncode)
