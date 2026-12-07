"""The serial console as an OTA transport (docs/architecture/ota.md, "Serial transport").

The console carries three kinds of lines in one stream: log output, command replies, and the
machine lines the OTA service writes (`@ota need {...}`, `@ota state {...}`). A reader thread
splits the stream and sorts the lines:

  * `@ota need|state <json>`  -> `events`, as ("<name>/ota/need", payload, False), the same shape the
                                  MQTT bus delivers, so the sender's transfer logic is shared
  * log lines (`[stamp] [LEVEL] ...`) -> dropped
  * everything else           -> `replies`, the answer to the command that was just sent

The port is anything with read(n) (returns b"" on timeout), write(data), close(); pyserial's
Serial qualifies. `opener` is called again to reopen it when it disappears (a USB-CDC board
vanishes while it reboots).
"""
import base64
import queue
import re
import threading
import time
import zlib

from .errors import NmOtaError

LOG_LINE = re.compile(r"^\[[^\]]*\]\s*\[(ERROR|WARNING|INFO|DEBUG|TRACE)\]")
ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
MAX_LINE = 768          # Ota::MaxDataLine on the board


def open_port(name, baud=115200):
    """Open a real port. DTR and RTS are held low before opening: toggling them resets most boards."""
    try:
        import serial
    except ImportError:
        raise NmOtaError("pyserial is not installed (pip install pyserial)")
    try:
        port = serial.Serial()
        port.port, port.baudrate, port.timeout = name, baud, 0.1
        port.write_timeout = 10
        port.dtr = False
        port.rts = False
        port.open()
        return port
    except (OSError, serial.SerialException) as e:
        raise NmOtaError("cannot open %s: %s" % (name, e))


def data_line(sid, offset, data):
    """`OTA DATA <sid> <offset> <crc32-hex> <base64>`; the same text Ota::parseDataLine takes."""
    line = "OTA DATA %d %d %08x %s" % (sid, offset, zlib.crc32(data) & 0xFFFFFFFF,
                                      base64.b64encode(data).decode("ascii"))
    if len(line) > MAX_LINE:
        raise NmOtaError("a chunk of %d bytes makes a %d character line; the board accepts %d" % (
            len(data), len(line), MAX_LINE))
    return line


class SerialLink:
    def __init__(self, name, baud=115200, opener=None, reopen_timeout=30.0):
        self.name = name
        self.address = name
        self._opener = opener or (lambda: open_port(name, baud))
        self.reopen_timeout = reopen_timeout
        self.events = queue.Queue()
        self.replies = queue.Queue()
        self.reconnects = 0                 # grows each time the port had to be reopened
        self.error = None                   # why the port could not be reopened
        self.verbose = None                 # callable(str) for the lines that are neither machine nor log
        self._port = self._opener()
        self._wlock = threading.Lock()
        self._cmd_lock = threading.Lock()
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._read_loop, daemon=True)
        self._thread.start()

    # ------------------------------------------------------------------ lifecycle
    def close(self):
        self._stop.set()
        self._thread.join(3)
        try:
            self._port.close()
        except Exception:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    # ------------------------------------------------------------------ reader
    def _read_loop(self):
        buf = b""
        while not self._stop.is_set():
            try:
                chunk = self._port.read(512)
            except (OSError, ValueError):
                buf = b""
                if not self._reopen():
                    return
                continue
            if not chunk:
                continue
            buf += chunk
            while True:
                i = buf.find(b"\n")
                if i < 0:
                    break
                line, buf = buf[:i], buf[i + 1:]
                self._line(line.decode("utf-8", "replace").rstrip("\r"))
            if len(buf) > 4096:             # no newline for a long time: noise, not a line
                buf = b""

    def _reopen(self):
        end = time.monotonic() + self.reopen_timeout
        try:
            self._port.close()
        except Exception:
            pass
        while not self._stop.is_set() and time.monotonic() < end:
            try:
                port = self._opener()
            except (NmOtaError, OSError) as e:
                self.error = str(e)
                time.sleep(0.3)
                continue
            with self._wlock:
                self._port = port
            self.reconnects += 1
            self.error = None
            return True
        if not self._stop.is_set():
            self.error = self.error or "the port did not come back"
        return False

    def _line(self, text):
        text = ANSI.sub("", text).strip()
        if not text:
            return
        if text.startswith("@ota "):
            kind, _, payload = text[5:].partition(" ")
            if kind in ("need", "state"):
                self.events.put(("%s/ota/%s" % (self.name, kind), payload.encode("utf-8"), False))
            return
        if LOG_LINE.match(text):
            return
        if self.verbose:
            self.verbose(text)
        self.replies.put(text)

    def events_drain(self):
        """Forget machine lines from before the command that is about to be sent."""
        while True:
            try:
                self.events.get_nowait()
            except queue.Empty:
                return

    # ------------------------------------------------------------------ writing
    def write_line(self, line):
        data = (line + "\n").encode("utf-8")
        with self._wlock:
            try:
                self._port.write(data)
                flush = getattr(self._port, "flush", None)
                if flush:
                    flush()
            except (OSError, ValueError) as e:
                raise NmOtaError("cannot write to %s: %s" % (self.name, e))

    def send_chunk(self, sid, offset, data):
        self.write_line(data_line(sid, offset, data))

    def command(self, line, timeout=10.0, expect=None):
        """Send a console command and return the reply line. `error <code>` replies raise.

        `expect` is a tuple of prefixes the real reply starts with (`("{",)` for a JSON document). A
        line that starts with none of them is not the reply: a log line the console reply tore in two
        ("ture: 43.8 C") lands in the same stream, so it is skipped."""
        with self._cmd_lock:
            end = time.monotonic() + timeout
            while True:                      # a reply to something earlier, or an `error` to a chunk
                try:
                    self.replies.get_nowait()
                except queue.Empty:
                    break
            self.write_line("")              # end a half-typed line the board may still hold
            self.write_line(line)
            while True:
                left = end - time.monotonic()
                if left <= 0:
                    raise NmOtaError("no reply on %s within %.0f s (wrong port or baud rate, or no OTA support "
                                     "in the firmware?)" % (self.name, timeout))
                try:
                    text = self.replies.get(timeout=min(left, 0.5))
                except queue.Empty:
                    if self.error:
                        raise NmOtaError("serial port %s lost: %s" % (self.name, self.error))
                    continue
                if expect and not text.startswith(tuple(expect) + ("error ", "Parse error", "Usage:"))                         and "unrecognized" not in text:
                    continue
                return self._interpret(text)

    @staticmethod
    def _interpret(text):
        from .errors import from_code
        if text.startswith("error "):
            words = text[6:].split()
            raise from_code(words[0] if words else "unknown")
        if "unrecognized" in text or text.startswith("Parse error") or text.startswith("Usage:"):
            raise NmOtaError("the board does not understand the OTA command (%s); is NM_ENABLE_OTA_STREAM "
                             "built in?" % text, code="unavailable")
        return text
