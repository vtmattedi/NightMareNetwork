"""A fake OTA receiver: the device side of docs/architecture/ota.md, over MQTT, for tests.

One worker thread handles every message and the timers, so the state machine needs no locks.
It follows the spec (START checks in order, receiver-driven window, in-order writes with CRC,
quiet retry, pause, COMMIT now/at, verify, probation, CONFIRM/ROLLBACK) but is simplified:
no flash, no reboot of a real process (a reboot is a delay plus a status flap).
"""
import json
import queue
import re
import struct
import threading
import time
import zlib

from nm_ota import image
from nm_ota import manifest as mf
from nm_ota.errors import NmOtaError


def _order(version):
    m = re.match(r"(\d+)\.(\d+)\.(\d+)(?:\+(\d+))?", version)
    return tuple(int(x or 0) for x in m.groups()) if m else (0, 0, 0, 0)


class FakeReceiver:
    def __init__(self, bus, address, label, chip="esp32", board="ESP32 DevKitC", running="1.0.0+3.g9f00aa1",
                 trusted=None, slot_size=1900544, chunk=1024, window=8, retry=1.0, pause_after=120.0,
                 drop_after=600.0, reboot_delay=0.3, available=True, clock=True, tamper=False, frame_delay=0.0):
        self.bus, self.addr, self.label = bus, address, label
        self.chip, self.board, self.running = chip, board, running
        self.previous = ""
        self.pending = ""                   # the new image while on probation, as the engine reports it
        self.trusted = trusted or {}
        self.slot_size, self.chunk, self.window = slot_size, chunk, window
        self.retry, self.pause_after, self.drop_after, self.reboot_delay = retry, pause_after, drop_after, reboot_delay
        self.available, self.clock, self.tamper = available, clock, tamper
        self.frame_delay = frame_delay
        self.state = "idle"
        self.sid = None
        self.error = None
        self.sender = None
        self.manifest = None
        self.wire = None
        self.flags = ""
        self.buf = bytearray()
        self.requested = 0            # bytes already asked for
        self.last_progress = time.monotonic()
        self.last_need = 0.0
        self.last_state_pub = 0.0
        self.commit_at = None
        self.reboot_at = None
        self.last_result = "none"
        self.reason = None
        self.frames_ok = 0
        self.frames_dropped = 0
        self.needs_sent = 0
        self.q = queue.Queue()
        self._stop = threading.Event()
        self._seen_reconnects = bus.reconnects
        self._thread = threading.Thread(target=self._run, daemon=True)

    # ------------------------------------------------------------------ lifecycle
    def start(self):
        self.bus.subscribe("%s/console/controlled/+/in" % self.addr, self.q)
        self.bus.subscribe("%s/ota/data" % self.addr, self.q)
        self._publish_identity()
        self._publish_state()
        self._thread.start()
        return self

    def stop(self):
        self._stop.set()
        self._thread.join(5)

    def _publish_identity(self, online=True):
        status = {"name": self.label, "hardware": self.addr, "online": online}
        self.bus.publish(self.addr, "status", json.dumps(status), retain=True)
        info = {"identity": {"name": self.label, "hardware": self.addr},
                "hardware": {"board": self.board, "chip": self.chip.upper()},
                "ota": ({"available": True, "slotSize": self.slot_size, "running": "ota_0", "chip": self.chip} if self.available else {"available": False})}
        self.bus.publish(self.addr, "info", json.dumps(info), retain=True)

    def _publish_state(self):
        self.last_state_pub = time.monotonic()
        self.bus.publish(self.addr, "ota/state", json.dumps(self._state_doc()), retain=True)

    def _state_doc(self):
        busy = self.sid is not None
        doc = {"state": self.state, "sid": self.sid, "received": len(self.buf) if busy else None,
               "size": self.manifest.size if busy else None, "version": self.manifest.version if busy else None,
               "sender": self.sender if busy else None, "error": self.error,
               "boot": {"running": self.running, "previous": self.previous or None, "pending": self.pending or None,
                        "lastResult": self.last_result}}
        if self.state in ("receiving", "paused"):
            doc["chunk"], doc["window"] = self.chunk, self.window
        if self.commit_at:
            doc["commitAt"] = self.commit_at
        if self.reason:
            doc["boot"]["reason"] = self.reason
        return doc

    # ------------------------------------------------------------------ worker
    def _run(self):
        while not self._stop.is_set():
            try:
                topic, payload, _ = self.q.get(timeout=0.05)
                if topic.endswith("/ota/data"):
                    self._on_data(payload)
                else:
                    self._on_command(topic, payload.decode("utf-8", "replace"))
            except queue.Empty:
                pass
            self._tick()

    def _tick(self):
        now = time.monotonic()
        if self.bus.reconnects != self._seen_reconnects:
            self._seen_reconnects = self.bus.reconnects
            self._publish_identity()
            self._publish_state()
            if self.state == "receiving":
                self._need_window()
        if self.state == "receiving":
            if self.requested == len(self.buf) and len(self.buf) < self.manifest.size:
                self._need_window()          # first need after ready
            elif now - self.last_need > self.retry:
                self._need_window()
            if now - self.last_progress > self.pause_after:
                self.state = "paused"
                self._publish_state()
            elif now - self.last_state_pub > 0.5:
                self._publish_state()
        elif self.state == "paused" and now - self.last_progress > self.drop_after:
            self._fail("stalled")
        if self.state == "received" and self.commit_at and time.time() >= self.commit_at:
            self.commit_at = None
            self._verify()
        if self.state == "rebooting" and now >= self.reboot_at:
            self._boot_new()

    # ------------------------------------------------------------------ data plane
    def _need_window(self):
        size = self.manifest.size
        off = len(self.buf)
        ranges = []
        while off < size and len(ranges) < self.window:
            ranges.append([off, min(self.chunk, size - off)])
            off += self.chunk
        self.requested = len(self.buf) + sum(r[1] for r in ranges)
        self._send_need(ranges)

    def _send_need(self, ranges):
        if ranges:
            self.last_need = time.monotonic()
            self.needs_sent += 1
            self.bus.publish(self.addr, "ota/need", json.dumps({"sid": self.sid, "ranges": ranges}), qos=1)

    def _on_data(self, p):
        if self.state not in ("receiving", "paused") or len(p) < 16 or p[:2] != b"NO" or p[2] != 1:
            self.frames_dropped += 1
            return
        sid, off, crc = struct.unpack_from("<III", p, 3)
        data = p[15:]
        if sid != self.sid or off != len(self.buf) or (zlib.crc32(data) & 0xFFFFFFFF) != crc or not data:
            self.frames_dropped += 1
            return
        if off + len(data) > self.manifest.size or (len(data) != self.chunk and off + len(data) != self.manifest.size):
            self.frames_dropped += 1
            return
        self.buf += data
        self.frames_ok += 1
        if self.frame_delay:
            time.sleep(self.frame_delay)
        self.last_progress = time.monotonic()
        if self.state == "paused":
            self.state = "receiving"
        if len(self.buf) >= self.manifest.size:
            self.state = "received"
            self._publish_state()
            return
        nxt = self.requested
        if nxt < self.manifest.size:
            n = min(self.chunk, self.manifest.size - nxt)
            self.requested += n
            self._send_need([[nxt, n]])

    # ------------------------------------------------------------------ commands
    def _on_command(self, topic, text):
        cid = topic.split("/console/controlled/")[1].rsplit("/", 1)[0]
        try:
            reply = self._exec(text)
        except NmOtaError as e:
            reply = "error %s" % e.code
        self.bus.publish(self.addr, "console/controlled/%s/out" % cid, reply)

    def _err(self, code):
        raise NmOtaError(code, code=code)

    def _exec(self, text):
        words = text.split()
        if len(words) < 2 or words[0].upper() != "OTA":
            return "error bad_args"
        sub = words[1].upper()
        if sub == "STATUS":
            return json.dumps(self._state_doc())
        if sub == "START":
            return self._start(words[2:])
        if sub == "COMMIT":
            return self._commit(words[2:])
        if sub == "CANCEL":
            if len(words) < 3 or not words[2].isdigit():
                self._err("bad_args")
            if self.state not in ("receiving", "paused", "received") or int(words[2]) != self.sid:
                self._err("session_mismatch" if self.sid else "not_ready")
            self.commit_at = None
            self._reset()
            self._publish_state()
            return "cancelled"
        if sub == "CONFIRM":
            if self.state != "probation":
                self._err("not_ready")
            self.state, self.last_result = "confirmed", "confirmed"
            self.previous, self.running, self.pending = self.running, self.pending, ""
            self._publish_state()
            return "confirmed"
        if sub == "ROLLBACK":
            if self.state != "probation":
                self._err("not_ready")
            self.rollback("manual")
            return "rolling_back"
        return "error bad_args"

    def _reset(self):
        self.state, self.sid, self.error, self.sender, self.manifest, self.wire = "idle", None, None, None, None, None
        self.buf = bytearray()

    def _fail(self, code):
        self.error = code
        self.state = "idle"
        self._publish_state()
        keep = self.sid, self.manifest, self.sender
        self._reset()
        self.sid, self.manifest, self.sender = keep      # a failed session stays visible, with error set

    def _start(self, args):
        if not self.available:
            self._err("unavailable")
        if len(args) < 3 or len(args) > 4 or not args[0].isdigit() or not 0 < int(args[0]) < 2 ** 32 \
                or not re.fullmatch(r"[A-Za-z0-9@:._-]{1,40}", args[1]):
            self._err("bad_args")
        sid, sender, b64 = int(args[0]), args[1], args[2]
        flags = args[3] if len(args) == 4 else "-"
        if not set(flags.split(",")) <= {"downgrade", "dirty", "-"}:
            self._err("bad_args")
        import base64
        try:
            wire = base64.b64decode(b64, validate=True)
            m, _ = mf.parse(wire)
        except Exception:
            self._err("bad_manifest")
        if self.state in ("receiving", "paused") and sid == self.sid and wire == self.wire:
            self.state = "receiving"
            self.last_progress = time.monotonic()
            self.requested = len(self.buf)           # ask the window again
            self._publish_state()
            return "ready %d %d" % (self.chunk, self.window)
        if self.state in ("receiving", "paused", "received", "verifying", "rebooting", "probation"):
            self._err("busy")
        if m.target != 0:
            self._err("unsupported_target")
        if m.key_id not in self.trusted:
            self._err("unknown_key")
        if not mf.verify(wire, self.trusted[m.key_id]):
            self._err("bad_signature")
        if m.chip != self.chip:
            self._err("wrong_chip")
        if m.size > self.slot_size or m.size == 0:
            self._err("too_big")
        if _order(m.version) < _order(self.running) and "downgrade" not in flags:
            self._err("older_version")
        if m.dirty and "dirty" not in flags:
            self._err("dirty_image")
        self.sid, self.sender, self.manifest, self.wire, self.flags = sid, sender, m, wire, flags
        self.buf, self.error, self.requested = bytearray(), None, 0
        self.state = "receiving"
        self.last_progress = time.monotonic()
        self._publish_state()
        return "ready %d %d" % (self.chunk, self.window)

    def _commit(self, args):
        if not args or not args[0].isdigit():
            self._err("bad_args")
        if self.state != "received":
            self._err("not_ready")
        if int(args[0]) != self.sid:
            self._err("session_mismatch")
        mode = args[1] if len(args) > 1 else "now"
        if mode == "at":
            if not self.clock:
                self._err("no_clock")
            epoch = int(args[2])
            if epoch > time.time():
                self.commit_at = epoch
                self._publish_state()
                return "scheduled %d" % epoch
        self._verify()
        return "verifying"

    def _verify(self):
        self.state = "verifying"
        self._publish_state()
        data = bytes(self.buf)
        if self.tamper:
            data = data[:-1] + bytes([data[-1] ^ 1])
        if mf.sha256(data) != self.manifest.sha256:
            return self._fail("hash_mismatch")
        try:
            if image.chip_of(data) != self.chip:
                return self._fail("wrong_chip")
        except NmOtaError:
            return self._fail("flash_error")
        self.state = "rebooting"
        self.reboot_at = time.monotonic() + self.reboot_delay
        self._publish_state()

    def _boot_new(self):
        self.bus.publish(self.addr, "status", json.dumps({"name": self.label, "hardware": self.addr,
                                                          "online": False}), retain=True)
        # Like the engine: the reboot ends the session, and until probation confirms it the new
        # image is `pending` while `running` still names the last confirmed one.
        self.pending = self.manifest.version
        self.sid = None
        self.state, self.error = "probation", None
        self._publish_identity()
        self._publish_state()

    def rollback(self, reason):
        self.pending = ""
        self.state, self.last_result, self.reason = "rolled_back", "rolled_back", reason
        self._publish_state()
