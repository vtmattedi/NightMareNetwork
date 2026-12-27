#!/usr/bin/env python3
"""Builds and runs the host test of the ESP-NOW link (no device, no framework).

    python tests/host/espnow/run.py             # on Linux with g++ and mbedTLS
    python tests/host/espnow/run.py --docker    # anywhere with Docker

link_test.cpp runs the real client against the real gateway broker over a fake
radio, with AddressSanitizer and UBSan. QUIET=0 shows the library's log.
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SRC = ROOT / "src"

SOURCES = [
    "Gateway/Uplink/espNowUplink.cpp",
    "Gateway/EspNow/espBroker.cpp",
    "Gateway/EspNow/espDeviceManager.cpp",
    "Gateway/EspNow/Reassembly.cpp",
    "Gateway/Broker/Device.cpp",
    "Gateway/Broker/Message.cpp",
    "Gateway/Broker/Topic.cpp",
    "Core/TopicFilter.cpp", "Core/SubscriptionPlan.cpp",
    "Network/EspNow/NightMareEspNow/Auth.cpp",
    "Network/EspNow/NightMareEspNow/Frame.cpp",
    "Network/EspNow/NightMareEspNow/Seal.cpp",
    "Network/EspNow/NightMareEspNow/macAddress.cpp",
]

DOCKER_SETUP = ("apt-get update -qq && apt-get install -y -qq libmbedtls-dev python3 "
                ">/dev/null 2>&1 && python3 /repo/tests/host/espnow/run.py")


def run(cmd, **options):
    result = subprocess.run(cmd, **options)
    if result.returncode != 0:
        if result.stderr:
            sys.stderr.write(result.stderr.decode(errors="replace")[-6000:])
        sys.exit("command failed (%d): %s" % (result.returncode, " ".join(map(str, cmd))))


def main():
    if "--docker" in sys.argv:
        run(["docker", "run", "--rm", "-v", "%s:/repo:ro" % ROOT, "gcc:14", "bash", "-c", DOCKER_SETUP])
        return
    if not shutil.which("g++"):
        sys.exit("no g++ here: use --docker")
    build = pathlib.Path(tempfile.mkdtemp(prefix="nm_espnow_host_"))
    # -Wno-*: the sources are written for the device's compiler flags.
    flags = ["g++", "-std=gnu++17", "-Wall", "-O1", "-g",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             '-DNM_ESPNOW_PSK="host-test-network-key-32-bytes!!"',
             "-I" + str(HERE / "stubs"), "-I" + str(HERE.parent / "tcp" / "stubs"), "-I" + str(SRC)]
    binary = build / "link_test"
    run(flags + [str(HERE / "link_test.cpp")] + [str(SRC / name) for name in SOURCES] +
        ["-o", str(binary), "-lmbedcrypto"])
    sys.stdout.flush()
    run([str(binary)], stderr=subprocess.PIPE if os.environ.get("QUIET", "1") == "1" else None)
    shutil.rmtree(build, ignore_errors=True)


if __name__ == "__main__":
    main()
