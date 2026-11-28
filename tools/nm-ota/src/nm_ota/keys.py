"""Ed25519 signing keys in the user config dir (never in a repository, never printed)."""
import os
import time

from . import manifest as mf
from .config import keys_dir
from .errors import NmOtaError

_BAD_CHARS = set('",{}')


def _path(key_id):
    return keys_dir() / (key_id + ".key")


def valid_key_id(key_id):
    return 1 <= len(key_id) <= 16 and all(0x21 <= ord(c) <= 0x7E and c not in _BAD_CHARS for c in key_id) \
        and "/" not in key_id and "\\" not in key_id


def generate(key_id=None, force=False):
    key_id = key_id or "nm-%d" % time.gmtime().tm_year
    if not valid_key_id(key_id):
        raise NmOtaError("keyId must be 1..16 visible ASCII characters without quotes, commas, braces or slashes")
    path = _path(key_id)
    if path.exists() and not force:
        raise NmOtaError("key %s already exists (%s); pick another --key-id or pass --force" % (key_id, path))
    seed = os.urandom(32)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(path), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(seed.hex() + "\n")
    return key_id, mf.public_key(seed)


def load_seed(key_id):
    path = _path(key_id)
    if not path.is_file():
        raise NmOtaError("no signing key %s in %s; run `nm-ota keygen`" % (key_id, keys_dir()))
    try:
        seed = bytes.fromhex(path.read_text().strip())
    except ValueError:
        seed = b""
    if len(seed) != 32:
        raise NmOtaError("%s is not a 32-byte hex seed" % path)
    return seed


def list_keys():
    d = keys_dir()
    return sorted(p.stem for p in d.glob("*.key")) if d.is_dir() else []


def choose(key_id=None):
    if key_id:
        return key_id
    ids = list_keys()
    if len(ids) == 1:
        return ids[0]
    if not ids:
        raise NmOtaError("no signing key; run `nm-ota keygen`")
    raise NmOtaError("several signing keys (%s); choose one with --key-id" % ", ".join(ids))


def trusted_entry(key_id, pub):
    return '{"%s", "%s"},' % (key_id, pub.hex())
