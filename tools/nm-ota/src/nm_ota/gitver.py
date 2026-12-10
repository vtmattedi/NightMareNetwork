"""Version stamp from `git describe --tags --long --dirty` (docs/architecture/ota.md "Versions")."""
import hashlib
import json
import re
import subprocess
from pathlib import Path

from .errors import NmOtaError

_DESCRIBE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)(?:[-.+][0-9A-Za-z.+-]*?)?-(\d+)-g([0-9a-f]+?)(-dirty)?$")
_VERSION = re.compile(r"^(\d+)\.(\d+)\.(\d+)\+(\d+)\.g([0-9a-f]+)(\.dirty(?:\.([0-9a-f]{6}))?)?$")


def _git(cwd, *args):
    try:
        r = subprocess.run(["git", "-C", str(cwd), *args], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError) as e:
        raise NmOtaError("cannot run git: %s" % e)
    if r.returncode != 0:
        raise NmOtaError("git %s failed in %s: %s" % (" ".join(args), cwd, r.stderr.strip()))
    return r.stdout.strip()


def stamp(major, minor, patch, commits, short, dirty, edits=""):
    suffix = ""
    if dirty:
        suffix = ".dirty." + edits if edits else ".dirty"
    version = "%d.%d.%d+%d.g%s%s" % (major, minor, patch, commits, short, suffix)
    return version, (major, minor, patch, commits), dirty


def _git_bytes(cwd, *args):
    try:
        r = subprocess.run(["git", "-C", str(cwd), *args], capture_output=True, timeout=30)
    except (OSError, subprocess.SubprocessError) as e:
        raise NmOtaError("cannot run git: %s" % e)
    if r.returncode != 0:
        raise NmOtaError("git %s failed in %s" % (" ".join(args), cwd))
    return r.stdout


def edits_fingerprint(project_dir):
    """Six hex digits naming the uncommitted edits (changed and new files); "" for a clean tree.

    Two bench builds of one commit then carry different versions, so a sender can tell which one
    the board is running.
    """
    diff = _git_bytes(project_dir, "diff", "HEAD", "--binary", "--no-ext-diff")
    untracked = _git_bytes(project_dir, "ls-files", "--others", "--exclude-standard", "-z")
    if not diff and not untracked:
        return ""
    h = hashlib.sha256(diff)
    for name in sorted(n for n in untracked.split(b"\0") if n):
        h.update(b"\0" + name + b"\0")
        try:
            h.update((Path(project_dir) / name.decode("utf-8", "surrogateescape")).read_bytes())
        except OSError:
            pass
    return h.hexdigest()[:6]


def describe_project(project_dir):
    """Returns (version string, order tuple, dirty) for the firmware project's git repository."""
    out = _git(project_dir, "describe", "--tags", "--long", "--dirty", "--always")
    # `--dirty` ignores new files; they are compiled in all the same.
    edits = edits_fingerprint(project_dir)
    m = _DESCRIBE.match(out)
    if m:
        major, minor, patch, commits, short, dirty = m.groups()
        return stamp(int(major), int(minor), int(patch), int(commits), short, bool(dirty or edits), edits)
    # no usable tag: 0.1.0+<commits>.g<hash>; --always printed "<hash>[-dirty]"
    dirty = out.endswith("-dirty")
    short = out[:-len("-dirty")] if dirty else out
    if not re.fullmatch(r"[0-9a-f]{4,40}", short):
        raise NmOtaError("cannot read a version from `git describe` output %r" % out)
    commits = int(_git(project_dir, "rev-list", "--count", "HEAD"))
    return stamp(0, 1, 0, commits, short, bool(dirty or edits), edits)


def parse_version(text):
    """Parse an explicit --version "X.Y.Z+N.gHASH[.dirty[.EDITS]]"."""
    m = _VERSION.match(text)
    if not m:
        raise NmOtaError("version must look like 1.2.0+14.gabc1234 (optionally .dirty), got %r" % text)
    major, minor, patch, commits, short, dirty, edits = m.groups()
    return stamp(int(major), int(minor), int(patch), int(commits), short, bool(dirty), edits or "")


def describe_lib(project_dir, lib_dir=None):
    """git describe of the NightMareNetwork the project uses; "" when it cannot be found."""
    candidates = []
    if lib_dir:
        candidates.append(Path(lib_dir))
    else:
        p = Path(project_dir)
        candidates += [p / "include" / "nightmarenetwork", p / "lib" / "nightmarenetwork",
                       p / "lib" / "NightMareNetwork"]
        libdeps = p / ".pio" / "libdeps"
        if libdeps.is_dir():
            candidates += sorted(libdeps.glob("*/NightMareNetwork*"))
    for c in candidates:
        if not c.is_dir():
            continue
        if (c / ".git").exists():        # without it git would describe the project around it
            try:
                return _git(c, "describe", "--tags", "--always", "--dirty")[:40]
            except NmOtaError:
                pass
        lj = c / "library.json"          # a PlatformIO copy has no .git: fall back to its version
        if lj.is_file():
            try:
                return "v" + json.loads(lj.read_text(encoding="utf-8"))["version"][:39]
            except (ValueError, KeyError, OSError):
                pass
    return ""
