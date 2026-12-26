"""The bytes of an NMNW session over TCP (spec/links/session.md and tcp.md). Shared by both ends."""
from __future__ import annotations

import hashlib
import hmac
import select
import socket
import struct
import time
from dataclasses import dataclass

from cryptography.exceptions import InvalidTag
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

PORT = 7411

CONNECT = 1
CHALLENGE = 2
AUTH = 3
CONNACK = 4
DISCONNECT = 5
PING = 6
PONG = 7
SUBSCRIBE = 8
UNSUBSCRIBE = 9
MESSAGE = 10
LAST_WILL = 11
ACK = 12
ERROR = 13
BUSY = 15  # 14 is reserved for FORWARD

AUTH_FAILED = 1
UNSUPPORTED_VERSION = 2
INVALID_SESSION = 3
INVALID_FRAME = 4
NOT_CONNECTED = 5
REJECTED = 6

ERROR_NAMES = {
    AUTH_FAILED: "AUTH_FAILED",
    UNSUPPORTED_VERSION: "UNSUPPORTED_VERSION",
    INVALID_SESSION: "INVALID_SESSION",
    INVALID_FRAME: "INVALID_FRAME",
    NOT_CONNECTED: "NOT_CONNECTED",
    REJECTED: "REJECTED",
}

# Why a gateway says goodbye (DISCONNECT) or refuses (BUSY).
UNSPECIFIED = 0
DOWNLINK_OFF = 1
RESTARTING = 2
STOPPING = 3
SESSIONS_FULL = 4

REASON_NAMES = {
    UNSPECIFIED: "UNSPECIFIED",
    DOWNLINK_OFF: "DOWNLINK_OFF",
    RESTARTING: "RESTARTING",
    STOPPING: "STOPPING",
    SESSIONS_FULL: "SESSIONS_FULL",
}
MAX_BUSY_WAIT = 30  # BUSY is not authenticated: it may delay, no more

HEADER = struct.Struct("<HBBHBBH")  # messageId, version, type, cid, frameIndex, totalFrames, dataLength
HEADER_SIZE = HEADER.size
COUNTER_SIZE = 4
TAG_SIZE = 16
SEAL_SIZE = COUNTER_SIZE + TAG_SIZE
PLAIN, SEALED = 0x00, 0x30  # high digit of the version byte
CAPABILITY_SEALED = 4
MAX_DATA = 8192
MAX_HANDSHAKE_LENGTH = 64
MAX_SESSION_LENGTH = HEADER_SIZE + MAX_DATA + SEAL_SIZE
MAX_TOPIC = 192  # with the nm/<namespace>/ prefix the gateway adds (TOP-2)
DEFAULT_ROOT = "nm"
MAX_SUBSCRIPTIONS = 128
MAX_COUNTER = 2**32
SILENT_HEARTBEATS = 4  # then the gateway ends the session
DEFAULT_HEARTBEAT_MS = 15000
AUTH_TIMEOUT = 5.0


class LinkError(Exception):
    """Anything that went wrong on the link."""


class ConnectionClosed(LinkError):
    """The other end closed the connection, or it broke."""


class LinkTimeout(LinkError):
    """The other end did not answer in time."""


class ProtocolError(LinkError):
    """The other end sent something the specification does not allow."""


class GatewayError(LinkError):
    """The gateway sent an ERROR frame."""

    def __init__(self, code: int):
        self.code = code
        super().__init__(f"gateway error {code} {ERROR_NAMES.get(code, 'unknown')}")


class AuthError(GatewayError):
    """The gateway refused the proof, or could not prove it holds the key."""

    def __init__(self, message: str = ""):
        self.code = AUTH_FAILED
        LinkError.__init__(self, message or "gateway refused the key (AUTH_FAILED)")


class GatewayGoodbye(ConnectionClosed):
    """The gateway ended the session on purpose. `retry_after` is in seconds."""

    def __init__(self, reason: int, retry_after: int):
        self.reason, self.retry_after = reason, retry_after
        super().__init__(f"gateway said goodbye: {REASON_NAMES.get(reason, 'UNSPECIFIED')}, "
                         f"retry after {retry_after} s")


class BusyError(GatewayError):
    """The gateway refused the connection and said how long to stay away."""

    def __init__(self, reason: int, retry_after: int):
        self.code = REJECTED
        self.reason, self.retry_after = reason, min(retry_after, MAX_BUSY_WAIT)
        LinkError.__init__(self, f"gateway is busy: {REASON_NAMES.get(reason, 'UNSPECIFIED')}, "
                                 f"retry after {retry_after} s")


@dataclass
class Frame:
    type: int
    message_id: int
    cid: int
    data: bytes = b""


def check_key(key: bytes) -> bytes:
    if not 16 <= len(key) <= 64:
        raise ValueError("the network key must be 16 to 64 bytes")
    return bytes(key)


def version_byte(namespace: str) -> int:
    """The NM protocol, low digit of the version byte."""
    return 1 if namespace else 0


def ns_tag(namespace: str) -> bytes:
    return hashlib.sha256(namespace.encode()).digest()[:4]


# --- handshake -------------------------------------------------------------

@dataclass(frozen=True)
class SessionSecrets:
    proof: bytes
    key_up: bytes
    key_down: bytes


def derive(key: bytes, namespace: str, client_id: bytes, gateway_id: bytes,
           client_nonce: bytes, gateway_nonce: bytes) -> SessionSecrets:
    """Nonces are the 8 bytes exactly as they travel (little-endian u64)."""
    name = namespace.encode()
    context = (bytes([len(name)]) + name) if name else b""
    context += client_id + gateway_id + client_nonce + gateway_nonce

    def digest(label: bytes) -> bytes:
        return hmac.new(key, label + context, hashlib.sha256).digest()

    return SessionSecrets(digest(b"NM-AUTH")[:16], digest(b"NM-UP"), digest(b"NM-DOWN"))


def connect_data(client_nonce: bytes, namespace: str, client_id: bytes,
                 capabilities: int = CAPABILITY_SEALED) -> bytes:
    tag = ns_tag(namespace) if namespace else b""
    return client_nonce + struct.pack("<H", capabilities) + tag + client_id


def challenge_data(gateway_nonce: bytes, gateway_id: bytes) -> bytes:
    return gateway_nonce + gateway_id


def connack_data(heartbeat_ms: int, capabilities: int = CAPABILITY_SEALED) -> bytes:
    return struct.pack("<HI", capabilities, heartbeat_ms)


def reason_data(reason: int, retry_after: int) -> bytes:
    """Data of BUSY and of the gateway's DISCONNECT."""
    return struct.pack("<BH", reason, retry_after)


def parse_reason(data: bytes) -> tuple[int, int]:
    if len(data) < 3:
        raise ProtocolError("expected a reason and a retry-after")
    return struct.unpack("<BH", data[:3])


# --- topics and messages -----------------------------------------------------

def message_data(topic: str, payload: bytes, retained: bool) -> bytes:
    """Data of MESSAGE and LAST_WILL. An empty topic is only valid in LAST_WILL."""
    name = topic.encode()
    return struct.pack("<BB", 1 if retained else 0, len(name)) + name + payload


def parse_message(data: bytes) -> tuple[str, bytes, bool]:
    if len(data) < 2:
        raise ProtocolError("message too short")
    flags, length = data[0], data[1]
    if len(data) < 2 + length:
        raise ProtocolError("topic runs past the end of the message")
    try:
        topic = data[2:2 + length].decode()
    except UnicodeDecodeError:
        raise ProtocolError("topic is not UTF-8") from None
    return topic, bytes(data[2 + length:]), bool(flags & 1)


def topic_limit(namespace: str, root: str = DEFAULT_ROOT) -> int:
    """Longest relative topic: <root>/<namespace>/<topic> must fit in 192 bytes."""
    return MAX_TOPIC - (len(f"{root}/{namespace}/".encode()) if namespace else 0)


def check_topic(topic: str, limit: int = MAX_TOPIC) -> str:
    """A topic that can be published: not empty, no wildcards, at most `limit` bytes."""
    if not topic or len(topic.encode()) > limit:
        raise ValueError(f"a topic here is 1 to {limit} bytes")
    if "+" in topic or "#" in topic or "\0" in topic:
        raise ValueError("a published topic has no wildcards")
    return topic


def check_filter(topic_filter: str) -> str:
    """A subscribe filter, with MQTT's + and # rules."""
    if not topic_filter or len(topic_filter.encode()) > MAX_TOPIC or "\0" in topic_filter:
        raise ValueError("a filter is 1 to 192 bytes")
    levels = topic_filter.split("/")
    for index, level in enumerate(levels):
        if "#" in level and (level != "#" or index != len(levels) - 1):
            raise ValueError("# must be the whole last level")
        if "+" in level and level != "+":
            raise ValueError("+ must be a whole level")
    return topic_filter


def topic_matches(topic_filter: str, topic: str) -> bool:
    wanted = topic_filter.split("/")
    levels = topic.split("/")
    if topic.startswith("$") and wanted[0] in ("+", "#"):
        return False
    for index, part in enumerate(wanted):
        if part == "#":
            return True
        if index >= len(levels) or (part != "+" and part != levels[index]):
            return False
    return len(wanted) == len(levels)


# --- frames ------------------------------------------------------------------

def encode_plain(frame: Frame, version: int) -> bytes:
    """A handshake frame: not encrypted."""
    head = HEADER.pack(frame.message_id, PLAIN | version, frame.type, frame.cid, 0, 1, len(frame.data))
    return struct.pack("<H", len(head) + len(frame.data)) + head + frame.data


class Cipher:
    """One direction of a session: AES-256-GCM with a counter that travels in each frame."""

    def __init__(self, key: bytes):
        self._aead = AESGCM(key)
        self.counter = 1

    def _nonce(self) -> bytes:
        if self.counter >= MAX_COUNTER:
            raise ConnectionClosed("counters used up; reconnect")
        return struct.pack("<I", self.counter) + bytes(8)

    def seal(self, frame: Frame, version: int) -> bytes:
        if len(frame.data) > MAX_DATA:
            raise ValueError("data is at most 8192 bytes")
        head = HEADER.pack(frame.message_id, SEALED | version, frame.type, frame.cid, 0, 1,
                           len(frame.data) + SEAL_SIZE)
        nonce = self._nonce()
        body = head + nonce[:COUNTER_SIZE] + self._aead.encrypt(nonce, frame.data, head)
        self.counter += 1
        return struct.pack("<H", len(body)) + body

    def open(self, head: bytes, body: bytes) -> bytes:
        """`body` is everything after the header. TCP keeps order, so only the next counter is right."""
        nonce = self._nonce()
        if len(body) < SEAL_SIZE or body[:COUNTER_SIZE] != nonce[:COUNTER_SIZE]:
            raise ProtocolError("frame out of order")
        try:
            data = self._aead.decrypt(nonce, body[COUNTER_SIZE:], head)
        except InvalidTag:
            raise ProtocolError("frame failed to decrypt") from None
        self.counter += 1
        return data


# --- reading -----------------------------------------------------------------

def read_exact(sock: socket.socket, count: int, deadline: float | None) -> bytes:
    """Reads `count` bytes before `deadline` (time.monotonic), without touching
    the socket timeout that senders on other threads rely on."""
    buffer = bytearray()
    while len(buffer) < count:
        wait = None
        if deadline is not None:
            wait = deadline - time.monotonic()
            if wait <= 0:
                raise LinkTimeout("timed out waiting for data")
        try:
            ready, _, _ = select.select([sock], [], [], wait)
            if not ready:
                raise LinkTimeout("timed out waiting for data")
            chunk = sock.recv(count - len(buffer))
        except (OSError, ValueError) as error:
            raise ConnectionClosed(f"connection broke: {error}") from None
        if not chunk:
            raise ConnectionClosed("connection closed by the other end")
        buffer += chunk
    return bytes(buffer)


def read_frame(sock: socket.socket, version: int, cipher: Cipher | None = None,
               deadline: float | None = None) -> Frame:
    """Reads one frame. With a cipher it is a session frame, without it a handshake one.

    The length is checked before anything else is read or allocated.
    """
    prefix = read_exact(sock, 2, deadline)
    length = struct.unpack("<H", prefix)[0]
    overhead = HEADER_SIZE + (SEAL_SIZE if cipher else 0)
    version |= SEALED if cipher else PLAIN
    limit = MAX_SESSION_LENGTH if cipher else MAX_HANDSHAKE_LENGTH
    if not overhead <= length <= limit:
        raise ProtocolError(f"frame length {length} is not allowed here")
    head = read_exact(sock, HEADER_SIZE, deadline)
    message_id, got_version, kind, cid, index, total, size = HEADER.unpack(head)
    if got_version != version:
        raise ProtocolError(f"version byte {got_version:#04x}, expected {version:#04x}")
    if index != 0 or total != 1:
        raise ProtocolError("TCP frames are never fragmented")
    if length != HEADER_SIZE + size:
        raise ProtocolError("length does not match the header")
    body = read_exact(sock, length - HEADER_SIZE, deadline)
    data = cipher.open(head, body) if cipher else body
    return Frame(kind, message_id, cid, data)


def send_bytes(sock: socket.socket, wire: bytes) -> None:
    try:
        sock.sendall(wire)
    except OSError as error:
        raise ConnectionClosed(f"send failed: {error}") from None


def shut(sock: socket.socket, how: int = socket.SHUT_RDWR) -> None:
    """Shuts a socket down; unblocks a thread that is reading it."""
    try:
        sock.shutdown(how)
    except OSError:
        pass
