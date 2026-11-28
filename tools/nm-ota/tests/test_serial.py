"""The serial transport end to end: the real CLI and sender against a FakeReceiver behind an in-memory port."""
import json
import time

import pytest

from conftest import fake_image
from fake_serial import FakePort, make_board
from nm_ota import cli, serial_link
from nm_ota.errors import NmOtaError
from nm_ota.serial_link import SerialLink, data_line


def wait_for(cond, timeout=10.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.05)
    return False


@pytest.fixture
def firmware(project, signing):
    return project[1]


@pytest.fixture
def boards(signing, monkeypatch):
    """Factory for serial boards; `serial_link.open_port` opens the most recent one."""
    made = []

    def make(**kw):
        b = make_board({signing[0]: signing[1]}, **kw)
        made.append(b)
        monkeypatch.setattr(serial_link, "open_port", lambda name, baud=115200: b.opener())
        return b

    yield make
    for b in made:
        b.receiver.stop()


def run(argv, capsys):
    code = cli.main(argv)
    cap = capsys.readouterr()
    return code, cap.out, cap.err


# ------------------------------------------------------------------------------- the line format
def test_data_line_format():
    data = bytes(range(256)) * 2
    line = data_line(7, 1024, data)
    parts = line.split(" ")
    assert parts[:3] == ["OTA", "DATA", "7"] and parts[3] == "1024"
    assert len(parts[4]) == 8 and parts[4] == "%08x" % (__import__("zlib").crc32(data) & 0xFFFFFFFF)
    assert parts[5].endswith("=") or len(parts[5]) % 4 == 0
    # the longest line for a 512-byte chunk, as documented
    assert len(data_line(4294967295, 4294967295, bytes(512))) == 724
    with pytest.raises(NmOtaError, match="768"):
        data_line(1, 0, bytes(600))


def test_stream_is_sorted_into_events_replies_and_logs():
    port = FakePort()
    port._on_write = lambda d: None
    link = SerialLink("COM9", opener=port.reopen)
    try:
        port.feed(b"[\x1b[90m1234\x1b[0m] [\x1b[1;32mINFO\x1b[0m] [OTA] Receiving\r\n")
        port.feed(b'@ota need {"sid":7,"ran')            # split in the middle of a line
        port.feed(b'ges":[[0,512]]}\r\n')
        port.feed(b"ready 512 8\r\n@ota state {\"state\":\"receiving\"}\n\n")
        topic, payload, _ = link.events.get(timeout=2)
        assert topic == "COM9/ota/need" and json.loads(payload) == {"sid": 7, "ranges": [[0, 512]]}
        topic, payload, _ = link.events.get(timeout=2)
        assert topic == "COM9/ota/state" and json.loads(payload)["state"] == "receiving"
        assert link.replies.get(timeout=2) == "ready 512 8"
        assert link.replies.empty() and link.events.empty()   # the log line went nowhere
    finally:
        link.close()


def test_command_reports_missing_firmware_support_and_silence():
    port = FakePort()
    link = SerialLink("COM9", opener=port.reopen)
    try:
        port._on_write = lambda d: port.feed(b"Command 'OTA' unrecognized.\r\n") if b"OTA" in d else None
        with pytest.raises(NmOtaError) as e:
            link.command("OTA STATUS", timeout=2)
        assert e.value.code == "unavailable"
        port._on_write = lambda d: None
        with pytest.raises(NmOtaError, match="no reply"):
            link.command("OTA STATUS", timeout=0.6)
    finally:
        link.close()


# ------------------------------------------------------------------------------- end to end
def test_flash_end_to_end(boards, firmware, capsys):
    b = boards()
    r = b.receiver
    code, out, err = run(["flash", "--serial", "COM22", str(firmware)], capsys)
    assert code == 0, err
    assert r.state == "probation" and bytes(r.buf) == firmware.read_bytes()
    assert r.running.startswith("1.2.0+1.g") and "chunk 512, window 8" in out
    assert r.frames_ok == -(-len(firmware.read_bytes()) // 512)
    assert b.data_errors == []
    assert b.max_line <= 724 + 0 and any(l.startswith("OTA START ") for l in b.lines_seen)
    assert "opening COM22 at 115200 baud" in err
    # the port vanished while the board rebooted and the tool picked it up again
    assert b.port.opens >= 2
    assert run(["confirm", "--serial", "COM22"], capsys)[0] == 0
    assert r.state == "confirmed"
    assert run(["watch", "--serial", "COM22"], capsys)[0] == 0


def test_flash_without_log_noise_and_with_baud(boards, firmware, capsys):
    b = boards(noise=False, boot_gap=0.0)
    code, out, err = run(["flash", "--serial", "/dev/ttyUSB0", "--baud", "230400", str(firmware)], capsys)
    assert code == 0, err
    assert "230400 baud" in err and b.receiver.state == "probation"


def test_stage_then_commit_status_cancel(boards, firmware, capsys):
    b = boards(boot_gap=0.0)
    r = b.receiver
    code, out, err = run(["flash", "--serial", "COM22", str(firmware), "--stage"], capsys)
    assert code == 0, err
    assert r.state == "received" and "staged" in out
    code, out, _ = run(["status", "--serial", "COM22"], capsys)
    assert code == 0 and json.loads(out)["state"] == "received"
    code, out, err = run(["commit", "--serial", "COM22"], capsys)
    assert code == 0, err
    assert wait_for(lambda: r.state == "probation")
    code, _, err = run(["commit", "--serial", "COM22"], capsys)
    assert code == 1 and "no OTA session" in err


def test_cancel_and_busy(boards, firmware, capsys):
    b = boards()
    r = b.receiver
    assert run(["flash", "--serial", "COM22", str(firmware), "--stage"], capsys)[0] == 0
    code, _, err = run(["flash", "--serial", "COM22", str(firmware), "--stage", "--sender", "other@pc"], capsys)
    assert code == 1 and "busy" in err and "nm-ota@" in err
    assert run(["cancel", "--serial", "COM22"], capsys)[0] == 0
    assert r.state == "idle"


def test_rollback(boards, firmware, capsys):
    b = boards()
    r = b.receiver
    assert run(["flash", "--serial", "COM22", str(firmware)], capsys)[0] == 0
    code, out, _ = run(["rollback", "--serial", "COM22"], capsys)
    assert code == 0 and "rolling_back" in out and r.state == "rolled_back"
    code, out, _ = run(["watch", "--serial", "COM22"], capsys)
    assert code == 3 and "rolled back" in out


def test_scheduled_commit(boards, firmware, capsys):
    b = boards()
    r = b.receiver
    at = int(time.time()) + 2
    code, out, err = run(["flash", "--serial", "COM22", str(firmware), "--at", str(at)], capsys)
    assert code == 0, err
    assert "scheduled" in out and r.state == "received" and r.commit_at == at
    assert wait_for(lambda: r.state == "probation", 10)


@pytest.mark.parametrize("kwargs,code_word", [
    (dict(board="Another Board"), "wrong_board"),
    (dict(running="1.9.0+0.gaaaaaaa"), "older_version"),
    (dict(available=False), "unavailable"),
])
def test_receiver_errors_are_explained(boards, firmware, capsys, kwargs, code_word):
    boards(**kwargs)
    code, _, err = run(["flash", "--serial", "COM22", str(firmware)], capsys)
    assert code == 1 and code_word in err


def test_corrupted_lines_are_dropped_and_asked_for_again(boards, firmware, capsys, monkeypatch):
    b = boards()
    real = b._from_tool
    state = {"left": 4}

    def flaky(data):
        # flip one base64 character of the first few data lines, as a noisy cable would
        if data.startswith(b"OTA DATA") and state["left"] > 0:
            state["left"] -= 1
            text = bytearray(data)
            i = len(text) - 10
            text[i] = ord("A") if text[i] != ord("A") else ord("B")
            data = bytes(text)
        real(data)

    b.port._on_write = flaky
    code, out, err = run(["flash", "--serial", "COM22", str(firmware)], capsys)
    assert code == 0, err
    assert b.data_errors and set(b.data_errors) <= {"bad_crc", "bad_base64"}
    assert bytes(b.receiver.buf) == firmware.read_bytes() and b.receiver.state == "probation"


def test_resume_after_the_tool_is_restarted(boards, firmware, capsys):
    b = boards()
    r = b.receiver
    r.frame_delay = 0.01
    stop_at = len(firmware.read_bytes()) // 2
    from nm_ota import serial_sender
    # the first run is cut off half way: its port goes away for good
    dying = {"on": False}
    real = b.port._on_write

    def cut(data):
        if dying["on"]:
            raise OSError("cable pulled")
        if len(r.buf) >= stop_at:
            dying["on"] = True
            raise OSError("cable pulled")
        real(data)

    b.port._on_write = cut
    code, _, err = run(["flash", "--serial", "COM22", str(firmware)], capsys)
    assert code == 1 and "cannot write" in err
    got = len(r.buf)
    assert 0 < got < len(firmware.read_bytes())
    b.port._on_write = real
    r.frame_delay = 0.0
    # same image, same sender label: the second run resumes the open session
    code, out, err = run(["flash", "--serial", "COM22", str(firmware), "--sender", cli.sender.default_sender()],
                         capsys)
    assert code == 0, err
    assert "resuming session" in out and r.state == "probation"
    assert bytes(r.buf) == firmware.read_bytes()


def test_argument_errors(capsys):
    code, _, err = run(["confirm"], capsys)
    assert code == 1 and "--serial" in err
    code, _, err = run(["flash", "--serial", "COM22"], capsys)
    assert code == 1 and "firmware file" in err
    code, _, err = run(["flash", "kitchen"], capsys)
    assert code == 1 and "firmware file" in err
