"""A fake gateway: the gateway side of spec/links/tcp.md, for testing without hardware.

It has no uplink and no ESP-NOW. What a real gateway would send upstream is
appended to `uplink`.

"""
from __future__ import annotations

import hmac
import logging
import os
import socket
import threading
import time
from typing import Callable, Optional

from . import protocol as p

log = logging.getLogger("nm_tcp.gateway")


class _Refused(Exception):
    def __init__(self, code: int, message_id: int):
        self.code, self.message_id = code, message_id


class _Session:
    def __init__(self, sock: socket.socket, version: int, client_id: bytes, cid: int,
                 secrets: p.SessionSecrets):
        self.sock = sock
        self.version = version
        self.client_id = client_id
        self.cid = cid
        self.up = p.Cipher(secrets.key_up)
        self.down = p.Cipher(secrets.key_down)
        self.filters: set[str] = set()
        self.will: Optional[tuple[str, bytes, bool]] = None
        self.next_message_id = 1
        self._send_lock = threading.Lock()

    def send(self, kind: int, data: bytes = b"", message_id: Optional[int] = None) -> None:
        with self._send_lock:
            if message_id is None:
                message_id = self.next_message_id
                self.next_message_id = message_id % 0xFFFF + 1
            wire = self.down.seal(p.Frame(kind, message_id, self.cid, data), self.version)
            p.send_bytes(self.sock, wire)

    def deliver(self, topic: str, payload: bytes, retained: bool) -> None:
        try:
            self.send(p.MESSAGE, p.message_data(topic, payload, retained))
        except p.LinkError:
            p.shut(self.sock)  # its own thread cleans up and publishes the will


class FakeGateway:
    def __init__(self, key: bytes, namespace: str = "", host: str = "127.0.0.1", port: int = 0,
                 gateway_id: Optional[bytes] = None, heartbeat_ms: int = p.DEFAULT_HEARTBEAT_MS,
                 auth_timeout: float = p.AUTH_TIMEOUT, max_sessions: int = 8,
                 max_subscriptions: int = p.MAX_SUBSCRIPTIONS,
                 nonce_source: Callable[[int], bytes] = os.urandom, first_cid: int = 1,
                 topic_root: str = p.DEFAULT_ROOT):
        self.key = p.check_key(key)
        self.namespace = namespace
        self.topic_limit = p.topic_limit(namespace, topic_root)
        self.host, self.port = host, port
        self.gateway_id = gateway_id or bytes([0x02]) + os.urandom(5)
        self.heartbeat_ms = heartbeat_ms
        self.auth_timeout = auth_timeout
        self.max_sessions = max_sessions
        self.max_subscriptions = max_subscriptions
        self.retained: dict[str, bytes] = {}
        self.uplink: list[tuple[str, bytes, bool]] = []
        self._nonce_source = nonce_source
        self._next_cid = first_cid
        self._sessions: dict[bytes, _Session] = {}
        self._sockets: set[socket.socket] = set()
        self._lock = threading.RLock()
        self._listener: Optional[socket.socket] = None
        self._running = False
        self.full_retry_after = 30

    # --- lifecycle -----------------------------------------------------------

    def start(self) -> "FakeGateway":
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        if os.name != "nt":  # on Windows this would let two servers share the port
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind((self.host, self.port))
        listener.listen(32)
        listener.settimeout(0.1)
        self.port = listener.getsockname()[1]
        self._listener = listener
        self._running = True
        self._thread = threading.Thread(target=self._accept, name="nm-gw-accept", daemon=True)
        self._thread.start()
        return self

    def stop(self) -> None:
        """Like pulling the plug: connections are cut and no wills are sent."""
        with self._lock:
            self._running = False
            self._sessions.clear()
            sockets = list(self._sockets)
        self._thread.join(2)
        for sock in sockets:
            p.shut(sock)
        deadline = time.monotonic() + 2
        while self._sockets and time.monotonic() < deadline:
            time.sleep(0.01)

    def goodbye(self, reason: int = p.DOWNLINK_OFF, retry_after: int = 10) -> None:
        """Closes the link on purpose: publishes every will, then tells each node."""
        with self._lock:
            self._running = False
            sessions = list(self._sessions.values())
            for session in sessions:
                will, session.will = session.will, None
                if will:
                    self._route(*will, source=session)
            self._sessions.clear()
        self._thread.join(2)
        for session in sessions:
            try:
                session.send(p.DISCONNECT, p.reason_data(reason, retry_after))
            except p.LinkError:
                pass
            p.shut(session.sock, socket.SHUT_WR)
        deadline = time.monotonic() + 1
        while self._sockets and time.monotonic() < deadline:
            time.sleep(0.01)
        self.stop()

    def __enter__(self) -> "FakeGateway":
        return self.start()

    def __exit__(self, *_exc) -> None:
        self.stop()

    @property
    def sessions(self) -> dict[bytes, _Session]:
        with self._lock:
            return dict(self._sessions)

    def _accept(self) -> None:
        assert self._listener
        while self._running:
            try:
                sock, address = self._listener.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with self._lock:
                self._sockets.add(sock)
            threading.Thread(target=self._serve, args=(sock, address), daemon=True).start()
        self._listener.close()

    # --- one connection ------------------------------------------------------

    def _serve(self, sock: socket.socket, address) -> None:
        session = None
        clean = False
        try:
            sock.settimeout(5)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            session = self._authenticate(sock)
            if session:
                log.info("%s connected as %s", address[0], session.client_id.hex())
                clean = self._run(session)
        except p.LinkError as error:
            log.info("%s dropped: %s", address[0], error)
        finally:
            if session:
                self._end(session, clean)
            p.shut(sock, socket.SHUT_WR)
            sock.close()
            with self._lock:
                self._sockets.discard(sock)

    def _authenticate(self, sock: socket.socket) -> Optional[_Session]:
        deadline = time.monotonic() + self.auth_timeout
        version = p.version_byte(self.namespace)

        def refuse(code: int, message_id: int) -> None:
            p.send_bytes(sock, p.encode_plain(p.Frame(p.ERROR, message_id, 0, bytes([code])), version))

        connect = p.read_frame(sock, version, deadline=deadline)
        tag = p.ns_tag(self.namespace) if self.namespace else b""
        if connect.type != p.CONNECT or connect.cid != 0 or len(connect.data) != 16 + len(tag):
            refuse(p.INVALID_FRAME, connect.message_id)
            return None
        client_nonce = connect.data[:8]
        client_id = connect.data[-6:]
        if connect.data[10:-6] != tag or not connect.data[8] & p.CAPABILITY_SEALED:
            return None  # another namespace, or it cannot encrypt: no answer
        gateway_nonce = self._nonce_source(8)
        p.send_bytes(sock, p.encode_plain(p.Frame(
            p.CHALLENGE, connect.message_id, 0,
            p.challenge_data(gateway_nonce, self.gateway_id)), version))

        auth = p.read_frame(sock, version, deadline=deadline)
        if auth.type != p.AUTH or auth.cid != 0 or len(auth.data) != 16:
            refuse(p.INVALID_FRAME, auth.message_id)
            return None
        secrets = p.derive(self.key, self.namespace, client_id, self.gateway_id,
                           client_nonce, gateway_nonce)
        if not hmac.compare_digest(auth.data, secrets.proof):
            refuse(p.AUTH_FAILED, auth.message_id)
            return None

        with self._lock:
            old = self._sessions.get(client_id)
            if old is None and len(self._sessions) >= self.max_sessions:
                p.send_bytes(sock, p.encode_plain(p.Frame(
                    p.BUSY, auth.message_id, 0,
                    p.reason_data(p.SESSIONS_FULL, self.full_retry_after)), version))
                return None
            if old is not None:
                old.will = None  # replaced, not lost
                del self._sessions[client_id]
                p.shut(old.sock)
            session = _Session(sock, version, client_id, self._take_cid(), secrets)
            # Under the lock, so nothing can be delivered before CONNACK.
            session.send(p.CONNACK, p.connack_data(self.heartbeat_ms), auth.message_id)
            self._sessions[client_id] = session
        return session

    def _take_cid(self) -> int:
        used = {session.cid for session in self._sessions.values()}
        while True:
            cid = self._next_cid
            self._next_cid = cid % 0xFFFF + 1
            if cid not in used:
                return cid

    def _run(self, session: _Session) -> bool:
        """Serves frames until the session ends. True if it ended with DISCONNECT."""
        silence = p.SILENT_HEARTBEATS * self.heartbeat_ms / 1000
        while True:
            frame = p.read_frame(session.sock, session.version, session.up,
                                 time.monotonic() + silence)
            if frame.cid != session.cid:
                session.send(p.ERROR, bytes([p.INVALID_SESSION]), frame.message_id)
                raise p.ProtocolError("wrong cid")
            if frame.type == p.DISCONNECT:
                return True
            try:
                self._handle(session, frame)
            except _Refused as refused:
                session.send(p.ERROR, bytes([refused.code]), refused.message_id)

    def _handle(self, session: _Session, frame: p.Frame) -> None:
        def reject() -> _Refused:
            return _Refused(p.REJECTED, frame.message_id)

        if frame.type == p.PING:
            session.send(p.PONG, b"", frame.message_id)
        elif frame.type in (p.SUBSCRIBE, p.UNSUBSCRIBE):
            try:
                topic_filter = p.check_filter(frame.data.decode())
            except ValueError:
                raise reject() from None
            with self._lock:  # no live message may overtake the replay
                if frame.type == p.UNSUBSCRIBE:
                    session.filters.discard(topic_filter)
                    session.send(p.ACK, b"", frame.message_id)
                    return
                if topic_filter not in session.filters and len(session.filters) >= self.max_subscriptions:
                    raise reject()
                session.filters.add(topic_filter)
                session.send(p.ACK, b"", frame.message_id)
                for topic, payload in list(self.retained.items()):
                    if p.topic_matches(topic_filter, topic):
                        session.deliver(topic, payload, True)
        elif frame.type == p.LAST_WILL:
            topic, payload, retained = p.parse_message(frame.data)
            if topic:
                try:
                    p.check_topic(topic, self.topic_limit)
                except ValueError:
                    raise reject() from None
            session.will = (topic, payload, retained) if topic else None
            session.send(p.ACK, b"", frame.message_id)
        elif frame.type == p.MESSAGE:
            topic, payload, retained = p.parse_message(frame.data)
            if len(topic.encode()) > self.topic_limit:
                log.info("dropped a publish: topic too long with the prefix")
                return
            try:
                p.check_topic(topic)
            except ValueError:
                raise reject() from None
            self._route(topic, payload, retained, session)
        else:
            session.send(p.ERROR, bytes([p.INVALID_FRAME]), frame.message_id)
            raise p.ProtocolError(f"unexpected frame type {frame.type}")

    def _end(self, session: _Session, clean: bool) -> None:
        with self._lock:
            if self._sessions.get(session.client_id) is not session:
                return  # replaced, or the gateway stopped
            del self._sessions[session.client_id]
            if session.will and not clean:
                self._route(*session.will, source=session)

    # --- routing -------------------------------------------------------------

    def publish(self, topic: str, payload: bytes, retain: bool = False) -> None:
        """A message arriving from another ingress, such as the uplink."""
        self._route(p.check_topic(topic, self.topic_limit), payload, retain, None)

    def _route(self, topic: str, payload: bytes, retained: bool, source: Optional[_Session]) -> None:
        with self._lock:
            if retained:
                if payload:
                    self.retained[topic] = payload
                else:
                    self.retained.pop(topic, None)
            if source is not None:
                self.uplink.append((topic, payload, retained))
            for session in list(self._sessions.values()):
                if session is not source and any(p.topic_matches(f, topic) for f in session.filters):
                    session.deliver(topic, payload, False)
