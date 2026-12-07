"""The OTA sender over the serial console: the same method as sender.py, a different carrier.

Control is the same `OTA ...` commands typed on the console; the data plane is `OTA DATA` lines
going down and `@ota need` / `@ota state` machine lines coming up (see serial_link.py). The
transfer and boot-wait logic is shared with the MQTT sender.
"""
import json
import queue
import random
import time

from . import manifest as mf
from . import sender
from .errors import NmOtaError, from_code
from .sender import ACTIVE


class _Shim:
    """What sender._transfer reads from a bus."""

    def __init__(self, link):
        self._link = link

    @property
    def reconnects(self):
        return self._link.reconnects


def read_state(link):
    """The board's OTA state document, from `OTA STATUS`."""
    text = link.command("OTA STATUS", expect=("{",))
    try:
        doc = json.loads(text)
    except ValueError:
        raise NmOtaError("unexpected reply to OTA STATUS: %r" % text)
    return doc if isinstance(doc, dict) else {}


def _session_sid(link, want):
    st = read_state(link)
    if st.get("sid") in (None, 0) or st.get("state") not in want:
        raise NmOtaError("no OTA session in state %s on %s (state is %s)" % (
            "/".join(want), link.name, st.get("state", "unknown")), code="not_ready")
    return st["sid"]


def status(link, out=print):
    out(json.dumps(read_state(link), indent=2))


def commit(link, at=None, out=print):
    sid = _session_sid(link, ("received",))
    reply = link.command("OTA COMMIT %d %s" % (sid, ("at %d" % at) if at else "now"))
    out("%s: %s" % (link.name, reply))
    return reply


def cancel(link, out=print):
    sid = _session_sid(link, ACTIVE)
    reply = link.command("OTA CANCEL %d" % sid)
    out("%s: %s" % (link.name, reply))
    return reply


def simple(link, line, out=print):
    reply = link.command(line)
    out("%s: %s" % (link.name, reply))
    return reply


def flash(link, wire, binary, *, sender_label, allow_downgrade=False, allow_dirty=False, stage=False, at=None,
          idle_timeout=120.0, post_timeout=300.0, out=print, progress_stream=None):
    m, _ = mf.parse(wire)
    if m.dirty and not allow_dirty:
        raise NmOtaError("the image was built from uncommitted changes (version %s); commit first, or pass "
                         "--allow-dirty" % m.version, code="dirty_image")
    name = link.name
    state = read_state(link)               # also proves the board answers OTA commands
    if (state.get("state") in ACTIVE and state.get("sid") and state.get("version") == m.version
            and state.get("sender") == sender_label):
        sid = int(state["sid"])
        out("%s: resuming session %d (%s of %d bytes received)" % (name, sid, state.get("received"), m.size))
    else:
        sid = random.SystemRandom().randrange(1, 2 ** 32)
    flags = ",".join(f for f, on in (("downgrade", allow_downgrade), ("dirty", allow_dirty)) if on)
    start_line = "OTA START %d %s %s%s" % (sid, sender_label, mf.to_b64(wire), (" " + flags) if flags else "")

    def do_start():
        try:
            return link.command(start_line, timeout=10.0, expect=("ready",))
        except NmOtaError as e:
            if e.code == "busy":
                holder = read_state(link)
                raise NmOtaError("%s (held by %s, state %s)" % (
                    e, holder.get("sender") or "someone", holder.get("state")), code="busy")
            if e.code is None and "no reply" in str(e):
                return link.command(start_line, timeout=10.0, expect=("ready",))    # START is idempotent
            raise

    link.events_drain()
    reply = do_start()
    parts = reply.split()
    if len(parts) != 3 or parts[0] != "ready" or not parts[1].isdigit() or not parts[2].isdigit():
        raise NmOtaError("unexpected reply to OTA START: %r" % reply)
    chunk = int(parts[1])
    out("%s: accepted %s (%d bytes), chunk %s, window %s" % (name, m.version, m.size, parts[1], parts[2]))

    sender._transfer(_Shim(link), link.events, name, sid, binary, chunk, do_start, idle_timeout,
                     progress_stream, send=lambda o, data: link.send_chunk(sid, o, data))
    if stage:
        out("%s: image staged (state received); finish with `nm-ota commit --serial %s`" % (name, name))
        return {"sid": sid, "version": m.version, "state": "received"}

    reply = link.command("OTA COMMIT %d %s" % (sid, ("at %d" % at) if at else "now"))
    if reply.startswith("scheduled"):
        out("%s: commit %s" % (name, reply))
        return {"sid": sid, "version": m.version, "state": "scheduled"}
    out("%s: verifying, then rebooting into %s" % (name, m.version))
    final = await_boot(link, sid, m.version, post_timeout)
    out("%s: running %s on probation; `nm-ota watch --serial %s` follows it, `nm-ota confirm --serial %s` "
        "accepts it now" % (name, m.version, name, name))
    return {"sid": sid, "version": m.version, "state": final.get("state")}


def await_boot(link, sid, version, timeout):
    """Wait for the new image to report probation. The board may drop off the bus while it reboots and
    its first state line can go out before the port is back, so an idle stretch asks `OTA STATUS`."""
    end = time.monotonic() + timeout
    while True:
        left = end - time.monotonic()
        if left <= 0:
            raise NmOtaError("the board did not come back on %s within %.0f s; check `nm-ota status --serial`" % (
                version, timeout))
        try:
            return sender._await_boot(link.events, sid, version, min(left, 4.0))
        except NmOtaError as e:
            if e.code is not None or "did not come back" not in str(e):
                raise
        try:
            doc = read_state(link)
        except NmOtaError:
            continue                          # still rebooting
        link.events.put((link.name + "/ota/state", json.dumps(doc).encode("utf-8"), False))


def watch(link, timeout=2400.0, out=print):
    return sender._watch(link.events, link.name, timeout, out, poll=lambda: _poll(link))


def _poll(link):
    try:
        return json.dumps(read_state(link)).encode("utf-8")
    except NmOtaError:
        return None
