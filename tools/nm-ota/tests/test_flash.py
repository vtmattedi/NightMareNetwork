"""End to end: the real CLI against the in-process broker and the fake receiver."""
import io
import re
import threading
import time

import pytest

from conftest import REPO, fake_image
from nm_ota import cli, config, devices, nmfw, sender
from nm_ota import manifest as mf
from nm_ota import pack as packer
from nm_ota.errors import NmOtaError
from nm_ota.mqtt import Bus


def wait_for(cond, timeout=10.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.05)
    return False


@pytest.fixture
def firmware(project, signing):
    d, fw, git = project
    return fw


def run(argv, capsys):
    code = cli.main(argv)
    cap = capsys.readouterr()
    return code, cap.out, cap.err


def test_list_and_resolve_by_label(profile, receivers, capsys):
    receivers("Esp32-nm-aabbcc01", "kitchen")
    receivers("Esp32-nm-aabbcc02", "garage", board="Other Board")
    code, out, _ = run(["list"], capsys)
    assert code == 0
    assert "Esp32-nm-aabbcc01" in out and "kitchen" in out and "garage" in out
    assert "ESP32 DevKitC" in out and "1.0.0+3.g9f00aa1" in out and "online" in out and "yes" in out
    code, out, _ = run(["info", "KITCHEN"], capsys)       # labels are case-insensitive
    assert code == 0 and '"slotSize": 1900544' in out
    code, out, _ = run(["status", "Esp32-nm-aabbcc02"], capsys)
    assert code == 0 and "Other Board" in out
    code, _, err = run(["info", "nobody"], capsys)
    assert code == 1 and "no device" in err


def test_flash_end_to_end(profile, receivers, firmware, capsys):
    r = receivers()
    code, out, err = run(["flash", "kitchen", str(firmware)], capsys)
    assert code == 0, err
    assert r.state == "probation"
    expected = firmware.read_bytes()
    assert bytes(r.buf) == expected
    assert r.pending.startswith("1.2.0+1.g")          # on probation: pending until confirmed
    assert "probation" in out
    assert r.frames_ok == -(-len(expected) // r.chunk)
    # confirm, then watch sees the resting state
    assert run(["confirm", "kitchen"], capsys)[0] == 0
    assert r.state == "confirmed"
    assert run(["watch", "kitchen"], capsys)[0] == 0


def test_flash_nmfw_by_address_with_stage_then_commit(profile, receivers, firmware, capsys, tmp_path):
    r = receivers()
    nm = tmp_path / "fw.nmfw"
    assert run(["pack", str(firmware), "-o", str(nm)], capsys)[0] == 0
    code, out, err = run(["flash", r.addr, str(nm), "--stage"], capsys)
    assert code == 0, err
    assert r.state == "received" and "staged" in out
    code, out, err = run(["commit", "kitchen"], capsys)
    assert code == 0, err
    assert wait_for(lambda: r.state == "probation")


def test_scheduled_commit(profile, receivers, firmware, capsys):
    r = receivers()
    at = int(time.time()) + 2
    code, out, err = run(["flash", "kitchen", str(firmware), "--at", str(at)], capsys)
    assert code == 0, err
    assert "scheduled" in out and r.state == "received" and r.commit_at == at
    assert wait_for(lambda: r.state == "probation", 10)


def test_cancel_and_busy(profile, receivers, firmware, capsys):
    r = receivers()
    assert run(["flash", "kitchen", str(firmware), "--stage"], capsys)[0] == 0
    # another sender is refused while the session is open
    code, _, err = run(["flash", "kitchen", str(firmware), "--stage", "--sender", "other@pc"], capsys)
    assert code == 1 and "busy" in err and "nm-ota@" in err
    assert run(["cancel", "kitchen"], capsys)[0] == 0
    assert r.state == "idle"
    code, _, err = run(["commit", "kitchen"], capsys)
    assert code == 1 and "no OTA session" in err


@pytest.mark.parametrize("kwargs,args,code_word", [
    (dict(chip="esp32s3"), [], "wrong_chip"),
    (dict(running="1.9.0+0.gaaaaaaa"), [], "older_version"),
    (dict(slot_size=1000), [], "too_big"),
    (dict(available=False), [], "unavailable"),
    (dict(trusted={}), [], "unknown_key"),
])
def test_receiver_errors_are_explained(profile, receivers, firmware, capsys, kwargs, args, code_word):
    receivers(**kwargs)
    code, _, err = run(["flash", "kitchen", str(firmware)] + args, capsys)
    assert code == 1 and code_word in err


def test_allow_downgrade_flag(profile, receivers, firmware, capsys):
    r = receivers(running="1.9.0+0.gaaaaaaa")
    assert run(["flash", "kitchen", str(firmware), "--stage", "--allow-downgrade"], capsys)[0] == 0
    assert r.state == "received" and "downgrade" in r.flags


def test_dirty_needs_flag(profile, receivers, project, capsys):
    d, fw, git = project
    r = receivers()
    (d / "x.txt").write_text("uncommitted")
    code, _, err = run(["flash", "kitchen", str(fw)], capsys)
    assert code == 1 and "--allow-dirty" in err and r.state == "idle"     # refused before sending
    assert run(["flash", "kitchen", str(fw), "--stage", "--allow-dirty"], capsys)[0] == 0
    assert r.manifest.dirty and ".dirty." in r.manifest.version


def test_bench_sends_a_dirty_older_image(profile, receivers, project, capsys):
    d, fw, git = project
    r = receivers(running="1.9.0+0.gaaaaaaa")
    (d / "x.txt").write_text("uncommitted")
    assert run(["flash", "kitchen", str(fw), "--stage", "--bench"], capsys)[0] == 0
    assert r.state == "received" and "downgrade" in r.flags and "dirty" in r.flags


def test_hash_mismatch_reported(profile, receivers, firmware, capsys):
    receivers(tamper=True)
    code, _, err = run(["flash", "kitchen", str(firmware)], capsys)
    assert code == 1 and "hash_mismatch" in err


def test_resume_with_real_broker_drop(broker, profile, receivers, project, signing, capsys):
    d, fw, git = project
    fw.write_bytes(fake_image(120000))
    r = receivers(frame_delay=0.01)
    seen = {}

    def drop():
        seen["ok"] = wait_for(lambda: r.frames_ok >= 25, 15)
        broker.drop_clients()

    t = threading.Thread(target=drop)
    t.start()
    code, out, err = run(["flash", "kitchen", str(fw)], capsys)
    t.join()
    assert seen["ok"] and code == 0, err
    assert bytes(r.buf) == fw.read_bytes() and r.state == "probation"
    assert "restored" in err


def test_restarted_sender_resumes_open_session(profile, receivers, project, signing):
    d, fw, git = project
    fw.write_bytes(fake_image(60000))
    r = receivers(frame_delay=0.01)
    m, wire, binary = packer.pack(fw)
    quiet = dict(out=lambda s: None, progress_stream=io.StringIO())

    def first_run(bus, dev):
        try:
            sender.flash(bus, dev, wire, binary, sender="nm-ota@t", stage=True, idle_timeout=2, **quiet)
        except NmOtaError:
            pass

    bus = Bus(profile).connect()
    dev = devices.resolve(bus, "kitchen")
    t = threading.Thread(target=first_run, args=(bus, dev))
    t.start()
    assert wait_for(lambda: r.frames_ok >= 10)
    bus.close()                       # the first sender dies half way
    t.join(15)
    assert r.state in ("receiving", "paused") and r.sid
    sid = r.sid
    with Bus(profile) as bus2:
        dev = devices.resolve(bus2, "kitchen")
        sender.flash(bus2, dev, wire, binary, sender="nm-ota@t", stage=True, idle_timeout=30, **quiet)
    assert r.sid == sid and r.state == "received" and bytes(r.buf) == binary


def test_confirm_rollback_watch(profile, receivers, firmware, capsys):
    r = receivers()
    assert run(["flash", "kitchen", str(firmware)], capsys)[0] == 0
    assert run(["rollback", "kitchen"], capsys)[0] == 0
    assert r.state == "rolled_back"
    code, out, _ = run(["watch", "kitchen"], capsys)
    assert code == 3 and "manual" in out
    code, _, err = run(["confirm", "kitchen"], capsys)
    assert code == 1 and "not_ready" in err


def test_watch_follows_probation_to_confirmed(profile, receivers, firmware, capsys):
    r = receivers()
    assert run(["flash", "kitchen", str(firmware)], capsys)[0] == 0
    threading.Timer(1.0, lambda: r.q.put(("%s/console/controlled/x/in" % r.addr, b"OTA CONFIRM", False))).start()
    code, out, _ = run(["watch", "kitchen"], capsys)
    assert code == 0 and "probation" in out and "confirmed" in out


def test_legacy_namespace(broker, home, signing, firmware, capsys):
    prof = config.Profile(name="legacy", ns="", broker=broker.url)
    store = config.ProfileStore()
    store.profiles["legacy"], store.default = prof, "legacy"
    store.save()
    from fake_receiver import FakeReceiver
    bus = Bus(prof).connect()
    r = FakeReceiver(bus, "Legacy-aabbcc", "oldie", trusted={signing[0]: signing[1]}, retry=0.5).start()
    try:
        assert run(["flash", "--ns", "-", "oldie", str(firmware)], capsys)[0] == 0
        assert r.state == "probation"
        assert any(t == "Legacy-aabbcc/ota/state" for t, _ in broker.published)     # no prefix on the wire
    finally:
        r.stop()
        bus.close()


def test_login_profile_with_password_in_keyring(broker, home, monkeypatch, capsys):
    store = {}

    class FakeKeyring:
        @staticmethod
        def set_password(svc, acct, pw):
            store[(svc, acct)] = pw

        @staticmethod
        def get_password(svc, acct):
            return store.get((svc, acct))

        @staticmethod
        def delete_password(svc, acct):
            store.pop((svc, acct), None)

    import sys
    monkeypatch.setitem(sys.modules, "keyring", FakeKeyring)
    monkeypatch.setattr("sys.stdin", __import__("io").StringIO("s3cret\n"))
    code, out, err = run(["login", "--ns", "home", "--broker", broker.url, "--username", "nm-home-tool-pc",
                          "--password-stdin"], capsys)
    assert code == 0, err
    assert store == {("nm-ota", "home:nm-home-tool-pc"): "s3cret"}
    text = (home / "profiles.json").read_text()
    assert "s3cret" not in text and "nm-home-tool-pc" in text
    assert run(["login", "--ns", "lab", "--broker", broker.url, "--no-check"], capsys)[0] == 0
    code, out, _ = run(["profiles"], capsys)
    assert "*home" in out and "lab" in out
    assert run(["logout", "--ns", "home"], capsys)[0] == 0 and not store


def test_parse_at():
    now = 1_700_000_000
    assert sender.parse_at("1800000000", now) == 1800000000
    assert sender.parse_at("+10m", now) == now + 600
    assert isinstance(sender.parse_at("2030-01-02T03:04"), int)
    with pytest.raises(NmOtaError):
        sender.parse_at("tomorrow")


def test_frame_matches_reference_vector():
    text = (REPO / "tests" / "host" / "OtaVectors.h").read_text()
    want = re.search(r'FRAME_HEX = "([0-9a-f]+)"', text).group(1)
    assert sender.frame(0x12345678, 0x00000100, b"hello").hex() == want
