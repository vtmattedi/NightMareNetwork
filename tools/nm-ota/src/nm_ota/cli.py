"""nm-ota command line."""
import argparse
import getpass
import json
import sys
from pathlib import Path

from . import __version__, config, devices, keys, nmfw, pack as packer, sender, serial_link, serial_sender
from . import manifest as mf
from .errors import NmOtaError
from .mqtt import Bus


def eprint(*a):
    print(*a, file=sys.stderr)


# ---------------------------------------------------------------------------- connection
def open_bus(args):
    profile = config.ProfileStore().select(ns=getattr(args, "ns", None), name=getattr(args, "profile", None))
    bus = Bus(profile, config.get_password(profile))
    eprint("connecting to %s as %s (namespace %s)" % (profile.broker, bus.client_id, profile.ns or "-"))
    return bus.connect()


def with_serial(args, fn):
    """Run fn(link) on the serial console named by --serial."""
    eprint("opening %s at %d baud" % (args.serial, args.baud))
    link = serial_link.SerialLink(args.serial, args.baud)
    try:
        rc = fn(link)
        return rc if isinstance(rc, int) else 0
    finally:
        link.close()


def with_device(args, fn):
    bus = open_bus(args)
    try:
        dev = devices.resolve(bus, args.device)
        rc = fn(bus, dev)
        return rc if isinstance(rc, int) else 0
    finally:
        bus.close()


# ---------------------------------------------------------------------------- commands
def cmd_keygen(args):
    key_id, pub = keys.generate(args.key_id, args.force)
    print("created signing key %s (private key stays in %s, never printed)" % (key_id, config.keys_dir()))
    print("public key: %s" % pub.hex())
    print("add to the firmware's trusted keys (NM_OTA_TRUSTED_KEYS, docs/architecture/ota.md):")
    print("  " + keys.trusted_entry(key_id, pub))
    return 0


def cmd_keys(args):
    ids = keys.list_keys()
    if not ids:
        print("no signing keys; run `nm-ota keygen`")
    for k in ids:
        print(keys.trusted_entry(k, mf.public_key(keys.load_seed(k))))
    return 0


def _pack_from_args(args, log=eprint):
    return packer.pack(args.firmware, project_dir=args.project_dir, env=args.env, chip=args.chip,
                       board=args.board, key_id=args.key_id, lib=args.lib, lib_dir=args.lib_dir,
                       version=args.set_version, log=log)


def _describe(m):
    return "%s  chip %s  board %r  size %d  sha256 %s%s  key %s  lib %s" % (
        m.version, m.chip, m.board, m.size, m.sha256.hex()[:16] + "...", "  DIRTY" if m.dirty else "",
        m.key_id, m.lib or "-")


def cmd_pack(args):
    m, wire, binary = _pack_from_args(args)
    out = args.output or str(Path(args.firmware).with_suffix(".nmfw"))
    packer.write(out, wire, binary)
    print("wrote %s" % out)
    print(_describe(m))
    return 0


def cmd_login(args):
    store = config.ProfileStore()
    ns = "" if args.ns == "-" else args.ns
    name = config.profile_name(ns)
    old = store.profiles.get(name)
    broker = args.broker or (old.broker if old else None)
    if not broker:
        raise NmOtaError("--broker is required for a new profile (for example mqtts://mqtt.example.com:8883)")
    profile = config.Profile(
        name=name, ns=ns, broker=broker,
        username=args.username if args.username is not None else (old.username if old else ""),
        ca=args.ca if args.ca is not None else (old.ca if old else ""),
        client_id_prefix=args.client_id_prefix or (old.client_id_prefix if old else "nm-ota"),
        topic_root=args.topic_root or (old.topic_root if old else "nm"))
    if profile.ca and not Path(profile.ca).is_file():
        raise NmOtaError("CA file not found: %s" % profile.ca)
    if profile.username:
        if args.password_stdin:
            password = sys.stdin.readline().rstrip("\r\n")
        elif args.keep_password and old:
            password = None
        else:
            password = getpass.getpass("Password for %s: " % profile.username)
        if password is not None:
            config.set_password(profile, password)
    store.profiles[name] = profile
    if args.default or not store.default or store.default not in store.profiles:
        store.default = name
    store.save()
    print("profile %s saved%s (%s)" % (name, " as default" if store.default == name else "", store.path))
    if not args.no_check:
        try:
            Bus(profile, config.get_password(profile)).connect(timeout=8).close()
            print("broker login OK")
        except NmOtaError as e:
            eprint("warning: %s" % e)
            return 1
    return 0


def cmd_logout(args):
    store = config.ProfileStore()
    profile = store.select(ns=args.ns, name=args.profile)
    config.delete_password(profile)
    del store.profiles[profile.name]
    if store.default == profile.name:
        store.default = next(iter(store.profiles), "")
    store.save()
    print("profile %s removed" % profile.name)
    return 0


def cmd_profiles(args):
    store = config.ProfileStore()
    for p in store.profiles.values():
        print("%s%-12s ns=%-10s %s  user=%s" % ("*" if p.name == store.default else " ", p.name, p.ns or "-",
                                                  p.broker, p.username or "-"))
    if not store.profiles:
        print("no profiles; run `nm-ota login --ns <ns> --broker <url>`")
    return 0


def _table(rows, header):
    widths = [max(len(str(r[i])) for r in [header] + rows) for i in range(len(header))]
    for r in [header] + rows:
        print("  ".join(str(c).ljust(w) for c, w in zip(r, widths)).rstrip())


def cmd_list(args):
    bus = open_bus(args)
    try:
        devs = devices.discover(bus)
    finally:
        bus.close()
    rows = []
    for d in sorted(devs.values(), key=lambda d: (d.label or d.address).lower()):
        if not (d.status or d.info):
            continue
        avail = d.ota.get("available") if d.ota else None
        rows.append((d.address, d.label if d.label != d.address else "", {True: "online", False: "offline",
                     None: "?"}[d.online], d.chip or "-", d.board or "-", d.version or "-",
                     {True: "yes", False: "no", None: "-"}[avail]))
    _table(rows, ("ADDRESS", "LABEL", "ONLINE", "CHIP", "BOARD", "VERSION", "OTA"))
    return 0


def cmd_info(args):
    def run(bus, dev):
        if not dev.info:
            raise NmOtaError("%s has published no /info" % dev.address)
        print(json.dumps(dev.info, indent=2))
    return with_device(args, run)


def cmd_status(args):
    if args.serial:
        return with_serial(args, serial_sender.status)

    def run(bus, dev):
        print("address  %s\nlabel    %s\nonline   %s\nvia      %s" % (
            dev.address, dev.label or "-", dev.online, json.dumps(dev.status.get("via")) if dev.status.get("via")
            else "-"))
        print("ota      available=%s chip=%s board=%s" % (dev.ota.get("available"), dev.chip or "-", dev.board or "-"))
        if dev.state:
            print("session  %s" % json.dumps(dev.state))
    return with_device(args, run)


def cmd_flash(args):
    if args.serial and args.file is None:        # `flash --serial COM3 fw.bin`: the one name is the file
        args.file, args.device = args.device, None
    if not args.file or not (args.serial or args.device):
        raise NmOtaError("flash needs a firmware file and a device address or label (or --serial PORT)")
    if args.file.lower().endswith(".nmfw"):
        m, wire, binary = nmfw.load(Path(args.file).read_bytes())
    else:
        args.firmware = args.file
        m, wire, binary = _pack_from_args(args)
    eprint("image: " + _describe(m))
    if args.bench:
        # A bench push replaces whatever runs, committed or not, newer or not. Same key as a release.
        args.allow_dirty = args.allow_downgrade = True
        args.sender = args.sender or sender.default_sender().replace("nm-ota", "bench", 1)

    if args.serial:
        at = sender.parse_at(args.at) if args.at else None
        return with_serial(args, lambda link: serial_sender.flash(
            link, wire, binary, sender_label=sender.check_sender(args.sender or sender.default_sender()),
            allow_downgrade=args.allow_downgrade, allow_dirty=args.allow_dirty, stage=args.stage, at=at,
            idle_timeout=args.idle_timeout))

    def run(bus, dev):
        at = sender.parse_at(args.at) if args.at else None
        sender.flash(bus, dev, wire, binary, sender=sender.check_sender(args.sender or sender.default_sender()),
                     allow_downgrade=args.allow_downgrade, allow_dirty=args.allow_dirty, stage=args.stage, at=at,
                     idle_timeout=args.idle_timeout)
    return with_device(args, run)


def cmd_commit(args):
    at = sender.parse_at(args.at) if args.at else None
    if args.serial:
        return with_serial(args, lambda link: serial_sender.commit(link, at))
    return with_device(args, lambda bus, dev: sender.commit(bus, dev.address, at))


def cmd_cancel(args):
    if args.serial:
        return with_serial(args, serial_sender.cancel)
    return with_device(args, lambda bus, dev: sender.cancel(bus, dev.address))


def cmd_confirm(args):
    if args.serial:
        return with_serial(args, lambda link: serial_sender.simple(link, "OTA CONFIRM"))
    return with_device(args, lambda bus, dev: sender.simple(bus, dev.address, "OTA CONFIRM"))


def cmd_rollback(args):
    if args.serial:
        return with_serial(args, lambda link: serial_sender.simple(link, "OTA ROLLBACK"))
    return with_device(args, lambda bus, dev: sender.simple(bus, dev.address, "OTA ROLLBACK"))


def cmd_watch(args):
    if args.serial:
        return with_serial(args, lambda link: serial_sender.watch(link, args.timeout))
    return with_device(args, lambda bus, dev: sender.watch(bus, dev.address, args.timeout))


# ---------------------------------------------------------------------------- parser
SERIAL_COMMANDS = ("status", "flash", "commit", "cancel", "confirm", "rollback", "watch")


def build_parser():
    ap = argparse.ArgumentParser(prog="nm-ota", description="Pack, sign and flash NightMare firmware over MQTT.")
    ap.add_argument("--version", action="version", version="nm-ota " + __version__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def add(name, fn, help, net=False, device=False):
        p = sub.add_parser(name, help=help, description=help)
        p.set_defaults(fn=fn)
        if net:
            p.add_argument("--ns", help="namespace (selects the login profile; '-' = legacy, no namespace)")
            p.add_argument("--profile", help="profile name (default: the default profile)")
        if device:
            p.add_argument("device", nargs="?" if name in SERIAL_COMMANDS else None,
                           help="device address or label" + (" (not used with --serial)"
                                                             if name in SERIAL_COMMANDS else ""))
        if name in SERIAL_COMMANDS:
            p.add_argument("--serial", metavar="PORT", help="use the board's serial console (COM22, /dev/ttyUSB0) "
                           "instead of MQTT; needs no broker login")
            p.add_argument("--baud", type=int, default=115200, help="serial baud rate (default 115200)")
        return p

    p = add("keygen", cmd_keygen, "create an Ed25519 signing key in the user config dir")
    p.add_argument("--key-id", help="keyId, 1..16 characters (default nm-<year>)")
    p.add_argument("--force", action="store_true", help="overwrite an existing key")
    add("keys", cmd_keys, "list signing keys as NM_OTA_TRUSTED_KEYS entries")

    def pack_opts(p):
        p.add_argument("--project-dir", help="firmware project (default: found from the .pio path or cwd)")
        p.add_argument("--env", help="PlatformIO environment (default: from the .pio path)")
        p.add_argument("--chip", help="override the chip read from the image header")
        p.add_argument("--board", help="label for the image, not checked (default: custom_nm_board in platformio.ini, else the chip); a board on firmware before 2026-12-08 needs its exact /info ota.board model here")
        p.add_argument("--key-id", help="signing key (default: the only one)")
        p.add_argument("--lib", help="NightMareNetwork version string (default: detected)")
        p.add_argument("--lib-dir", help="NightMareNetwork checkout to `git describe`")
        p.add_argument("--set-version", metavar="X.Y.Z+N.gHASH", help="use this version instead of git describe")

    p = add("pack", cmd_pack, "sign firmware.bin into a .nmfw")
    p.add_argument("firmware")
    p.add_argument("-o", "--output")
    pack_opts(p)

    p = add("login", cmd_login, "store a broker profile for a namespace (password goes to the OS keyring)")
    p.add_argument("--ns", required=True, help="namespace; '-' for the legacy empty namespace")
    p.add_argument("--broker", help="mqtt://host[:1883] or mqtts://host[:8883]")
    p.add_argument("--username")
    p.add_argument("--ca", help="path of the NM Root CA (PEM)")
    p.add_argument("--client-id-prefix")
    p.add_argument("--topic-root", help="topic root (default nm)")
    p.add_argument("--password-stdin", action="store_true", help="read the password from stdin")
    p.add_argument("--keep-password", action="store_true", help="keep the stored password")
    p.add_argument("--default", action="store_true", help="make this the default profile")
    p.add_argument("--no-check", action="store_true", help="do not test the broker login")

    p = add("logout", cmd_logout, "remove a profile and its keyring password", net=True)
    add("profiles", cmd_profiles, "list profiles")
    add("list", cmd_list, "list the namespace's devices", net=True)
    add("info", cmd_info, "print a device's /info", net=True, device=True)
    add("status", cmd_status, "print a device's status and OTA session", net=True, device=True)

    p = add("flash", cmd_flash, "send an image and activate it", net=True, device=True)
    p.add_argument("file", nargs="?", help=".nmfw, or firmware.bin (packed on the fly)")
    p.add_argument("--stage", action="store_true", help="stop when the image is received; commit later")
    p.add_argument("--at", help="schedule the commit: epoch, +10m, or 2026-12-01T03:00 (local)")
    p.add_argument("--allow-downgrade", action="store_true")
    p.add_argument("--allow-dirty", action="store_true")
    p.add_argument("--bench", action="store_true",
                   help="bench push: allow a dirty or older image and send as bench@<host>")
    p.add_argument("--sender", help="sender label (default nm-ota@<host>)")
    p.add_argument("--idle-timeout", type=float, default=120.0, help="give up after this many seconds of silence")
    pack_opts(p)

    p = add("commit", cmd_commit, "activate a received image", net=True, device=True)
    p.add_argument("--at", help="schedule: epoch, +10m, or 2026-12-01T03:00 (local)")
    add("cancel", cmd_cancel, "cancel the open session or scheduled commit", net=True, device=True)
    add("confirm", cmd_confirm, "accept the image on probation now", net=True, device=True)
    add("rollback", cmd_rollback, "leave probation and boot the previous image", net=True, device=True)
    p = add("watch", cmd_watch, "follow probation until confirmed or rolled back", net=True, device=True)
    p.add_argument("--timeout", type=float, default=2400.0)
    return ap


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        if hasattr(args, "serial") and not args.serial and getattr(args, "device", "-") is None and args.cmd != "flash":
            raise NmOtaError("%s needs a device address or label, or --serial PORT" % args.cmd)
        return args.fn(args) or 0
    except NmOtaError as e:
        eprint("error: %s" % e)
        return e.exit_code
    except KeyboardInterrupt:
        eprint("interrupted")
        return 130


def entry():
    sys.exit(main())
