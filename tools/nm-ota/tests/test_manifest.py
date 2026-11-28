"""The encoder must produce byte-identical output to the reference vectors (tests/vectors/ota_vectors.py)."""
import hashlib
import importlib.util
import re

import pytest

from conftest import REPO
from nm_ota import manifest as mf
from nm_ota import nmfw
from nm_ota.errors import NmOtaError

VECTORS = REPO / "tests" / "vectors" / "ota_vectors.py"
HEADER = REPO / "tests" / "host" / "OtaVectors.h"


@pytest.fixture(scope="module")
def ref():
    if not VECTORS.is_file():
        pytest.skip("reference vectors not available (tool used outside the library repository)")
    spec = importlib.util.spec_from_file_location("ota_vectors", VECTORS)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def to_manifest(ref, **kw):
    """Same defaults as ref.body(), expressed as a nm_ota Manifest."""
    d = dict(chip="esp32", board="ESP32 DevKitC", version="1.2.0+14.gabc1234", order=(1, 2, 0, 14), dirty=False,
             lib="v1.0.0-alpha.1-3-g1234567", size=ref.IMAGE_SIZE, sha=None, key_id="nm-test", target=0)
    d.update(kw)
    sha = d.pop("sha") or hashlib.sha256(ref.image(d["size"])).digest()
    return mf.Manifest(sha256=sha, **d)


VARIANTS = [
    {},
    dict(chip="esp32s3"),
    dict(board="Other Board"),
    dict(version="0.9.0+1.gaaaaaaa", order=(0, 9, 0, 1)),
    dict(dirty=True, version="1.2.0+15.gabc1234.dirty", order=(1, 2, 0, 15)),
    dict(size=40000000, sha=hashlib.sha256(b"x").digest()),
    dict(target=1),
    dict(key_id="nm-gone"),
    dict(lib=""),
]


@pytest.mark.parametrize("kw", VARIANTS)
def test_body_and_signature_identical_to_reference(ref, kw):
    ref_wire, ref_body = ref.manifest(**kw)
    m = to_manifest(ref, **kw)
    assert mf.encode_body(m) == ref_body
    assert mf.sign(m, ref.TEST_SEED) == ref_wire


def test_other_key_identical_to_reference(ref):
    wire, _ = ref.manifest(seed=ref.OTHER_SEED, key_id="nm-other")
    assert mf.sign(to_manifest(ref, key_id="nm-other"), ref.OTHER_SEED) == wire


def test_public_key_and_domain(ref):
    assert mf.public_key(ref.TEST_SEED) == ref.TEST_PK
    assert mf.SIGN_DOMAIN == ref.SIGN_DOMAIN


def test_matches_committed_header(ref):
    """The C++ host tests use OtaVectors.h; the tool must produce the same MANIFEST_GOOD."""
    text = HEADER.read_text()
    good = re.search(r'MANIFEST_GOOD = "([^"]+)"', text).group(1)
    assert mf.to_b64(mf.sign(to_manifest(ref), ref.TEST_SEED)) == good
    s3 = re.search(r'MANIFEST_IMAGE_S3 = "([^"]+)"', text).group(1)
    m = to_manifest(ref, sha=hashlib.sha256(ref.image(chip_id=9)).digest())
    assert mf.to_b64(mf.sign(m, ref.TEST_SEED)) == s3


def test_parse_roundtrip_and_verify(ref):
    m = to_manifest(ref)
    wire = mf.sign(m, ref.TEST_SEED)
    parsed, body = mf.parse(wire)
    assert parsed.version == m.version and parsed.order == m.order and parsed.size == m.size
    assert parsed.sha256 == m.sha256 and parsed.key_id == "nm-test" and not parsed.dirty
    assert mf.verify(wire, ref.TEST_PK)
    assert not mf.verify(wire, ref.OTHER_PK)
    assert not mf.verify(wire[:-1] + bytes([wire[-1] ^ 1]), ref.TEST_PK)


def test_parse_is_strict(ref):
    wire = mf.sign(to_manifest(ref), ref.TEST_SEED)
    bad_format = bytes([2]) + wire[1:]
    bad_flag = wire[:2] + bytes([2]) + wire[3:]
    for bad in (bad_format, bad_flag, wire[:60], wire[:-65] + b"\x00" + wire[-64:]):
        with pytest.raises(NmOtaError):
            mf.parse(bad)


def test_encoder_rejects_bad_strings():
    base = dict(size=1, sha256=b"\x00" * 32, order=(1, 0, 0, 0), chip="esp32", board="b", version="1.0.0+0.gabc",
                lib="", key_id="k")
    for field, value in (("chip", ""), ("chip", "x" * 17), ("board", "café"), ("version", "v" * 41),
                         ("key_id", "k" * 17)):
        with pytest.raises(NmOtaError):
            mf.encode_body(mf.Manifest(**{**base, field: value}))
    with pytest.raises(NmOtaError):
        mf.encode_body(mf.Manifest(**{**base, "order": (70000, 0, 0, 0)}))


def test_longest_manifest_fits_start_command():
    # 49 fixed bytes + 5 strings (157 at their maximum) + 64 signature = 270 bytes, 360 base64 characters;
    # docs/architecture/ota.md said 254/340 before this was measured. START still fits in 512.
    m = mf.Manifest(size=1, sha256=b"\x00" * 32, order=(1, 0, 0, 0), chip="c" * 16, board="b" * 40,
                    version="v" * 40, lib="l" * 40, key_id="k" * 16)
    wire = mf.sign(m, b"\x01" * 32)
    assert len(wire) == 270 and len(mf.to_b64(wire)) == 360
    assert len("OTA START 4294967295 %s %s downgrade,dirty" % ("s" * 40, mf.to_b64(wire))) <= 512


def test_nmfw_roundtrip_and_damage(ref):
    binary = ref.image()
    m = to_manifest(ref)
    wire = mf.sign(m, ref.TEST_SEED)
    data = nmfw.dump(wire, binary)
    m2, wire2, binary2 = nmfw.load(data)
    assert wire2 == wire and binary2 == binary and m2.size == len(binary)
    with pytest.raises(NmOtaError):
        nmfw.load(data[:-1])
    with pytest.raises(NmOtaError):
        nmfw.load(data[:-1] + bytes([data[-1] ^ 1]))
    with pytest.raises(NmOtaError):
        nmfw.load(b"XXXX" + data[4:])
