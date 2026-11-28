#!/usr/bin/env python3
"""Reference implementation and known-answer vectors for the OTA stream
(src/Ota/*, docs/architecture/ota.md).

Run `python tests/vectors/ota_vectors.py --write` to regenerate tests/host/OtaVectors.h
(without --write it prints the header).
Run with `--check` to verify the committed header holds exactly these.

Everything here is pure Python with no dependency: SHA-256 and CRC come from the
standard library and Ed25519 is the RFC 8032 section 6 reference code. The seeds
below are public test values, not credentials. The same encoding is what a signing
tool (nm-ota) must produce; see "Manifest" in docs/architecture/ota.md.
"""
import hashlib
import pathlib
import struct
import sys
import zlib
import base64

# ---------------------------------------------------------------- Ed25519 (RFC 8032)
P = 2**255 - 19
Q = 2**252 + 27742317777372353535851937790883648493


def inv(x):
    return pow(x, P - 2, P)


D = -121665 * inv(121666) % P
SQRT_M1 = pow(2, (P - 1) // 4, P)


def add(a, b):
    A = (a[1] - a[0]) * (b[1] - b[0]) % P
    B = (a[1] + a[0]) * (b[1] + b[0]) % P
    C = 2 * a[3] * b[3] * D % P
    Dd = 2 * a[2] * b[2] % P
    E, F, G, H = B - A, Dd - C, Dd + C, B + A
    return (E * F % P, G * H % P, F * G % P, E * H % P)


def mul(s, pt):
    r = (0, 1, 1, 0)
    while s > 0:
        if s & 1:
            r = add(r, pt)
        pt = add(pt, pt)
        s >>= 1
    return r


def compress(pt):
    zi = inv(pt[2])
    x, y = pt[0] * zi % P, pt[1] * zi % P
    return int.to_bytes(y | ((x & 1) << 255), 32, "little")


def recover_x(y, sign):
    x2 = (y * y - 1) * inv(D * y * y + 1)
    x = pow(x2, (P + 3) // 8, P)
    if (x * x - x2) % P != 0:
        x = x * SQRT_M1 % P
    if (x & 1) != sign:
        x = P - x
    return x


GY = 4 * inv(5) % P
GX = recover_x(GY, 0)
G = (GX, GY, 1, GX * GY % P)


def expand(seed):
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def public_key(seed):
    a, _ = expand(seed)
    return compress(mul(a, G))


def h_modq(data):
    return int.from_bytes(hashlib.sha512(data).digest(), "little") % Q


def sign(seed, msg):
    a, prefix = expand(seed)
    A = compress(mul(a, G))
    r = h_modq(prefix + msg)
    R = compress(mul(r, G))
    s = (r + h_modq(R + A + msg) * a) % Q
    return R + int.to_bytes(s, 32, "little")


# RFC 8032 section 7.1, TEST 1 (empty message): guards the implementation above.
RFC1_SEED = bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
RFC1_PK = bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
RFC1_SIG = bytes.fromhex(
    "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
    "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b")
assert public_key(RFC1_SEED) == RFC1_PK
assert sign(RFC1_SEED, b"") == RFC1_SIG

# ---------------------------------------------------------------- test keys
TEST_SEED = b"NM-OTA-TEST-SEED-0123456789ABCDE"   # 32 bytes, test only
OTHER_SEED = b"NM-OTA-TEST-SEED-OTHERKEY0123456"  # 32 bytes, test only
assert len(TEST_SEED) == 32 and len(OTHER_SEED) == 32
TEST_PK = public_key(TEST_SEED)
OTHER_PK = public_key(OTHER_SEED)
SIGN_DOMAIN = b"NM-OTA-MANIFEST-V1\x00"

# ---------------------------------------------------------------- manifest
IMAGE_SIZE = 5000


def image(size=IMAGE_SIZE, chip_id=0, magic=0xE9):
    """A fake application image: pattern bytes, magic at 0, chip ID at offset 12."""
    b = bytearray(((i * 7 + 3) & 0xFF) for i in range(size))
    b[0] = magic
    b[12] = chip_id & 0xFF
    b[13] = chip_id >> 8
    return bytes(b)


def string(s):
    b = s.encode("ascii")
    assert len(b) <= 255
    return bytes([len(b)]) + b


def body(chip="esp32", board="ESP32 DevKitC", version="1.2.0+14.gabc1234", order=(1, 2, 0, 14),
         dirty=False, lib="v1.0.0-alpha.1-3-g1234567", size=IMAGE_SIZE, sha=None, key_id="nm-test",
         target=0):
    if sha is None:
        sha = hashlib.sha256(image(size)).digest()
    out = bytes([1, target, 1 if dirty else 0]) + struct.pack("<I", size) + sha
    out += struct.pack("<HHHI", *order)
    for s in (chip, board, version, lib, key_id):
        out += string(s)
    return out


def manifest(seed=TEST_SEED, **kw):
    b = body(**kw)
    return b + sign(seed, SIGN_DOMAIN + b), b


def b64(b):
    return base64.b64encode(b).decode()


def hx(b):
    return b.hex()


# ---------------------------------------------------------------- frame
FRAME_SID, FRAME_OFFSET, FRAME_DATA = 0x12345678, 0x00000100, b"hello"


def frame(sid, offset, data):
    return b"NO" + bytes([1]) + struct.pack("<III", sid, offset, zlib.crc32(data) & 0xFFFFFFFF) + data


def vectors():
    v = []

    def s(name, value):
        v.append(("string", name, value))

    s("RFC1_PK", hx(RFC1_PK))
    s("RFC1_SIG", hx(RFC1_SIG))
    s("TEST_PK", hx(TEST_PK))
    s("OTHER_PK", hx(OTHER_PK))
    s("SHA256_EMPTY", hx(hashlib.sha256(b"").digest()))
    s("SHA256_ABC", hx(hashlib.sha256(b"abc").digest()))
    s("SHA256_448", hx(hashlib.sha256(b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").digest()))
    s("SHA256_MILLION_A", hx(hashlib.sha256(b"a" * 1000000).digest()))
    v.append(("u32", "CRC32_123456789", zlib.crc32(b"123456789") & 0xFFFFFFFF))
    v.append(("u32", "FRAME_SID", FRAME_SID))
    v.append(("u32", "FRAME_OFFSET", FRAME_OFFSET))
    s("FRAME_HEX", hx(frame(FRAME_SID, FRAME_OFFSET, FRAME_DATA)))
    v.append(("u32", "IMAGE_SIZE", IMAGE_SIZE))
    s("IMAGE_SHA256", hx(hashlib.sha256(image()).digest()))

    good, good_body = manifest()
    s("MANIFEST_GOOD_BODY", hx(good_body))
    s("MANIFEST_GOOD_SIGNED_MESSAGE", hx(SIGN_DOMAIN + good_body))
    s("MANIFEST_GOOD_SIG", hx(good[-64:]))
    s("MANIFEST_GOOD", b64(good))
    variants = {
        "MANIFEST_WRONG_CHIP": dict(chip="esp32s3"),
        "MANIFEST_WRONG_BOARD": dict(board="Other Board"),
        "MANIFEST_OLDER": dict(version="0.9.0+1.gaaaaaaa", order=(0, 9, 0, 1)),
        "MANIFEST_NEWER": dict(version="1.3.0+0.gbbbbbbb", order=(1, 3, 0, 0)),
        "MANIFEST_DIRTY": dict(dirty=True, version="1.2.0+15.gabc1234.dirty", order=(1, 2, 0, 15)),
        "MANIFEST_TOO_BIG": dict(size=40000000, sha=hashlib.sha256(b"x").digest()),
        "MANIFEST_BAD_TARGET": dict(target=1),
        "MANIFEST_BAD_HASH": dict(sha=hashlib.sha256(b"not the image").digest()),
        "MANIFEST_UNKNOWN_KEY": dict(key_id="nm-gone"),
    }
    for name, kw in variants.items():
        s(name, b64(manifest(**kw)[0]))
    s("MANIFEST_OTHER_KEY", b64(manifest(seed=OTHER_SEED, key_id="nm-other")[0]))
    # Same image bytes but a header that names another chip (ESP32-S3 is 9): the hash matches.
    s("IMAGE_S3_SHA256", hx(hashlib.sha256(image(chip_id=9)).digest()))
    s("MANIFEST_IMAGE_S3", b64(manifest(sha=hashlib.sha256(image(chip_id=9)).digest())[0]))
    return v


def render():
    out = ["// Generated by tests/vectors/ota_vectors.py -- do not edit; run it with --check.",
           "#pragma once", "#include <stdint.h>", ""]
    for kind, name, value in vectors():
        if kind == "string":
            out.append('constexpr const char *%s = "%s";' % (name, value))
        else:
            out.append("constexpr uint32_t %s = 0x%08XU;" % (name, value))
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    text = render()
    header = pathlib.Path(__file__).parent.parent / "host" / "OtaVectors.h"
    if "--check" in sys.argv:
        have = header.read_text().replace("\r\n", "\n") if header.exists() else ""
        if have == text:
            print("OK")
            sys.exit(0)
        print("OtaVectors.h is out of date; regenerate it with:\n  python tests/vectors/ota_vectors.py --write")
        sys.exit(1)
    if "--write" in sys.argv:
        with open(header, "w", newline="\n") as f:
            f.write(text)
        print("wrote", header)
    else:
        sys.stdout.write(text)
