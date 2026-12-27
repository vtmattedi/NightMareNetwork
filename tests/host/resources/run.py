#!/usr/bin/env python3
"""Builds and runs the send-result and HELP test on this PC.

    python tests/host/resources/run.py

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
SOURCES = ["ResourcesManager", "NetResources", "DocumentPayload", "StateStore", "RuntimeState",
           "SystemState", "Time", "TopicNamespace", "TopicFilter", "CommandHelp", "SubscriptionPlan",
           "Types/ColourType", "Types/TimeType"]


def arduinojson():
    if os.environ.get("ARDUINOJSON"):
        return os.environ["ARDUINOJSON"]
    for header in (ROOT / "tests").glob("pio_smoke_*/.pio/libdeps/*/ArduinoJson/src/ArduinoJson.h"):
        return str(header.parent)
    sys.exit("ArduinoJson not found: set ARDUINOJSON to the folder that has ArduinoJson.h")


with tempfile.TemporaryDirectory() as build:
    exe = os.path.join(build, "resources_test")
    subprocess.run(["g++", "-std=gnu++17", "-Wall", "-O1", "-g", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-DARDUINOJSON_ENABLE_STD_STRING=1",
                    '-DNM_NAMESPACE=""', '-DNM_TOPIC_ROOT="nm"',
                    "-I" + str(HERE / "stubs"), "-I" + str(SRC),
                    "-idirafter", str(HERE.parent / "espnow" / "stubs"), "-isystem", arduinojson(),
                    str(HERE / "resources_test.cpp")]
                   + [str(SRC / "Core" / (name + ".cpp")) for name in SOURCES] + ["-o", exe], check=True)
    sys.exit(subprocess.run([exe]).returncode)
