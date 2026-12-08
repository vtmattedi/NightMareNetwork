"""The sender side of the OTA stream (docs/architecture/ota.md "Wire protocol")."""
import json
import queue
import random
import re
import socket
import struct
import sys
import time
import uuid
import zlib
from datetime import datetime

from . import manifest as mf
from .errors import NmOtaError, from_code

RESTING = ("idle", "confirmed", "rolled_back")
ACTIVE = ("receiving", "paused", "received")


# ---------------------------------------------------------------------------- helpers
def default_sender():
    host = re.sub(r"[^A-Za-z0-9@:._-]", "-", socket.gethostname().lower())
    return ("nm-ota@" + host)[:40]


def check_sender(label):
    if not re.fullmatch(r"[A-Za-z0-9@:._-]{1,40}", label):
        raise NmOtaError("--sender must be 1..40 characters of A-Z a-z 0-9 @ : . _ -")
    return label


def frame(sid, offset, data):
    """The ota/data binary frame: "NO" ver sid offset crc32 bytes, little endian."""
    return b"NO" + bytes([1]) + struct.pack("<III", sid, offset, zlib.crc32(data) & 0xFFFFFFFF) + data


def parse_at(text, now=None):
    """--at: an epoch, +10m / +2h / +30s, or an ISO date-time (local time when no offset)."""
    now = time.time() if now is None else now
    t = text.strip()
    if re.fullmatch(r"\d{9,}", t):
        return int(t)
    m = re.fullmatch(r"\+(\d+)([smhd])", t)
    if m:
        return int(now + int(m.group(1)) * {"s": 1, "m": 60, "h": 3600, "d": 86400}[m.group(2)])
    try:
        return int(datetime.fromisoformat(t).timestamp())
    except ValueError:
        raise NmOtaError("--at must be an epoch, +10m/+2h, or an ISO time like 2026-12-01T03:00, got %r" % text)


def _json(payload):
    try:
        v = json.loads(payload.decode("utf-8"))
        return v if isinstance(v, dict) else {}
    except (ValueError, UnicodeDecodeError):
        return {}


class Progress:
    def __init__(self, total, stream=None, label="sending"):
        self.total, self.stream, self.label = total, stream or sys.stderr, label
        self.t0 = time.monotonic()
        self.last = 0.0
        self.pct = -1
        self.tty = hasattr(self.stream, "isatty") and self.stream.isatty()

    def update(self, done, force=False):
        now = time.monotonic()
        done = max(0, min(done, self.total))
        pct = done * 100 // self.total if self.total else 100
        if not force and now - self.last < 0.2:
            return
        if not self.tty and pct // 10 == self.pct // 10 and not force:
            return
        self.last, self.pct = now, pct
        rate = done / max(now - self.t0, 0.001) / 1024
        bar = "#" * (pct // 4) + "." * (25 - pct // 4)
        line = "%s [%s] %3d%%  %d/%d KiB  %.1f KiB/s" % (self.label, bar, pct, done // 1024, self.total // 1024, rate)
        self.stream.write(("\r" + line) if self.tty else line + "\n")
        self.stream.flush()

    def done(self):
        self.update(self.total, force=True)
        if self.tty:
            self.stream.write("\n")


# ---------------------------------------------------------------------------- commands
def command(bus, device, line, timeout=10.0):
    """Run a console command over MQTTP (console/controlled/<id>) and return the reply text."""
    cid = "nmota-" + uuid.uuid4().hex[:12]
    sub = bus.subscribe("%s/console/controlled/%s/out" % (device, cid))
    try:
        bus.publish(device, "console/controlled/%s/in" % cid, line, qos=1)
        try:
            _, payload, _ = sub.q.get(timeout=timeout)
        except queue.Empty:
            raise NmOtaError("no reply from %s within %.0f s (offline, or no OTA support in its firmware?)" % (
                device, timeout))
    finally:
        bus.unsubscribe(sub)
    text = payload.decode("utf-8", "replace").strip()
    if text.startswith("error "):
        code = text[6:].split()[0] if text[6:].split() else "unknown"
        raise from_code(code)
    return text


def read_state(bus, device, timeout=2.0):
    """The retained <device>/ota/state document ({} when there is none)."""
    sub = bus.subscribe("%s/ota/state" % device)
    try:
        return _json(sub.q.get(timeout=timeout)[1])
    except queue.Empty:
        return {}
    finally:
        bus.unsubscribe(sub)


def _session_sid(bus, device, want):
    st = read_state(bus, device)
    if st.get("sid") in (None, 0) or st.get("state") not in want:
        raise NmOtaError("no OTA session in state %s on %s (state is %s)" % (
            "/".join(want), device, st.get("state", "unknown")), code="not_ready")
    return st["sid"]


def commit(bus, device, at=None, out=print):
    sid = _session_sid(bus, device, ("received",))
    reply = command(bus, device, "OTA COMMIT %d %s" % (sid, ("at %d" % at) if at else "now"))
    out("%s: %s" % (device, reply))
    return reply


def cancel(bus, device, out=print):
    sid = _session_sid(bus, device, ACTIVE)
    reply = command(bus, device, "OTA CANCEL %d" % sid)
    out("%s: %s" % (device, reply))
    return reply


def simple(bus, device, line, out=print):
    reply = command(bus, device, line)
    out("%s: %s" % (device, reply))
    return reply


# ---------------------------------------------------------------------------- flash
def flash(bus, dev, wire, binary, *, sender, allow_downgrade=False, allow_dirty=False, stage=False,
          at=None, idle_timeout=120.0, post_timeout=300.0, out=print, progress_stream=None):
    """Transfer `binary` (described by the signed `wire` manifest) to the device and activate it.

    Returns a dict with sid, version and the final state. Raises NmOtaError on failure.
    """
    m, _ = mf.parse(wire)
    device = dev.address
    if m.dirty and not allow_dirty:
        raise NmOtaError("the image was built from uncommitted changes (version %s); commit first, or pass "
                         "--allow-dirty" % m.version, code="dirty_image")
    if dev.ota and dev.ota.get("available") is False:
        raise from_code("unavailable")
    # The image targets a chip, nothing else: refuse here rather than send an image the device refuses.
    if dev.chip and dev.chip != m.chip:
        raise NmOtaError("wrong_chip: the device is an %s, the image is for %s" % (dev.chip, m.chip), code="wrong_chip")

    q = queue.Queue()
    s_state = bus.subscribe("%s/ota/state" % device, q)
    s_need = bus.subscribe("%s/ota/need" % device, q)
    try:
        state = _initial_state(q)
        # reuse the open session of an earlier run of this tool (same image, same sender label)
        if (state.get("state") in ACTIVE and state.get("sid") and state.get("version") == m.version
                and state.get("sender") == sender):
            sid = int(state["sid"])
            out("%s: resuming session %d (%s of %d bytes received)" % (device, sid, state.get("received"), m.size))
        else:
            sid = random.SystemRandom().randrange(1, 2 ** 32)
        flags = ",".join(f for f, on in (("downgrade", allow_downgrade), ("dirty", allow_dirty)) if on)
        start_line = "OTA START %d %s %s%s" % (sid, sender, mf.to_b64(wire), (" " + flags) if flags else "")

        def do_start():
            try:
                return command(bus, device, start_line, timeout=10.0)
            except NmOtaError as e:
                if e.code == "busy":
                    holder = read_state(bus, device)
                    raise NmOtaError("%s (held by %s, state %s)" % (
                        e, holder.get("sender") or "someone", holder.get("state")), code="busy")
                if e.code is None:               # no reply: one more try, START is idempotent
                    return command(bus, device, start_line, timeout=10.0)
                raise

        reply = do_start()
        parts = reply.split()
        if len(parts) != 3 or parts[0] != "ready" or not parts[1].isdigit() or not parts[2].isdigit():
            raise NmOtaError("unexpected reply to OTA START: %r" % reply)
        chunk = int(parts[1])
        out("%s: accepted %s (%d bytes), chunk %s, window %s" % (device, m.version, m.size, parts[1], parts[2]))

        state = _transfer(bus, q, device, sid, binary, chunk, do_start, idle_timeout, progress_stream)
        if stage:
            out("%s: image staged (state received); finish with `nm-ota commit %s`" % (device, device))
            return {"sid": sid, "version": m.version, "state": "received"}

        reply = command(bus, device, "OTA COMMIT %d %s" % (sid, ("at %d" % at) if at else "now"))
        if reply.startswith("scheduled"):
            out("%s: commit %s" % (device, reply))
            return {"sid": sid, "version": m.version, "state": "scheduled"}
        out("%s: verifying, then rebooting into %s" % (device, m.version))
        final = _await_boot(q, sid, m.version, post_timeout)
        out("%s: running %s on probation; `nm-ota watch %s` follows it, `nm-ota confirm %s` accepts it now" % (
            device, m.version, device, device))
        return {"sid": sid, "version": m.version, "state": final.get("state")}
    finally:
        bus.unsubscribe(s_state)
        bus.unsubscribe(s_need)


def _initial_state(q, wait=1.5):
    end = time.monotonic() + wait
    state = {}
    while time.monotonic() < end:
        try:
            topic, payload, _ = q.get(timeout=max(0.05, end - time.monotonic()))
        except queue.Empty:
            break
        if topic.endswith("/ota/state"):
            state = _json(payload)
            break
    return state


def _transfer(bus, q, device, sid, binary, chunk, restart, idle_timeout, progress_stream, send=None):
    """The receiver-driven loop. `send(offset, data)` carries one chunk (default: ota/data on `bus`)."""
    if send is None:
        def send(o, data):
            bus.publish(device, "ota/data", frame(sid, o, data), qos=1)
    size = len(binary)
    progress = Progress(size, progress_stream)
    t_start = last_start = last_activity = time.monotonic()
    reconnects = bus.reconnects
    state = {}
    while True:
        try:
            topic, payload, _ = q.get(timeout=1.0)
        except queue.Empty:
            topic = None
        now = time.monotonic()
        if topic is not None:
            doc = _json(payload)
            if topic.endswith("/ota/need"):
                if doc.get("sid") != sid:
                    continue
                last_activity = now
                ranges = [r for r in doc.get("ranges", []) if isinstance(r, list) and len(r) == 2]
                if ranges:
                    progress.update(min(r[0] for r in ranges))
                for off, length in ranges:
                    end = min(off + length, size)
                    for o in range(off, end, chunk):
                        send(o, binary[o:min(o + chunk, end)])
            elif topic.endswith("/ota/state"):
                state = doc
                if doc.get("sid") == sid:
                    if doc.get("error"):
                        raise from_code(doc["error"])
                    if doc.get("state") in ("received", "verifying", "rebooting", "probation", "confirmed"):
                        progress.done()
                        return doc
                    if doc.get("state") == "receiving":
                        last_activity = now
                        if isinstance(doc.get("received"), int):
                            progress.update(doc["received"])
                elif doc.get("sid") not in (None, 0) and doc.get("state") in ACTIVE:
                    raise NmOtaError("another sender took the board: session %s by %s" % (
                        doc.get("sid"), doc.get("sender")), code="busy")
                elif doc.get("state") == "idle" and now - t_start > 5.0:
                    raise NmOtaError("the board dropped the session (state idle); start again", code="stalled")
        if bus.reconnects != reconnects:
            reconnects = bus.reconnects
            sys.stderr.write("\nbroker connection restored; the board's retained state decides how to go on\n")
        if state.get("state") == "paused" and state.get("sid") == sid and now - last_start > 10.0:
            last_start = now
            restart()                      # the same START resumes a paused session
        if now - last_activity > idle_timeout:
            raise NmOtaError("no request from the board for %.0f s; check that it is online" % idle_timeout,
                             code="stalled")


def _await_boot(q, sid, version, timeout):
    end = time.monotonic() + timeout
    while True:
        left = end - time.monotonic()
        if left <= 0:
            raise NmOtaError("the board did not come back on %s within %.0f s; check `nm-ota status`" % (
                version, timeout))
        try:
            topic, payload, _ = q.get(timeout=min(left, 1.0))
        except queue.Empty:
            continue
        if not topic.endswith("/ota/state"):
            continue
        doc = _json(payload)
        boot = doc.get("boot") or {}
        if doc.get("error") and doc.get("sid") == sid:
            raise from_code(doc["error"])
        if doc.get("state") == "rolled_back":
            raise NmOtaError("the board rolled back (reason: %s)" % boot.get("reason", "unknown"),
                             code="self_test_failed", exit_code=3)
        # On probation the new image is boot.pending (running still names the last confirmed one until
        # the board confirms); once confirmed it is boot.running.
        if doc.get("state") in ("probation", "confirmed") and version in (
                boot.get("running"), boot.get("pending"), doc.get("version")):
            return doc


# ---------------------------------------------------------------------------- watch
def watch(bus, device, timeout=2400.0, out=print):
    """Follow probation. Returns 0 when confirmed, 3 when rolled back."""
    sub = bus.subscribe("%s/ota/state" % device)
    try:
        return _watch(sub.q, device, timeout, out)
    finally:
        bus.unsubscribe(sub)


def _watch(q, device, timeout, out, poll=None):
    """The watch loop over a queue of (topic, payload, retained). `poll()` may return a state payload to use
    when the queue has been quiet for a while (serial: the board's lines can be missed during a reboot)."""
    end = time.monotonic() + timeout
    shown = None
    first = True
    quiet_since = time.monotonic()
    try:
        while time.monotonic() < end:
            try:
                topic, payload, _ = q.get(timeout=1.0)
                quiet_since = time.monotonic()
                if not topic.endswith("/ota/state"):
                    continue
            except queue.Empty:
                if poll is not None and time.monotonic() - quiet_since > 4.0:
                    quiet_since = time.monotonic()
                    payload = poll()
                    if payload is None:
                        continue
                else:
                    if first and time.monotonic() > end - timeout + 3 and poll is None:
                        raise NmOtaError("%s publishes no OTA state (offline, or no OTA support)" % device)
                    continue
            first = False
            doc = _json(payload)
            boot = doc.get("boot") or {}
            line = "%s: %s" % (device, doc.get("state"))
            if doc.get("state") in ACTIVE and doc.get("size"):
                line += " %s/%s bytes" % (doc.get("received"), doc.get("size"))
            if boot.get("running"):
                line += "  running %s" % boot["running"]
            if doc.get("error"):
                line += "  error %s" % doc["error"]
            if line != shown:
                out(line)
                shown = line
            st = doc.get("state")
            if st == "confirmed":
                return 0
            if st == "rolled_back":
                out("%s: rolled back, reason: %s" % (device, boot.get("reason", "unknown")))
                return 3
            if st == "idle":
                return 0
    finally:
        pass
    raise NmOtaError("still on probation after %.0f s" % timeout)
