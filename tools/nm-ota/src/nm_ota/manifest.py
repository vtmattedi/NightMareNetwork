"""OTA manifest: binary layout, signing and strict parsing.

Layout and signing domain are specified in docs/architecture/ota.md ("Canonical encoding")
and implemented as the reference in tests/vectors/ota_vectors.py; the output here must be
byte-identical (tests/test_manifest.py checks it).
"""
import base64
import hashlib
import struct
from dataclasses import dataclass

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

from .errors import NmOtaError

FORMAT = 1
TARGET_APP = 0
FLAG_DIRTY = 1
SIGN_DOMAIN = b"NM-OTA-MANIFEST-V1\x00"
SIG_LEN = 64

# (field, min, max) lengths of the strings, in wire order
_STRINGS = (("chip", 1, 16), ("board", 1, 40), ("version", 1, 40), ("lib", 0, 40), ("key_id", 1, 16))


@dataclass
class Manifest:
    size: int
    sha256: bytes
    order: tuple
    chip: str
    board: str
    version: str
    lib: str
    key_id: str
    dirty: bool = False
    target: int = TARGET_APP
    sig: bytes = b""


def _string(name, value, lo, hi):
    if not all(0x20 <= ord(c) <= 0x7E for c in value):
        raise NmOtaError("manifest field %s must be printable ASCII: %r" % (name, value))
    if not lo <= len(value) <= hi:
        raise NmOtaError("manifest field %s must be %d..%d characters, got %d" % (name, lo, hi, len(value)))
    return bytes([len(value)]) + value.encode("ascii")


def encode_body(m):
    if len(m.sha256) != 32:
        raise NmOtaError("sha256 must be 32 bytes")
    out = bytes([FORMAT, m.target, FLAG_DIRTY if m.dirty else 0]) + struct.pack("<I", m.size) + m.sha256
    try:
        out += struct.pack("<HHHI", *m.order)
    except struct.error as e:
        raise NmOtaError("version order out of range %r: %s" % (tuple(m.order), e))
    for name, lo, hi in _STRINGS:
        out += _string(name, getattr(m, name), lo, hi)
    return out


def sign(m, seed):
    """Return the wire manifest body || sig, signed with the 32-byte Ed25519 `seed`."""
    body = encode_body(m)
    sig = Ed25519PrivateKey.from_private_bytes(seed).sign(SIGN_DOMAIN + body)
    return body + sig


def to_b64(wire):
    return base64.b64encode(wire).decode("ascii")


def public_key(seed):
    return Ed25519PrivateKey.from_private_bytes(seed).public_key().public_bytes(
        serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def parse(wire):
    """Strictly parse a wire manifest; returns (Manifest, body). Raises NmOtaError."""
    if len(wire) < 3 + 4 + 32 + 10 + 5 + SIG_LEN:
        raise NmOtaError("manifest too short")
    body, sig = wire[:-SIG_LEN], wire[-SIG_LEN:]
    if body[0] != FORMAT:
        raise NmOtaError("unknown manifest format %d" % body[0])
    target, flags = body[1], body[2]
    if flags & ~FLAG_DIRTY:
        raise NmOtaError("unknown manifest flag bits")
    size, = struct.unpack_from("<I", body, 3)
    sha = body[7:39]
    order = struct.unpack_from("<HHHI", body, 39)
    pos = 49
    values = {}
    for name, lo, hi in _STRINGS:
        if pos >= len(body):
            raise NmOtaError("manifest truncated")
        n = body[pos]
        raw = body[pos + 1:pos + 1 + n]
        if len(raw) != n or not lo <= n <= hi or not all(0x20 <= c <= 0x7E for c in raw):
            raise NmOtaError("bad manifest string %s" % name)
        values[name] = raw.decode("ascii")
        pos += 1 + n
    if pos != len(body):
        raise NmOtaError("trailing bytes in manifest")
    return Manifest(size=size, sha256=sha, order=order, dirty=bool(flags & FLAG_DIRTY), target=target,
                    sig=sig, **values), body


def verify(wire, public_key_bytes):
    """True if `wire` carries a valid signature by the given 32-byte public key."""
    body, sig = wire[:-SIG_LEN], wire[-SIG_LEN:]
    try:
        Ed25519PublicKey.from_public_bytes(public_key_bytes).verify(sig, SIGN_DOMAIN + body)
        return True
    except InvalidSignature:
        return False


def sha256(data):
    return hashlib.sha256(data).digest()
