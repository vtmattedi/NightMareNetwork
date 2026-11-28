import struct
import sys

sys.dont_write_bytecode = True   # importing tests/vectors must not leave __pycache__ in the library
import uuid
from pathlib import Path

import pytest

from fake_receiver import FakeReceiver
from minibroker import MiniBroker
from nm_ota import config, keys
from nm_ota.config import Profile, ProfileStore
from nm_ota.mqtt import Bus

REPO = Path(__file__).resolve().parents[3]          # the NightMareNetwork repository root


def fake_image(size=20000, chip_id=0):
    """An application image as far as the tool and the fake receiver look: 0xE9 magic, chip id at 12."""
    b = bytearray(((i * 7 + 3) & 0xFF) for i in range(size))
    b[0] = 0xE9
    struct.pack_into("<H", b, 12, chip_id)
    return bytes(b)


@pytest.fixture(scope="session")
def broker():
    b = MiniBroker().start()
    yield b
    b.stop()


@pytest.fixture
def home(tmp_path, monkeypatch):
    monkeypatch.setenv("NM_OTA_HOME", str(tmp_path / "cfg"))
    monkeypatch.delenv("NM_OTA_PASSWORD", raising=False)
    return tmp_path / "cfg"


@pytest.fixture
def signing(home):
    key_id, pub = keys.generate("nm-test")
    return key_id, pub


@pytest.fixture
def ns():
    return "t" + uuid.uuid4().hex[:8]


@pytest.fixture
def profile(broker, ns, home):
    p = Profile(name=ns, ns=ns, broker=broker.url)
    store = ProfileStore()
    store.profiles[ns] = p
    store.default = ns
    store.save()
    return p


@pytest.fixture
def receivers(profile, signing):
    """Factory for fake receivers in the test namespace; all are stopped at the end."""
    made = []

    def make(address="Esp32-nm-aabbcc01", label="kitchen", **kw):
        bus = Bus(profile).connect()
        kw.setdefault("trusted", {signing[0]: signing[1]})
        kw.setdefault("retry", 0.5)
        r = FakeReceiver(bus, address, label, **kw).start()
        made.append(r)
        return r

    yield make
    for r in made:
        r.stop()
        r.bus.close()


@pytest.fixture
def project(tmp_path):
    """A firmware project: git repo with platformio.ini, a tag and a built firmware.bin."""
    import subprocess
    d = tmp_path / "proj"
    (d / ".pio" / "build" / "esp32dev").mkdir(parents=True)
    (d / "platformio.ini").write_text("[env:esp32dev]\nboard = esp32dev\ncustom_nm_board = ESP32 DevKitC\n")
    (d / ".gitignore").write_text(".pio/\n")
    fw = d / ".pio" / "build" / "esp32dev" / "firmware.bin"
    fw.write_bytes(fake_image())

    def git(*a):
        subprocess.run(["git", "-C", str(d), "-c", "user.name=t", "-c", "user.email=t@t", *a], check=True,
                       capture_output=True)
    git("init", "-q")
    git("add", ".")
    git("commit", "-q", "-m", "one")
    git("tag", "v1.2.0")
    (d / "x.txt").write_text("x")
    git("add", ".")
    git("commit", "-q", "-m", "two")
    return d, fw, git
