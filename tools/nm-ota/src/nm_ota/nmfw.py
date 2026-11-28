"""The .nmfw container: a signed manifest and the application binary in one file.

    "NMFW"            4 bytes magic
    u8                container version, 1
    u16 LE            manifest length (the wire manifest, body || sig)
    manifest bytes    exactly what OTA START carries (before base64)
    binary            the application image, manifest.size bytes

The container is only a convenience for the PC; the board never sees it.
"""
import struct

from . import manifest as mf
from .errors import NmOtaError

MAGIC = b"NMFW"
VERSION = 1


def dump(wire, binary):
    return MAGIC + bytes([VERSION]) + struct.pack("<H", len(wire)) + wire + binary


def load(data):
    """Returns (Manifest, wire, binary); checks sizes and the image hash, not the signature."""
    if data[:4] != MAGIC:
        raise NmOtaError("not an .nmfw file (bad magic)")
    if len(data) < 7 or data[4] != VERSION:
        raise NmOtaError("unsupported .nmfw container version")
    n, = struct.unpack_from("<H", data, 5)
    wire = data[7:7 + n]
    binary = data[7 + n:]
    m, _ = mf.parse(wire)
    if len(binary) != m.size:
        raise NmOtaError(".nmfw is damaged: manifest says %d bytes, file holds %d" % (m.size, len(binary)))
    if mf.sha256(binary) != m.sha256:
        raise NmOtaError(".nmfw is damaged: image does not match the manifest SHA-256")
    return m, wire, binary
