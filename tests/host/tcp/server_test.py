#!/usr/bin/env python3
"""Behaviour test of the gateway's TCP server, over real sockets.

    python3 server_test.py <path to the server_main binary>

The client here is written from spec/links/session.md and tcp.md, not from the C++ codec.
Needs the `cryptography` package.
"""
import hashlib
import hmac
import os
import signal
import socket
import struct
import subprocess
import sys
import time

from cryptography.hazmat.primitives.ciphers.aead import AESGCM

KEY = b"host-test-network-key-32-bytes!!"
NAMESPACE = b"home"

CONNECT, CHALLENGE, AUTH, CONNACK, DISCONNECT, PING, PONG = 1, 2, 3, 4, 5, 6, 7
SUBSCRIBE, UNSUBSCRIBE, MESSAGE, LAST_WILL, ACK, ERROR = 8, 9, 10, 11, 12, 13
BUSY = 15
DOWNLINK_OFF, SESSIONS_FULL = 1, 4
AUTH_FAILED, INVALID_SESSION, INVALID_FRAME, REJECTED = 1, 3, 4, 6
LONGEST = 192 - len("nm/home/")  # a topic must still fit with the prefix


class Closed(Exception):
    pass


class Refused(Exception):
    def __init__(self, code, busy=None):
        super().__init__("ERROR %s" % code)
        self.code = code
        self.busy = busy  # (reason, retry after); the code is then None


def header(kind, message_id, cid, size, version=0x01):
    return struct.pack("<HBBHBBH", message_id, version, kind, cid, 0, 1, size)


def parse_busy(body, message_id):
    echoed, version, kind, cid, _, _, size = struct.unpack("<HBBHBBH", body[:10])
    assert (version >> 4, kind, cid, size, echoed) == (0, BUSY, 0, 3, message_id), body
    return struct.unpack("<BH", body[10:])


class Raw:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)

    def read(self, count, timeout=5.0):
        data = b""
        self.sock.settimeout(timeout)
        while len(data) < count:
            try:
                part = self.sock.recv(count - len(data))
            except ConnectionError:
                raise Closed()
            if not part:
                raise Closed()
            data += part
        return data

    def frame(self, timeout=5.0):
        prefix = self.read(2, timeout)
        return prefix, self.read(struct.unpack("<H", prefix)[0], timeout)

    def busy(self, message_id):
        """The next frame, which must be a BUSY."""
        _, body = self.frame(2)
        return parse_busy(body, message_id)

    def write(self, data):
        try:
            self.sock.sendall(data)
        except ConnectionError:
            raise Closed()

    def closed_within(self, seconds):
        """True once the server closes; frames that arrive first are discarded."""
        deadline = time.time() + seconds
        try:
            while time.time() < deadline:
                self.sock.settimeout(max(0.05, deadline - time.time()))
                if not self.sock.recv(4096):
                    return True
        except socket.timeout:
            return False
        except ConnectionError:
            return True
        return False

    def close(self):
        self.sock.close()


class Node(Raw):
    def __init__(self, port, client_id=None, key=KEY, namespace=NAMESPACE, capabilities=4):
        super().__init__(port)
        self.client_id = client_id or os.urandom(6)
        self.version = 1 if namespace else 0  # NM protocol; encrypted frames add 0x30
        self.sent = self.received = 1
        self.next_id = 0
        self.cid = 0
        self.inbox = []
        nonce = os.urandom(8)
        tag = hashlib.sha256(namespace).digest()[:4] if namespace else b""
        message_id = self.plain(CONNECT, nonce + struct.pack("<H", capabilities) + tag + self.client_id)
        kind, echoed, _, data = self.read_plain()
        assert echoed == message_id
        if kind == ERROR:
            assert self.closed_within(2)
            raise Refused(data[0])
        assert kind == CHALLENGE and len(data) == 14, (kind, data)
        gateway_nonce, gateway_id = data[:8], data[8:]
        context = (bytes([len(namespace)]) + namespace if namespace else b"")
        context += self.client_id + gateway_id + nonce + gateway_nonce

        def digest(label):
            return hmac.new(key, label + context, hashlib.sha256).digest()

        self.up = AESGCM(digest(b"NM-UP"))
        self.down = AESGCM(digest(b"NM-DOWN"))
        message_id = self.plain(AUTH, digest(b"NM-AUTH")[:16])
        _, body = self.frame()
        if body[2] >> 4 == 0:  # not encrypted: refused
            assert struct.unpack("<H", body[:2])[0] == message_id and body[4:6] == bytes(2)
            assert self.closed_within(2)
            if body[3] == BUSY:
                raise Refused(None, parse_busy(body, message_id))
            assert body[3] == ERROR and len(body) == 11, body
            raise Refused(body[10])
        kind, echoed, cid, data = self.open(body)
        assert kind == CONNACK and echoed == message_id and cid != 0
        self.cid = cid
        capabilities, self.heartbeat_ms = struct.unpack("<HI", data)
        assert capabilities == 4

    def plain(self, kind, data):
        self.next_id += 1
        body = header(kind, self.next_id, 0, len(data), self.version) + data
        self.write(struct.pack("<H", len(body)) + body)
        return self.next_id

    def read_plain(self):
        _, body = self.frame()
        message_id, version, kind, cid, index, total, size = struct.unpack("<HBBHBBH", body[:10])
        assert version == self.version and (index, total) == (0, 1) and size == len(body) - 10
        return kind, message_id, cid, body[10:]

    def seal(self, kind, data, cid=None):
        self.next_id += 1
        counter = struct.pack("<I", self.sent)
        self.sent += 1
        head = header(kind, self.next_id, self.cid if cid is None else cid, 4 + len(data) + 16, 0x30 | self.version)
        body = head + counter + self.up.encrypt(counter + bytes(8), data, head)
        return struct.pack("<H", len(body)) + body

    def send(self, kind, data=b"", cid=None):
        self.write(self.seal(kind, data, cid))
        return self.next_id

    def open(self, body):
        head, counter, boxed = body[:10], body[10:14], body[14:]
        message_id, version, kind, cid, index, total, size = struct.unpack("<HBBHBBH", head)
        assert version == 0x30 | self.version and (index, total) == (0, 1) and size == len(body) - 10
        assert counter == struct.pack("<I", self.received)
        self.received += 1
        return kind, message_id, cid, self.down.decrypt(counter + bytes(8), boxed, head)

    def next_frame(self, timeout=5.0):
        kind, message_id, cid, data = self.open(self.frame(timeout)[1])
        assert cid == self.cid
        return kind, message_id, data

    def reply_to(self, message_id):
        """The ACK/ERROR/PONG for a request; messages met on the way are kept."""
        while True:
            kind, echoed, data = self.next_frame()
            if kind == MESSAGE:
                self.inbox.append(parse(data))
                continue
            assert echoed == message_id, (kind, echoed, message_id)
            return kind, data

    def expect_fatal(self, kind, data, code, cid=None):
        """An ERROR echoing the request, and then the connection closes."""
        got, body = self.reply_to(self.send(kind, data, cid))
        assert got == ERROR and body == bytes([code]), (got, body)
        assert self.closed_within(2)
        self.close()

    def expect_ack(self, kind, data):
        got, body = self.reply_to(self.send(kind, data))
        if got == ERROR:
            raise Refused(body[0])
        assert got == ACK

    def subscribe(self, topic):
        self.expect_ack(SUBSCRIBE, topic.encode())

    def unsubscribe(self, topic):
        self.expect_ack(UNSUBSCRIBE, topic.encode())

    def publish(self, topic, payload=b"", retained=False):
        self.send(MESSAGE, message(topic, payload, retained))

    def will(self, topic, payload=b"gone", retained=False):
        self.expect_ack(LAST_WILL, message(topic, payload, retained))

    def ping(self):
        kind, _ = self.reply_to(self.send(PING))
        assert kind == PONG

    def receive(self, timeout=5.0):
        if self.inbox:
            return self.inbox.pop(0)
        kind, _, data = self.next_frame(timeout)
        assert kind == MESSAGE, (kind, data)
        return parse(data)

    def silent(self, seconds=0.3):
        """Nothing is waiting: a ping comes straight back with nothing before it."""
        time.sleep(seconds)
        self.ping()
        return not self.inbox

    def disconnect(self):
        self.send(DISCONNECT)
        assert self.closed_within(2)
        self.close()


def message(topic, payload, retained):
    raw = topic.encode()
    return struct.pack("<BB", 1 if retained else 0, len(raw)) + raw + payload


def parse(data):
    flags, length = data[0], data[1]
    return data[2:2 + length].decode(), data[2 + length:], bool(flags & 1)


def refused(code, action):
    try:
        action()
    except Refused as error:
        assert error.code == code, error.code
        return
    raise AssertionError("not refused")


# --- Tests -------------------------------------------------------------------

def test_handshake_and_ping(port):
    node = Node(port)
    assert node.heartbeat_ms == 1500
    node.ping()
    node.disconnect()


def test_wrong_key(port):
    refused(AUTH_FAILED, lambda: Node(port, key=b"x" * 32))


def test_wrong_namespace_and_version(port):
    # Another namespace, or a node that cannot encrypt, gets no answer at all.
    for options in ({"namespace": b"other"}, {"capabilities": 0}):
        try:
            Node(port, **options)
            raise AssertionError("not refused")
        except Closed:
            pass
    # No namespace means protocol 0: the version byte is wrong, so no reply.
    try:
        Node(port, namespace=b"")
    except Closed:
        return
    raise AssertionError("accepted protocol 0")


def test_publish_subscribe_no_echo(port):
    a, b = Node(port), Node(port)
    a.subscribe("t1/#")
    b.subscribe("t1/+/value")
    a.publish("t1/x/value", b"from a")
    assert b.receive() == ("t1/x/value", b"from a", False)
    assert a.silent(), "echoed to the sender"
    b.publish("t1/x/value", b"from b")
    assert a.receive() == ("t1/x/value", b"from b", False)
    b.publish("t1/x/other", b"only #")
    assert a.receive()[0] == "t1/x/other"
    assert b.silent()
    a.unsubscribe("t1/#")
    a.unsubscribe("never/was")
    b.publish("t1/x/value", b"unheard")
    assert a.silent()
    a.disconnect()
    b.disconnect()


def test_one_copy_with_overlapping_filters(port):
    a, b = Node(port), Node(port)
    b.subscribe("t2/#")
    b.subscribe("t2/x")
    a.publish("t2/x", b"1")
    assert b.receive()[1] == b"1"
    assert b.silent()
    a.disconnect()
    b.disconnect()


def test_retained(port):
    a = Node(port)
    long_topic = "t3/" + "L" * (LONGEST - 3)
    a.publish("t3/a/state", b"1", retained=True)
    a.publish("t3/b/state", b"2", retained=True)
    a.publish(long_topic, b"long", retained=True)
    a.publish("t3/c/state", b"not kept")
    # One byte too long for the broker: dropped, silently.
    a.publish(long_topic + "x", b"too long", retained=True)
    a.ping()
    assert not a.inbox
    b = Node(port)
    b.subscribe("t3/#")
    got = sorted(b.receive() for _ in range(3))
    assert got == sorted([("t3/a/state", b"1", True), ("t3/b/state", b"2", True), (long_topic, b"long", True)])
    assert b.silent()
    # Forwarded live, the retained flag is clear.
    a.publish("t3/a/state", b"3", retained=True)
    assert b.receive() == ("t3/a/state", b"3", False)
    # Subscribing again replays: ACK first (expect_ack saw no message before it).
    b.inbox.clear()
    b.expect_ack(SUBSCRIBE, b"t3/a/state")
    assert not b.inbox
    assert b.receive() == ("t3/a/state", b"3", True)
    for topic in ("t3/a/state", "t3/b/state", long_topic):
        a.publish(topic, b"", retained=True)
        assert b.receive() == (topic, b"", False)
    c = Node(port)
    c.subscribe("t3/#")
    assert c.silent()
    for node in (a, b, c):
        node.disconnect()


def test_large_message(port):
    a, b = Node(port), Node(port)
    b.subscribe("t4")
    payload = os.urandom(8192 - 2 - 2)
    a.publish("t4", payload)
    assert b.receive()[1] == payload
    a.disconnect()
    b.disconnect()


def test_will_on_drop_not_on_disconnect(port):
    watcher = Node(port)
    watcher.subscribe("t5/#")
    a = Node(port)
    a.will("t5/a/status", b"offline", retained=True)
    a.close()
    assert watcher.receive() == ("t5/a/status", b"offline", False)
    # The will was retained like any message.
    late = Node(port)
    late.subscribe("t5/a/status")
    assert late.receive() == ("t5/a/status", b"offline", True)
    late.publish("t5/a/status", b"", retained=True)
    assert watcher.receive()[1] == b""

    b = Node(port)
    b.will("t5/b/status")
    b.disconnect()
    assert watcher.silent()

    c = Node(port)
    c.will("t5/c/status")
    c.expect_ack(LAST_WILL, message("", b"", False))
    c.close()
    assert watcher.silent()
    refused(REJECTED, lambda: late.will("t5/+/status"))
    refused(REJECTED, lambda: late.will("t" * (LONGEST + 1)))
    late.ping()
    watcher.disconnect()
    late.disconnect()


def test_replacement(port):
    watcher = Node(port)
    watcher.subscribe("t6/#")
    identity = os.urandom(6)
    old = Node(port, identity)
    old.will("t6/status")
    # A stranger with the same id and no key does not displace it.
    refused(AUTH_FAILED, lambda: Node(port, identity, key=b"y" * 32))
    old.ping()
    new = Node(port, identity)
    assert old.closed_within(2)
    assert watcher.silent(), "the replaced session published its will"
    new.ping()
    new.disconnect()
    watcher.disconnect()
    old.close()


def test_heartbeat_timeout(port):
    watcher = Node(port)
    watcher.subscribe("t7")
    a = Node(port)
    a.will("t7")
    started = time.time()
    got = None
    while got is None and time.time() - started < 10:
        watcher.ping()
        if watcher.inbox:
            got = watcher.inbox.pop()
        time.sleep(0.5)
    took = time.time() - started
    assert got == ("t7", b"gone", False), got
    assert 5.5 < took < 8, took  # 4 x 1500 ms
    assert a.closed_within(1)
    watcher.disconnect()
    a.close()


def test_handshake_deadline(port):
    idle = Raw(port)
    half = Raw(port)
    body = header(CONNECT, 1, 0, 20) + bytes(8) + struct.pack("<H", 4) + hashlib.sha256(NAMESPACE).digest()[:4] + bytes(6)
    half.write(struct.pack("<H", len(body)) + body)
    half.frame()
    started = time.time()
    assert not idle.closed_within(4)
    assert idle.closed_within(2.5)
    assert half.closed_within(1)
    assert time.time() - started < 7
    idle.close()
    half.close()


def test_pre_auth_garbage(port):
    attempts = [
        struct.pack("<H", 65),                                    # over the pre-auth cap
        struct.pack("<H", 0xFFFF),
        struct.pack("<H", 3) + b"abc",                            # shorter than a header
        b"GET / HTTP/1.1\r\nHost: x\r\n\r\n",
        struct.pack("<H", 30) + header(CONNECT, 1, 0, 20, 0x01) + bytes(20),  # wrong version
        struct.pack("<H", 30) + header(CONNECT, 1, 9, 20) + bytes(20),        # cid in a handshake
        struct.pack("<H", 26) + header(AUTH, 1, 0, 16) + bytes(16),           # AUTH first
        struct.pack("<H", 10) + header(PING, 1, 0, 0),
        struct.pack("<H", 30) + header(CONNECT, 1, 0, 19) + bytes(20),        # lengths disagree
    ]
    for data in attempts:
        raw = Raw(port)
        raw.write(data)
        assert raw.closed_within(2), data
        raw.close()
    node = Node(port)
    node.ping()
    node.disconnect()


def test_session_garbage(port):
    watcher = Node(port)
    watcher.subscribe("t8")

    def broken(make):
        node = Node(port)
        node.will("t8", b"gone")
        node.write(make(node))
        assert node.closed_within(2)
        assert watcher.receive() == ("t8", b"gone", False)
        node.close()

    def tampered(node):
        frame = bytearray(node.seal(PING, b""))
        frame[-1] ^= 1
        return bytes(frame)

    def replayed(node):
        frame = node.seal(PING, b"")
        node.write(frame)
        kind, _, _ = node.next_frame()
        assert kind == PONG
        return frame

    broken(tampered)
    broken(replayed)
    broken(lambda node: struct.pack("<H", 8223) + bytes(40))
    broken(lambda node: struct.pack("<H", 0xFFFF))
    broken(lambda node: struct.pack("<H", 30) + header(PING, 1, node.cid, 20, 0x31) + struct.pack("<I", 2) + bytes(16))
    watcher.ping()
    watcher.disconnect()


def test_no_reply_to_forgery(port):
    node = Node(port)
    frame = bytearray(node.seal(PING, b""))
    frame[-1] ^= 1
    node.write(bytes(frame))
    try:
        node.frame(2)
    except Closed:
        node.close()
        return
    raise AssertionError("the server answered a forged frame")


def test_wrong_cid(port):
    node = Node(port)
    node.expect_fatal(PING, b"", INVALID_SESSION, cid=(node.cid + 1) & 0xFFFF)


def test_refusals_keep_the_session(port):
    node = Node(port)
    for bad in ("", "a/#/b", "a+", "x" * 193):
        refused(REJECTED, lambda: node.subscribe(bad))
    node.ping()
    node.disconnect()


def test_other_errors_close(port):
    watcher = Node(port)
    watcher.subscribe("t13")
    for kind, data in (
        (MESSAGE, message("a/+", b"1", False)),
        (MESSAGE, message("#", b"1", False)),
        (MESSAGE, message("", b"1", False)),
        (MESSAGE, b"\x00\x0aab"),  # truncated
        (LAST_WILL, b"\x00"),
        (CONNECT, bytes(20)),
        (99, b""),
    ):
        node = Node(port)
        node.will("t13")
        node.expect_fatal(kind, data, INVALID_FRAME)
        assert watcher.receive()[0] == "t13", "an error ends the session, so the will goes out"
    watcher.disconnect()


def test_subscription_limit(port):
    node = Node(port)
    for index in range(128):
        node.subscribe("t9/%d" % index)
    refused(REJECTED, lambda: node.subscribe("t9/128"))
    node.subscribe("t9/5")  # already held
    node.unsubscribe("t9/5")
    node.subscribe("t9/128")
    node.disconnect()


def test_session_limit(port):
    time.sleep(0.2)
    identities = [os.urandom(6) for _ in range(8)]
    nodes = [Node(port, identity) for identity in identities]
    try:
        Node(port)
        raise AssertionError("a ninth session")
    except Refused as error:
        assert error.code is None and error.busy == (SESSIONS_FULL, 30), (error.code, error.busy)
    for node in nodes:
        node.ping()
    # A node reconnecting needs no free slot.
    again = Node(port, identities[3])
    assert nodes[3].closed_within(2)
    nodes[3].close()
    nodes[3] = again
    nodes.pop().disconnect()
    extra = Node(port)
    extra.disconnect()
    for node in nodes:
        node.disconnect()


def test_idle_connections_do_not_starve(port):
    node = Node(port)
    idle = [Raw(port) for _ in range(20)]
    time.sleep(0.3)
    closed = sum(raw.closed_within(0.05) for raw in idle)
    assert closed >= 16, closed  # at most 4 may wait
    other = Node(port)
    other.ping()
    node.ping()
    for raw in idle:
        raw.close()
    node.disconnect()
    other.disconnect()


def test_burst_in_order(port):
    a, b = Node(port), Node(port)
    b.subscribe("t10")
    count = 3000
    a.write(b"".join(a.seal(MESSAGE, message("t10", struct.pack("<I", i) + bytes(40), False)) for i in range(count)))
    for i in range(count):
        topic, payload, _ = b.receive()
        assert struct.unpack("<I", payload[:4])[0] == i
    a.disconnect()
    b.disconnect()


def test_stalled_reader(port):
    """A subscriber that never reads is dropped; nobody else waits for it."""
    watcher = Node(port)
    watcher.subscribe("t11/status")
    stalled = Node(port)
    stalled.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    stalled.subscribe("t11/flood")
    stalled.will("t11/status", b"stalled")
    a, b = Node(port), Node(port)
    b.subscribe("t11/ping")
    started = time.time()
    dropped = None
    sent = 0
    while dropped is None and sent < 5000:
        for _ in range(50):
            a.publish("t11/flood", bytes(8000))
            sent += 1
        a.publish("t11/ping", b"%d" % sent)
        assert b.receive()[1] == b"%d" % sent
        watcher.ping()
        if watcher.inbox:
            dropped = watcher.inbox.pop()
    assert dropped == ("t11/status", b"stalled", False), (dropped, sent)
    assert time.time() - started < 20
    for node in (watcher, a, b):
        node.disconnect()
    stalled.close()


def goodbye_test(port, server):
    """Run on its own server: it closes the link."""
    watcher = Node(port)
    watcher.subscribe("g/#")
    node = Node(port)
    node.will("g/a/status", b"offline", retained=True)
    silent = Node(port)  # no will
    # A connection still in the handshake.
    pending = Raw(port)
    body = header(CONNECT, 7, 0, 20) + bytes(8) + struct.pack("<H", 4) + hashlib.sha256(NAMESPACE).digest()[:4] + bytes(6)
    pending.write(struct.pack("<H", len(body)) + body)
    pending.frame()
    started = time.time()
    server.send_signal(signal.SIGUSR1)

    # The will reaches the others before any of them is told to go.
    assert watcher.receive() == ("g/a/status", b"offline", False)
    goodbye = struct.pack("<BH", DOWNLINK_OFF, 10)
    for each in (watcher, node, silent):
        kind, _, data = each.next_frame()
        assert (kind, data) == (DISCONNECT, goodbye), (kind, data)
        assert each.closed_within(2)
        each.close()
    assert pending.busy(0) == (DOWNLINK_OFF, 10)
    assert pending.closed_within(2)
    pending.close()
    assert time.time() - started < 3

    # Open again: the will was published as a retained message, once.
    time.sleep(0.8)
    late = Node(port)
    late.subscribe("g/#")
    assert late.receive() == ("g/a/status", b"offline", True)
    assert late.silent()
    late.disconnect()


def test_legacy(port):
    a, b = Node(port, namespace=b""), Node(port, namespace=b"")
    b.subscribe("t12")
    a.publish("t12", b"legacy")
    assert b.receive()[1] == b"legacy"
    a.disconnect()
    b.disconnect()


def start(binary, port, namespace):
    server = subprocess.Popen([binary, str(port), KEY.decode(), namespace, "1500", str(256 * 1024)],
                              stderr=subprocess.PIPE if os.environ.get("QUIET", "1") == "1" else None)
    deadline = time.time() + 5
    while True:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            return server
        except OSError:
            if time.time() > deadline:
                server.kill()
                raise
            time.sleep(0.05)


def stop(server):
    server.terminate()
    _, errors = server.communicate(timeout=20)
    # AddressSanitizer / UBSan findings make the exit code non-zero.
    if server.returncode != 0:
        sys.stderr.write((errors or b"").decode(errors="replace")[-6000:])
    return server.returncode


def main():
    binary = sys.argv[1]
    tests = [value for name, value in globals().items() if name.startswith("test_") and name != "test_legacy"]
    failures = 0
    for port, namespace, selected in ((17411, "home", tests), (17412, "", [test_legacy])):
        server = start(binary, port, namespace)
        try:
            for test in selected:
                try:
                    test(port)
                    print("ok   ", test.__name__, flush=True)
                except Exception as error:  # noqa: BLE001
                    failures += 1
                    print("FAIL ", test.__name__, repr(error), flush=True)
                    import traceback
                    traceback.print_exc()
        finally:
            code = stop(server)
        if code != 0:
            failures += 1
            print("FAIL  server exited with", code)
    server = start(binary, 17413, "home")
    try:
        goodbye_test(17413, server)
        print("ok    goodbye_test", flush=True)
    except Exception as error:  # noqa: BLE001
        failures += 1
        print("FAIL  goodbye_test", repr(error), flush=True)
        import traceback
        traceback.print_exc()
    finally:
        code = stop(server)
    if code != 0:
        failures += 1
        print("FAIL  server exited with", code)
    print("server: %d failure(s)" % failures)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
