"""The device side of the serial transport for tests: a FakeReceiver behind an in-memory port.

`SerialBoard` plays the console. Bytes written by the tool are split into lines; `OTA DATA` lines are
checked the way the firmware's Ota::parseDataLine does (field syntax, canonical base64, CRC) and
become ota/data frames for the receiver, every other line becomes a console command. What the
receiver publishes comes back as the console would print it: `@ota need` / `@ota state` lines,
command replies, and log lines mixed in between. The receiver itself is the MQTT one, unchanged.
"""
import base64
import binascii
import queue
import re
import struct
import threading
import time
import zlib

from fake_receiver import FakeReceiver

LOG = "[\x1b[90m%d\x1b[0m] [\x1b[1;32mINFO\x1b[0m] [OTA] %s\n"


class FakePort:
    """read()/write()/close() like pyserial; `drop()` makes it fail like a vanished USB device."""

    def __init__(self):
        self._rx = queue.Queue()            # bytes board -> tool
        self.written = []                   # every write() the tool made
        self._on_write = None
        self._lost_until = 0.0
        self.closed = False
        self.opens = 0

    def read(self, n=1):
        if time.monotonic() < self._lost_until or self.closed:
            time.sleep(0.02)
            raise OSError("port vanished")
        try:
            return self._rx.get(timeout=0.05)
        except queue.Empty:
            return b""

    def write(self, data):
        if time.monotonic() < self._lost_until or self.closed:
            raise OSError("port vanished")
        self.written.append(bytes(data))
        self._on_write(bytes(data))
        return len(data)

    def flush(self):
        pass

    def close(self):
        self.closed = True

    def reopen(self):
        self.opens += 1
        self.closed = False
        return self

    def drop(self, seconds):
        self._lost_until = time.monotonic() + seconds

    def feed(self, data):                   # board -> tool
        self._rx.put(data)


class SerialBoard:
    """Wires a FakeReceiver to a FakePort. `opener` is what SerialLink calls to (re)open the port."""

    def __init__(self, port=None, noise=True, boot_gap=0.6):
        self.port = port or FakePort()
        self.noise = noise
        self.boot_gap = boot_gap            # how long the port is gone while the board reboots
        self.reconnects = 0                 # attribute the receiver reads from its bus
        self.receiver = None
        self.data_errors = []               # error codes answered to bad OTA DATA lines
        self.lines_seen = []                # every complete line the tool sent
        self.max_line = 0
        self._buf = b""
        self._wlock = threading.Lock()      # one write to the "console" at a time, like ConsoleOut
        self._q = None
        self._log_n = 0
        self.port._on_write = self._from_tool

    def opener(self):
        return self.port.reopen()

    # ------------------------------------------------------------------ the bus the receiver sees
    def subscribe(self, filt, q=None):
        self._q = q
        return None

    def unsubscribe(self, sub):
        pass

    def publish(self, device, rel, payload, qos=1, retain=False):
        text = payload.decode("utf-8") if isinstance(payload, bytes) else payload
        if rel == "ota/need":
            self._print("@ota need " + text)
        elif rel == "ota/state":
            self._print("@ota state " + text)
        elif rel.startswith("console/controlled/") and rel.endswith("/out"):
            self._print(text)
        elif rel == "status" and '"online": false' in text:
            self.port.drop(self.boot_gap)   # the USB device disappears while the board reboots
        # identity (status online, info) has no serial equivalent

    def _print(self, line):
        if time.monotonic() < self.port._lost_until:
            return                          # nobody is listening: the board's output is lost
        with self._wlock:
            if self.noise:
                self._log_n += 1
                if self._log_n % 3 == 0:    # a log line between machine lines, each written whole
                    self.port.feed((LOG % (self._log_n, "heap ok")).encode())
            self.port.feed((line + "\r\n").encode())

    # ------------------------------------------------------------------ tool -> board
    def _from_tool(self, data):
        self._buf += data
        while b"\n" in self._buf:
            raw, self._buf = self._buf.split(b"\n", 1)
            line = raw.decode("utf-8", "replace").strip()
            if not line:
                continue
            self.lines_seen.append(line)
            self.max_line = max(self.max_line, len(line))
            if re.match(r"(?i)ota\s+data\b", line):
                self._data_line(line)
            else:
                self._q.put(("%s/console/controlled/serial/in" % self.receiver.addr, line.encode(), False))

    def _data_line(self, line):
        """Ota::parseDataLine: the same checks, the same error codes; a good chunk gets no reply."""
        def err(code):
            self.data_errors.append(code)
            self._print("error " + code)

        if len(line) > 768:
            return err("line_too_long")
        w = line.split()
        if len(w) != 6:
            return err("bad_args")
        if not (w[2].isdigit() and 0 < int(w[2]) < 2 ** 32):
            return err("bad_sid")
        if not (w[3].isdigit() and int(w[3]) < 2 ** 32):
            return err("bad_offset")
        if not re.fullmatch(r"[0-9a-fA-F]{8}", w[4]):
            return err("bad_crc_field")
        try:
            data = base64.b64decode(w[5], validate=True)
            if base64.b64encode(data).decode() != w[5] or not data:
                raise ValueError
        except (binascii.Error, ValueError):
            return err("bad_base64")
        crc = int(w[4], 16)
        if zlib.crc32(data) & 0xFFFFFFFF != crc:
            return err("bad_crc")
        frame = b"NO" + bytes([1]) + struct.pack("<III", int(w[2]), int(w[3]), crc) + data
        self._q.put(("%s/ota/data" % self.receiver.addr, frame, False))


def make_board(trusted, address="Esp32-nm-aabbcc01", label="bench", **kw):
    """A started FakeReceiver on a serial board. Returns the SerialBoard (`.receiver`, `.port`)."""
    noise = kw.pop("noise", True)
    boot_gap = kw.pop("boot_gap", 0.6)
    board = SerialBoard(noise=noise, boot_gap=boot_gap)
    kw.setdefault("chunk", 512)
    kw.setdefault("retry", 0.5)
    kw["trusted"] = trusted
    r = FakeReceiver(board, address, label, **kw)
    board.receiver = r
    r.start()
    return board
