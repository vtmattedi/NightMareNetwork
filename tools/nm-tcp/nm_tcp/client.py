"""The node side of the NMNW TCP link.

    client = Client("192.168.1.50", key, namespace="home")
    client.connect()
    client.subscribe("+/status", lambda message: print(message.topic, message.payload))
    client.publish("demo/hello", "hi")
    client.disconnect()

Topics are relative to the namespace. Callbacks run one at a time on their own
thread, so they may call publish() and subscribe().
"""
from __future__ import annotations

import logging
import os
import queue
import random
import socket
import struct
import threading
import time
from dataclasses import dataclass
from typing import Callable, Optional, Union

from . import protocol as p

log = logging.getLogger("nm_tcp.client")


@dataclass(frozen=True)
class Message:
    topic: str
    payload: bytes
    retained: bool = False

    @property
    def text(self) -> str:
        return self.payload.decode(errors="replace")


@dataclass(frozen=True)
class Will:
    topic: str
    payload: Union[bytes, str]
    retain: bool = True


Callback = Callable[[Message], None]


def _bytes(payload: Union[bytes, str]) -> bytes:
    return payload.encode() if isinstance(payload, str) else bytes(payload)


@dataclass
class Handshake:
    """An authenticated connection: what a session needs to send and receive."""
    sock: socket.socket
    version: int
    cid: int
    gateway_id: bytes
    heartbeat_ms: int
    up: p.Cipher
    down: p.Cipher
    next_message_id: int

    def send(self, kind: int, data: bytes = b"", message_id: Optional[int] = None) -> int:
        """Not thread safe; Client serialises calls."""
        if message_id is None:
            message_id = self.take_message_id()
        wire = self.up.seal(p.Frame(kind, message_id, self.cid, data), self.version)
        p.send_bytes(self.sock, wire)
        return message_id

    def take_message_id(self) -> int:
        message_id = self.next_message_id
        self.next_message_id = message_id % 0xFFFF + 1
        return message_id

    def receive(self, deadline: Optional[float] = None) -> p.Frame:
        frame = p.read_frame(self.sock, self.version, self.down, deadline)
        if frame.cid != self.cid:
            raise p.ProtocolError("frame carries another session's cid")
        return frame


def handshake(host: str, port: int, key: bytes, namespace: str, client_id: bytes,
              timeout: float = 10.0, nonce_source: Callable[[int], bytes] = os.urandom) -> Handshake:
    """Dials and authenticates. Raises AuthError if either side has the wrong key."""
    deadline = time.monotonic() + timeout
    try:
        sock = socket.create_connection((host, port), timeout=timeout)
    except OSError as error:
        raise p.ConnectionClosed(f"cannot connect to {host}:{port}: {error}") from None
    try:
        sock.settimeout(timeout)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        version = p.version_byte(namespace)
        nonce = nonce_source(8)
        p.send_bytes(sock, p.encode_plain(
            p.Frame(p.CONNECT, 1, 0, p.connect_data(nonce, namespace, client_id)), version))

        try:
            challenge = p.read_frame(sock, version, deadline=deadline)
        except p.ConnectionClosed:
            raise p.ConnectionClosed("the gateway closed the connection without an answer: "
                                     "another namespace, or it is restarting") from None
        if challenge.cid == 0:
            _check_refusal(challenge)
        if challenge.type != p.CHALLENGE or challenge.cid != 0 or len(challenge.data) != 14:
            raise p.ProtocolError("expected CHALLENGE")
        gateway_nonce, gateway_id = challenge.data[:8], challenge.data[8:]
        secrets = p.derive(key, namespace, client_id, gateway_id, nonce, gateway_nonce)
        p.send_bytes(sock, p.encode_plain(p.Frame(p.AUTH, 2, 0, secrets.proof), version))

        down = p.Cipher(secrets.key_down)
        ack = _read_connack(sock, version, down, deadline)
        if ack.type != p.CONNACK or ack.cid == 0 or len(ack.data) != 6:
            raise p.ProtocolError("expected CONNACK")
        capabilities, heartbeat_ms = struct.unpack("<HI", ack.data)
        if not capabilities & p.CAPABILITY_SEALED:
            raise p.ProtocolError("the gateway did not agree to encrypt")
        return Handshake(sock, version, ack.cid, gateway_id, heartbeat_ms,
                         p.Cipher(secrets.key_up), down, next_message_id=3)
    except BaseException:
        sock.close()
        raise


def _error(code: int) -> p.GatewayError:
    return p.AuthError() if code == p.AUTH_FAILED else p.GatewayError(code)


def _check_refusal(frame: p.Frame) -> None:
    """Raises if a frame of the handshake is an ERROR or BUSY."""
    if frame.type == p.ERROR and len(frame.data) == 1:
        raise _error(frame.data[0])
    if frame.type == p.BUSY:
        raise p.BusyError(*p.parse_reason(frame.data))


def _read_connack(sock: socket.socket, version: int, down: p.Cipher, deadline: float) -> p.Frame:
    """The answer to AUTH is an encrypted CONNACK, or an unencrypted ERROR or BUSY."""
    length = struct.unpack("<H", p.read_exact(sock, 2, deadline))[0]
    if not p.HEADER_SIZE <= length <= p.MAX_HANDSHAKE_LENGTH:
        raise p.ProtocolError(f"frame length {length} is not allowed here")
    rest = p.read_exact(sock, length, deadline)
    head, body = rest[:p.HEADER_SIZE], rest[p.HEADER_SIZE:]
    message_id, got_version, kind, cid, index, total, size = p.HEADER.unpack(head)
    if index != 0 or total != 1 or size != len(body):
        raise p.ProtocolError("bad header in the answer to AUTH")
    if got_version == p.PLAIN | version and cid == 0:
        _check_refusal(p.Frame(kind, message_id, cid, body))
    if got_version != p.SEALED | version:
        raise p.ProtocolError("expected CONNACK")
    try:
        data = down.open(head, body)
    except p.ProtocolError:
        raise p.AuthError("CONNACK did not decrypt: the gateway does not hold this key") from None
    return p.Frame(kind, message_id, cid, data)


class _Request:
    def __init__(self, expects: int):
        self.expects = expects
        self.done = threading.Event()
        self.error: Optional[p.LinkError] = None


class _Session:
    """One live connection and the thread that reads it."""

    def __init__(self, link: Handshake, on_message: Callback, ping_interval: float):
        self.link = link
        self.closed = threading.Event()
        self.started = time.monotonic()
        self.reason = ""
        self.retry_after = 0  # set by the gateway's goodbye
        self._on_message = on_message
        self._ping_interval = ping_interval
        self._send_lock = threading.Lock()
        self._pending: dict[int, _Request] = {}
        self._pending_lock = threading.Lock()
        threading.Thread(target=self._read, name="nm-tcp-read", daemon=True).start()
        threading.Thread(target=self._keepalive, name="nm-tcp-ping", daemon=True).start()

    def send(self, kind: int, data: bytes = b"") -> int:
        with self._send_lock:
            if self.closed.is_set():
                raise p.ConnectionClosed("not connected")
            try:
                return self.link.send(kind, data)
            except p.ConnectionClosed:
                p.shut(self.link.sock)
                raise

    def request(self, kind: int, data: bytes, timeout: float, expects: int = p.ACK) -> None:
        """Sends a frame and waits for the ACK or PONG that echoes its messageId."""
        pending = _Request(expects)
        with self._send_lock:
            if self.closed.is_set():
                raise p.ConnectionClosed("not connected")
            message_id = self.link.take_message_id()
            with self._pending_lock:
                self._pending[message_id] = pending
            try:
                self.link.send(kind, data, message_id)
            except p.ConnectionClosed:
                p.shut(self.link.sock)
                raise
        answered = pending.done.wait(timeout)
        with self._pending_lock:
            self._pending.pop(message_id, None)
        if not answered:
            raise p.LinkTimeout("the gateway did not answer")
        if pending.error:
            raise pending.error

    def _read(self) -> None:
        # A healthy gateway answers every ping, so silence this long means it is gone.
        patience = max(3 * self._ping_interval, 5.0)
        try:
            while True:
                frame = self.link.receive(time.monotonic() + patience)
                self._handle(frame)
        except p.LinkError as error:
            self.reason = str(error)
            if isinstance(error, p.GatewayGoodbye):
                self.retry_after = error.retry_after
        finally:
            self._finish()

    def _handle(self, frame: p.Frame) -> None:
        if frame.type == p.MESSAGE:
            topic, payload, retained = p.parse_message(frame.data)
            self._on_message(Message(topic, payload, retained))
        elif frame.type in (p.ACK, p.PONG):
            self._resolve(frame.message_id, frame.type, None)
        elif frame.type == p.ERROR:
            code = frame.data[0] if frame.data else 0
            error = _error(code)
            if not self._resolve(frame.message_id, None, error):
                log.warning("gateway reported error %s %s", code, p.ERROR_NAMES.get(code, ""))
            if code != p.REJECTED:  # every other error ends the session
                raise error
        elif frame.type == p.DISCONNECT:
            raise p.GatewayGoodbye(*p.parse_reason(frame.data))
        else:
            raise p.ProtocolError(f"unexpected frame type {frame.type}")

    def _resolve(self, message_id: int, kind: Optional[int], error: Optional[p.LinkError]) -> bool:
        with self._pending_lock:
            pending = self._pending.get(message_id)
            if pending is None or (kind is not None and kind != pending.expects):
                return False
            del self._pending[message_id]
        pending.error = error
        pending.done.set()
        return True

    def _keepalive(self) -> None:
        while not self.closed.wait(self._ping_interval):
            try:
                self.send(p.PING)
            except p.LinkError:
                return

    def _finish(self) -> None:
        p.shut(self.link.sock)
        with self._send_lock:
            self.closed.set()
            self.link.sock.close()
        with self._pending_lock:
            pending, self._pending = list(self._pending.values()), {}
        for request in pending:
            request.error = p.ConnectionClosed(self.reason or "connection closed")
            request.done.set()

    def disconnect(self, timeout: float) -> None:
        """DISCONNECT, then let the gateway close, so the frame is not lost to a reset."""
        try:
            self.send(p.DISCONNECT)
            p.shut(self.link.sock, socket.SHUT_WR)
        except p.LinkError:
            pass
        if not self.closed.wait(timeout):
            p.shut(self.link.sock)
            self.closed.wait(timeout)

    def drop(self) -> None:
        p.shut(self.link.sock)
        self.closed.wait(2)


class Client:
    def __init__(self, host: str, key: bytes, namespace: str = "", port: int = p.PORT,
                 client_id: Optional[bytes] = None, will: Optional[Will] = None,
                 reconnect: bool = True, timeout: float = 10.0,
                 ping_interval: Optional[float] = None,
                 backoff: tuple[float, float] = (1.0, 30.0),
                 on_connect: Optional[Callable[["Client"], None]] = None,
                 on_disconnect: Optional[Callable[[str], None]] = None,
                 nonce_source: Callable[[int], bytes] = os.urandom,
                 topic_root: str = p.DEFAULT_ROOT):
        """
        client_id: 6 bytes, the same across restarts for a real node. Random if omitted.
        reconnect: after a lost connection, retry with a doubling delay within `backoff`.
        ping_interval: seconds; by default the heartbeat the gateway asks for.
        topic_root: the gateway's root, which counts towards the 192 bytes of a topic.
        """
        self.host, self.port, self.namespace = host, port, namespace
        self._key = p.check_key(key)
        self.topic_limit = p.topic_limit(namespace, topic_root)
        self.client_id = bytes(client_id) if client_id is not None else os.urandom(6)
        if len(self.client_id) != 6:
            raise ValueError("client_id is 6 bytes")
        self.timeout = timeout
        self.reconnect = reconnect
        self.on_connect, self.on_disconnect = on_connect, on_disconnect
        self._ping_interval = ping_interval
        self._backoff = backoff
        self._nonce_source = nonce_source
        self._will = self._checked_will(will)
        self._subscriptions: dict[str, Callback] = {}
        self._lock = threading.Lock()
        self._session: Optional[_Session] = None
        self._connected = threading.Event()
        self._stopping = threading.Event()
        self._events: "queue.Queue" = queue.Queue()
        self._dispatcher: Optional[threading.Thread] = None
        self.gateway_id = b""
        self.heartbeat_ms = 0

    # --- connection ----------------------------------------------------------

    @property
    def connected(self) -> bool:
        session = self._session
        return self._connected.is_set() and session is not None and not session.closed.is_set()

    def connect(self) -> None:
        """Connects now and raises if that fails. Later drops are retried."""
        if self._session is not None:
            raise RuntimeError("already started")
        self._stopping.clear()
        self._events = queue.Queue()
        self._dispatcher = threading.Thread(target=self._dispatch, args=(self._events,),
                                            name="nm-tcp-callbacks", daemon=True)
        self._dispatcher.start()
        try:
            session = self._open()
        except BaseException:
            self._events.put(None)
            self._session = None
            raise
        threading.Thread(target=self._supervise, args=(session,),
                         name="nm-tcp-reconnect", daemon=True).start()

    def wait_connected(self, timeout: Optional[float] = None) -> bool:
        return self._connected.wait(timeout)

    def disconnect(self) -> None:
        """Leaves cleanly: the gateway discards the Last Will."""
        self._stop(lambda session: session.disconnect(min(self.timeout, 2.0)))

    def drop(self) -> None:
        """Cuts the connection without DISCONNECT, as a crash would. The will is published."""
        self._stop(lambda session: session.drop())

    def _stop(self, end: Callable[[_Session], None]) -> None:
        with self._lock:
            self._stopping.set()
            session, self._session = self._session, None
            self._connected.clear()
        if session is not None:
            end(session)
        self._events.put(None)
        if self._dispatcher and self._dispatcher is not threading.current_thread():
            self._dispatcher.join(2)

    def __enter__(self) -> "Client":
        self.connect()
        return self

    def __exit__(self, *_exc) -> None:
        self.disconnect()

    def _open(self) -> _Session:
        link = handshake(self.host, self.port, self._key, self.namespace, self.client_id,
                         self.timeout, self._nonce_source)
        interval = self._ping_interval or max(link.heartbeat_ms / 1000, 0.05)
        self.gateway_id, self.heartbeat_ms = link.gateway_id, link.heartbeat_ms
        events = self._events
        session = _Session(link, lambda message: events.put(("message", message)), interval)
        try:
            with self._lock:
                if self._stopping.is_set():
                    raise p.ConnectionClosed("stopped")
                self._session = session
                will = self._will
                filters = list(self._subscriptions)
            if will:
                session.request(p.LAST_WILL, self._will_data(will), self.timeout)
            for topic_filter in filters:
                try:
                    session.request(p.SUBSCRIBE, topic_filter.encode(), self.timeout)
                except p.GatewayError as error:
                    log.warning("gateway refused subscription %s: %s", topic_filter, error)
        except BaseException:
            session.drop()
            raise
        self._connected.set()
        events.put(("connect", None))
        return session

    def _supervise(self, session: _Session) -> None:
        low, high = self._backoff
        delay = low
        while True:
            session.closed.wait()
            if self._stopping.is_set():
                return
            self._connected.clear()
            self._events.put(("disconnect", session.reason))
            if not self.reconnect:
                return
            # A session that held for a while earns a fresh, short delay.
            if time.monotonic() - session.started > high:
                delay = low
            asked = session.retry_after  # the gateway said how long to stay away
            while True:
                if self._stopping.wait(max(asked, delay * random.uniform(0.75, 1.0))):
                    return
                delay = min(delay * 2, high)
                try:
                    session = self._open()
                    break
                except p.LinkError as error:
                    asked = error.retry_after if isinstance(error, p.BusyError) else 0
                    log.info("reconnect failed: %s", error)

    def _dispatch(self, events: "queue.Queue") -> None:
        while True:
            event = events.get()
            if event is None:
                return
            kind, value = event
            try:
                if kind == "message":
                    with self._lock:
                        matching = [callback for topic_filter, callback in self._subscriptions.items()
                                    if p.topic_matches(topic_filter, value.topic)]
                    for callback in matching:
                        callback(value)
                elif kind == "connect" and self.on_connect:
                    self.on_connect(self)
                elif kind == "disconnect" and self.on_disconnect:
                    self.on_disconnect(value)
            except Exception:  # a failing callback must not stop delivery
                log.exception("callback failed")

    def _live(self) -> _Session:
        session = self._session
        if session is None or session.closed.is_set():
            raise p.ConnectionClosed("not connected")
        return session

    # --- traffic -------------------------------------------------------------

    def publish(self, topic: str, payload: Union[bytes, str] = b"", retain: bool = False) -> None:
        """Sends once, like MQTT QoS 0. An empty retained payload clears the retained message."""
        data = p.message_data(p.check_topic(topic, self.topic_limit), _bytes(payload), retain)
        if len(data) > p.MAX_DATA:
            raise ValueError("topic and payload are at most 8190 bytes together")
        self._live().send(p.MESSAGE, data)

    def subscribe(self, topic_filter: str, callback: Callback) -> None:
        """Kept across reconnects. While disconnected it is sent on the next connect."""
        p.check_filter(topic_filter)
        with self._lock:
            known = topic_filter in self._subscriptions
            if not known and len(self._subscriptions) >= p.MAX_SUBSCRIPTIONS:
                raise ValueError("a session has at most 128 subscriptions")
            previous = self._subscriptions.get(topic_filter)
            # Registered first: retained messages may arrive before the ACK.
            self._subscriptions[topic_filter] = callback
            session = self._session
        if session is None or session.closed.is_set():
            return
        try:
            session.request(p.SUBSCRIBE, topic_filter.encode(), self.timeout)
        except p.GatewayError:
            with self._lock:
                if previous:
                    self._subscriptions[topic_filter] = previous
                else:
                    self._subscriptions.pop(topic_filter, None)
            raise

    def unsubscribe(self, topic_filter: str) -> None:
        with self._lock:
            self._subscriptions.pop(topic_filter, None)
            session = self._session
        if session is not None and not session.closed.is_set():
            session.request(p.UNSUBSCRIBE, topic_filter.encode(), self.timeout)

    def set_will(self, will: Optional[Will]) -> None:
        """Replaces the Last Will; None removes it."""
        will = self._checked_will(will)
        with self._lock:
            self._will = will
            session = self._session
        if session is not None and not session.closed.is_set():
            data = self._will_data(will) if will else p.message_data("", b"", False)
            session.request(p.LAST_WILL, data, self.timeout)

    def ping(self, timeout: Optional[float] = None) -> float:
        """Round trip in seconds. Also proves everything sent before it was received."""
        started = time.monotonic()
        self._live().request(p.PING, b"", timeout or self.timeout, expects=p.PONG)
        return time.monotonic() - started

    @staticmethod
    def _will_data(will: Will) -> bytes:
        return p.message_data(will.topic, _bytes(will.payload), will.retain)

    def _checked_will(self, will: Optional[Will]) -> Optional[Will]:
        if will:
            p.check_topic(will.topic, self.topic_limit)
            if len(self._will_data(will)) > p.MAX_DATA:
                raise ValueError("the will is too large")
        return will
