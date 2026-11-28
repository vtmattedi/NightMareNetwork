"""Per-user configuration: profiles, signing keys. Lives outside every repository."""
import json
import os
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

from .errors import NmOtaError

KEYRING_SERVICE = "nm-ota"


def config_dir():
    override = os.environ.get("NM_OTA_HOME")
    if override:
        return Path(override)
    if sys.platform == "win32":
        base = os.environ.get("APPDATA") or str(Path.home() / "AppData" / "Roaming")
        return Path(base) / "nm-ota"
    base = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(base) / "nm-ota"


def keys_dir():
    return config_dir() / "keys"


@dataclass
class Profile:
    name: str                     # "turing", or "legacy" for the empty namespace
    ns: str                       # namespace id, "" = legacy (no topic prefix)
    broker: str                   # mqtt://host[:1883] or mqtts://host[:8883]
    username: str = ""
    ca: str = ""                  # path of the NM Root CA (PEM)
    client_id_prefix: str = "nm-ota"
    topic_root: str = "nm"


class ProfileStore:
    def __init__(self, path=None):
        self.path = Path(path) if path else config_dir() / "profiles.json"
        self.default = ""
        self.profiles = {}
        if self.path.is_file():
            try:
                data = json.loads(self.path.read_text(encoding="utf-8"))
                self.default = data.get("default", "")
                self.profiles = {k: Profile(**v) for k, v in data.get("profiles", {}).items()}
            except (ValueError, TypeError) as e:
                raise NmOtaError("cannot read %s: %s" % (self.path, e))

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        data = {"default": self.default, "profiles": {k: asdict(v) for k, v in self.profiles.items()}}
        self.path.write_text(json.dumps(data, indent=2), encoding="utf-8")

    def select(self, ns=None, name=None):
        """The profile named by --profile, else by --ns ("-" = legacy), else the default."""
        if name:
            if name not in self.profiles:
                raise NmOtaError("no profile %r; known: %s" % (name, ", ".join(self.profiles) or "none"))
            return self.profiles[name]
        if ns is not None:
            ns = "" if ns == "-" else ns
            for p in self.profiles.values():
                if p.ns == ns:
                    return p
            raise NmOtaError("no profile for namespace %r; run `nm-ota login --ns %s`" % (ns, ns or "-"))
        if self.default in self.profiles:
            return self.profiles[self.default]
        if len(self.profiles) == 1:
            return next(iter(self.profiles.values()))
        raise NmOtaError("no default profile; run `nm-ota login --ns <ns>` or pass --ns")


def profile_name(ns):
    return ns or "legacy"


def _account(profile):
    return "%s:%s" % (profile.name, profile.username)


def get_password(profile):
    """Environment variable NM_OTA_PASSWORD first (CI), then the OS keyring."""
    env = os.environ.get("NM_OTA_PASSWORD")
    if env is not None:
        return env
    if not profile.username:
        return ""
    try:
        import keyring
        return keyring.get_password(KEYRING_SERVICE, _account(profile)) or ""
    except Exception as e:  # keyring has many backends and error types
        raise NmOtaError("cannot read the password from the OS keyring: %s (set NM_OTA_PASSWORD instead)" % e)


def set_password(profile, password):
    try:
        import keyring
        keyring.set_password(KEYRING_SERVICE, _account(profile), password)
    except Exception as e:
        raise NmOtaError("cannot store the password in the OS keyring: %s" % e)


def delete_password(profile):
    try:
        import keyring
        keyring.delete_password(KEYRING_SERVICE, _account(profile))
    except Exception:
        pass
