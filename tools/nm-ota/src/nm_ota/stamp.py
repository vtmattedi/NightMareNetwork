"""The version a build carries: a generated header the firmware compiles in, and its JSON twin that
`pack` reads, so the board and the manifest report one string by construction.

Standard library only: PlatformIO imports this from the library copy, without nm-ota installed.
"""
import json
from pathlib import Path

from . import gitver

DIR = "nm_version"          # under PlatformIO's $BUILD_DIR
HEADER = "nm_version.h"
RECORD = "nm_version.json"


def _write_if_changed(path, text):
    """A rewrite with the same text would still make the build recompile its dependents."""
    if path.is_file() and path.read_text(encoding="utf-8") == text:
        return
    path.write_text(text, encoding="utf-8", newline="\n")


def write(project_dir, build_dir):
    """Writes both files under <build_dir>/nm_version; returns (that directory, the version)."""
    version, _, dirty = gitver.describe_project(project_dir)
    lib = gitver.describe_lib(project_dir)
    out = Path(build_dir) / DIR
    out.mkdir(parents=True, exist_ok=True)
    _write_if_changed(out / HEADER, (
        "// Generated at build time from `git describe`. Not tracked.\n"
        "#pragma once\n"
        "#undef NM_FIRMWARE_VERSION\n"
        '#define NM_FIRMWARE_VERSION "%s"\n'
        "#define NM_FIRMWARE_DIRTY %d\n"
        "#define NM_LIB_VERSION %s\n") % (version, 1 if dirty else 0, json.dumps(lib)))
    _write_if_changed(out / RECORD, json.dumps({"version": version, "lib": lib}) + "\n")
    return out, version


def read(firmware_dir):
    """The version the build next to a firmware.bin was stamped with, or None."""
    try:
        record = json.loads((Path(firmware_dir) / DIR / RECORD).read_text(encoding="utf-8"))
        return record["version"]
    except (OSError, ValueError, KeyError, TypeError):
        return None
