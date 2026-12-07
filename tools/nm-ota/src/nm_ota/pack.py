"""Build a signed .nmfw from a firmware.bin and its git project."""
import configparser
from pathlib import Path

from . import gitver, image, keys
from . import manifest as mf
from . import nmfw
from .errors import NmOtaError

BOARD_KEY = "custom_nm_board"   # platformio.ini option naming the hardware profile's assembly model


def find_project(firmware, project_dir=None):
    """(project_dir, pio_env or None). Default: the platformio.ini above .pio/build/<env>/firmware.bin."""
    if project_dir:
        return Path(project_dir).resolve(), None
    fw = Path(firmware).resolve()
    parts = fw.parts
    if ".pio" in parts:
        i = parts.index(".pio")
        env = parts[i + 2] if len(parts) > i + 2 and parts[i + 1] == "build" else None
        return Path(*parts[:i]), env
    for d in fw.parents:
        if (d / "platformio.ini").is_file():
            return d, None
    return Path.cwd(), None


def project_setting(project_dir, key, env=None):
    """Read `key` from platformio.ini: [env:<env>], else [env], else the only env that sets it."""
    ini = Path(project_dir) / "platformio.ini"
    if not ini.is_file():
        return None
    cp = configparser.ConfigParser(interpolation=None, strict=False, inline_comment_prefixes=None)
    try:
        cp.read(ini, encoding="utf-8")
    except configparser.Error as e:
        raise NmOtaError("cannot read %s: %s" % (ini, e))

    def get(section):
        if cp.has_section(section) and cp.has_option(section, key):
            v = cp.get(section, key).strip().splitlines()
            v = v[0].strip() if v else ""
            if v.startswith("${"):
                raise NmOtaError("%s: %s in [%s] uses an interpolation; write the value out" % (ini, key, section))
            return v or None
        return None

    if env and get("env:" + env):
        return get("env:" + env)
    if get("env"):
        return get("env")
    found = {get(s) for s in cp.sections() if s.startswith("env:") and get(s)}
    if len(found) == 1:
        return found.pop()
    if len(found) > 1:
        raise NmOtaError("%s sets %s differently in several environments; pass --env or --board" % (ini, key))
    return None


def pack(firmware, project_dir=None, env=None, chip=None, board=None, key_id=None, lib=None, lib_dir=None,
         version=None, log=lambda s: None):
    """Returns (Manifest, wire, binary)."""
    fw = Path(firmware)
    if not fw.is_file():
        raise NmOtaError("firmware file not found: %s" % fw)
    binary = fw.read_bytes()
    project, path_env = find_project(fw, project_dir)
    env = env or path_env

    header_chip = image.chip_of(binary)
    if chip and chip != header_chip:
        log("warning: --chip %s differs from the image header (%s); the board checks the header" % (chip, header_chip))
    chip = chip or header_chip

    board = board or project_setting(project, BOARD_KEY, env)
    if not board:
        # A board with no hardware profile (a fresh NightMare base) reports its model as "unknown", and
        # that is what such a board accepts. A project that has a profile says so once, next to it.
        board = "unknown"
        log("warning: no hardware model: pass --board or set `%s = <assembly model>` in %s; packing for "
            "boards that report \"unknown\" (no hardware profile)" % (BOARD_KEY, project / "platformio.ini"))

    if version:
        ver, order, dirty = gitver.parse_version(version)
    else:
        ver, order, dirty = gitver.describe_project(project)
    lib = lib if lib is not None else gitver.describe_lib(project, lib_dir)
    if not lib:
        log("warning: the NightMareNetwork version was not found; manifest lib is empty (use --lib or --lib-dir)")

    key_id = keys.choose(key_id)
    m = mf.Manifest(size=len(binary), sha256=mf.sha256(binary), order=order, chip=chip, board=board,
                    version=ver, lib=lib[:40], key_id=key_id, dirty=dirty)
    wire = mf.sign(m, keys.load_seed(key_id))
    return m, wire, binary


def write(path, wire, binary):
    Path(path).write_bytes(nmfw.dump(wire, binary))
