#!/usr/bin/env python3
"""Pass/fail check of a real gateway against spec/links/tcp.md.

    python hardware_check.py --host 192.168.1.50 --namespace home --key-header path/to/creds.h

The key is read from NM_ESPNOW_PSK in the header and is never printed. All test
topics are under ESP-NM-TCPTEST000001/test/, and retained test messages are
cleared after the check that made them, whether it passed or not. Uses at most
3 sessions at once. Exit code 0 means all passed.
"""
from __future__ import annotations

import argparse
import os
import queue
import socket
import struct
import sys
import time

from nm_tcp import protocol as p
from nm_tcp.client import Client, Will, handshake
from nm_tcp.keys import key_from_header

ADDRESS = "ESP-NM-TCPTEST000001"
ARRIVAL = 5.0      # how long a message that should arrive may take
QUIET = 3.0        # how long to listen for a message that must not arrive
CLOSE_WITHIN = 3.0  # a bad frame closes the connection at once; well under the 5 s auth timeout


class Failed(Exception):
    pass


def require(condition, why: str) -> None:
    if not condition:
        raise Failed(why)


def test_id() -> bytes:
    return b"\x02NM" + os.urandom(3)


class Peer:
    """A session that collects everything it receives."""

    def __init__(self, run: "Run", client_id=None, will=None):
        self.client = Client(run.host, run.key, run.namespace, run.port, client_id or test_id(),
                             will=will, reconnect=False, timeout=8.0)
        self.inbox: "queue.Queue" = queue.Queue()
        run.peers.append(self)
        self.client.connect()

    def subscribe(self, topic_filter: str) -> None:
        self.client.subscribe(topic_filter, self.inbox.put)

    def publish(self, topic: str, payload, retain: bool = False) -> None:
        self.client.publish(topic, payload, retain)

    def expect(self, topic: str, payload: bytes, timeout: float = ARRIVAL):
        """The message, or a failure. Other messages are skipped."""
        deadline = time.monotonic() + timeout
        while True:
            try:
                message = self.inbox.get(timeout=max(deadline - time.monotonic(), 0.001))
            except queue.Empty:
                raise Failed(f"nothing arrived on {topic} within {timeout:g} s") from None
            if message.topic == topic and message.payload == payload:
                return message

    def expect_nothing(self, topic: str, what: str, timeout: float = QUIET) -> None:
        deadline = time.monotonic() + timeout
        while True:
            try:
                message = self.inbox.get(timeout=max(deadline - time.monotonic(), 0.001))
            except queue.Empty:
                return
            require(message.topic != topic, what)

    def wait_dropped(self, timeout: float) -> bool:
        deadline = time.monotonic() + timeout
        while self.client.connected and time.monotonic() < deadline:
            time.sleep(0.05)
        return not self.client.connected


class Run:
    def __init__(self, host: str, port: int, namespace: str, key: bytes, burst: int):
        self.host, self.port, self.namespace, self.key, self.burst = host, port, namespace, key, burst
        self.root = f"{ADDRESS}/test/{os.urandom(3).hex()}"
        self.peers: list[Peer] = []
        self.retained: set[str] = set()

    def topic(self, name: str) -> str:
        return f"{self.root}/{name}"

    def peer(self, **options) -> Peer:
        return Peer(self, **options)

    def close_peers(self) -> None:
        peers, self.peers = self.peers, []
        for peer in peers:
            peer.client.disconnect()

    def raw(self) -> socket.socket:
        sock = socket.create_connection((self.host, self.port), timeout=8)
        sock.settimeout(8)
        return sock

    def authenticated(self):
        return handshake(self.host, self.port, self.key, self.namespace, test_id(), timeout=8)

    def still_serves(self) -> None:
        try:
            peer = self.peer()
            peer.client.ping()
            peer.client.disconnect()
        except p.LinkError as error:
            raise Failed(f"the gateway no longer serves a new client: {error}") from None

    def cleanup(self, attempts: int = 1) -> str:
        """Clears retained test messages. What cannot be cleared is kept for the next call."""
        if not self.retained:
            return ""
        for attempt in range(attempts):
            if attempt:
                time.sleep(3)
            try:
                peer = self.peer()
                for topic in self.retained:
                    peer.publish(topic, b"", retain=True)
                peer.client.ping()
                count = len(self.retained)
                self.retained.clear()
                return f"cleared {count} retained test topic(s)"
            except (p.LinkError, OSError) as error:
                problem = error
            finally:
                self.close_peers()
        return f"WARNING: could not clear retained topics {sorted(self.retained)}: {problem}"


def wait_closed(sock: socket.socket, timeout: float) -> tuple[float, bytes]:
    """Seconds until the other end closed, and anything it sent first."""
    started = time.monotonic()
    received = bytearray()
    while True:
        remaining = started + timeout - time.monotonic()
        require(remaining > 0, f"the connection was still open after {timeout:g} s")
        sock.settimeout(remaining)
        try:
            chunk = sock.recv(4096)
        except socket.timeout:
            continue
        except OSError:  # reset counts as closed
            break
        if not chunk:
            break
        received += chunk
    return time.monotonic() - started, bytes(received)


def send_and_expect_close(sock: socket.socket, wire: bytes, what: str) -> bytes:
    try:
        sock.sendall(wire)
    except OSError:
        pass  # already closed on us
    try:
        return wait_closed(sock, CLOSE_WITHIN)[1]
    except Failed as failed:
        raise Failed(f"{what}: {failed}") from None
    finally:
        sock.close()


# --- checks ------------------------------------------------------------------

def check_handshake(run: Run) -> str:
    peer = run.peer()
    return (f"gateway id {peer.client.gateway_id.hex()}, "
            f"heartbeat {peer.client.heartbeat_ms} ms")


def check_wrong_key(run: Run) -> str:
    version = p.version_byte(run.namespace)
    client_id, nonce = test_id(), os.urandom(8)
    sock = run.raw()
    try:
        sock.sendall(p.encode_plain(p.Frame(p.CONNECT, 1, 0, p.connect_data(nonce, run.namespace, client_id)), version))
        challenge = p.read_frame(sock, version, deadline=time.monotonic() + 5)
        require(challenge.type == p.CHALLENGE and len(challenge.data) == 14, "no CHALLENGE")
        require(challenge.message_id == 1, "CHALLENGE did not echo the messageId")
        secrets = p.derive(os.urandom(32), run.namespace, client_id, challenge.data[8:], nonce, challenge.data[:8])
        sock.sendall(p.encode_plain(p.Frame(p.AUTH, 2, 0, secrets.proof), version))
        answer = p.read_frame(sock, version, deadline=time.monotonic() + 5)
        require(answer.type == p.ERROR and answer.data == bytes([p.AUTH_FAILED]),
                f"expected ERROR AUTH_FAILED, got type {answer.type}")
        wait_closed(sock, CLOSE_WITHIN)
    finally:
        sock.close()
    check_wrong_namespace(run)
    return "wrong key and wrong nsTag each got ERROR AUTH_FAILED, then closed"


def check_wrong_namespace(run: Run) -> None:
    """The right key with another namespace's nsTag. The refusal may follow CONNECT or AUTH."""
    if not run.namespace:
        return
    version = p.version_byte(run.namespace)
    client_id, nonce = test_id(), os.urandom(8)
    tag = bytes(b ^ 0xFF for b in p.ns_tag(run.namespace))
    sock = run.raw()
    try:
        sock.sendall(p.encode_plain(p.Frame(p.CONNECT, 1, 0, nonce + bytes(2) + tag + client_id), version))
        answer = p.read_frame(sock, version, deadline=time.monotonic() + 5)
        if answer.type == p.CHALLENGE:
            secrets = p.derive(run.key, run.namespace, client_id, answer.data[8:], nonce, answer.data[:8])
            sock.sendall(p.encode_plain(p.Frame(p.AUTH, 2, 0, secrets.proof), version))
            answer = p.read_frame(sock, version, deadline=time.monotonic() + 5)
        require(answer.type == p.ERROR and answer.data == bytes([p.AUTH_FAILED]),
                f"wrong nsTag: expected ERROR AUTH_FAILED, got type {answer.type}")
        wait_closed(sock, CLOSE_WITHIN)
    finally:
        sock.close()


def check_exchange(run: Run) -> str:
    a, b = run.peer(), run.peer()
    a.subscribe(run.topic("to-a"))
    b.subscribe(run.topic("to-b"))
    a.publish(run.topic("to-b"), b"hello b")
    b.expect(run.topic("to-b"), b"hello b")
    b.publish(run.topic("to-a"), b"hello a")
    a.expect(run.topic("to-a"), b"hello a")
    return "both directions"


def check_no_echo(run: Run) -> str:
    a, b = run.peer(), run.peer()
    topic = run.topic("echo")
    a.subscribe(topic)
    b.subscribe(topic)
    a.publish(topic, b"mine")
    b.expect(topic, b"mine")
    a.expect_nothing(topic, "the publisher got its own message back")
    return "the publisher did not get it back"


def check_unsubscribe(run: Run) -> str:
    a, b = run.peer(), run.peer()
    gone, kept = run.topic("unsub/gone"), run.topic("unsub/kept")
    b.subscribe(gone)
    b.subscribe(kept)
    a.publish(gone, b"1")
    b.expect(gone, b"1")
    b.client.unsubscribe(gone)
    a.publish(gone, b"2")
    b.expect_nothing(gone, "a message arrived after UNSUBSCRIBE")
    a.publish(kept, b"3")
    b.expect(kept, b"3")
    return "no delivery after UNSUBSCRIBE"


def check_retained(run: Run) -> str:
    a = run.peer()
    exact, other = run.topic("retained/one"), run.topic("retained/two")
    run.retained.update((exact, other))
    a.publish(exact, b"first", retain=True)
    a.publish(exact, b"kept one", retain=True)
    a.publish(other, b"kept two", retain=True)
    a.client.ping()
    b = run.peer()
    b.subscribe(run.topic("retained/+"))
    got = {}
    deadline = time.monotonic() + ARRIVAL
    while len(got) < 2 and time.monotonic() < deadline:
        try:
            message = b.inbox.get(timeout=0.1)
        except queue.Empty:
            continue
        got.setdefault(message.topic, message)
    require(set(got) == {exact, other}, f"replayed {len(got)} of 2 retained messages")
    require(got[exact].payload == b"kept one", "replay did not carry the latest payload")
    require(got[other].payload == b"kept two", "replay carried the wrong payload")
    require(all(m.retained for m in got.values()), "replayed messages did not have the retained flag")

    link = run.authenticated()
    try:
        sent = link.send(p.SUBSCRIBE, run.topic("retained/+").encode())
        first = link.receive(time.monotonic() + ARRIVAL)
        require(first.type == p.ACK and first.message_id == sent,
                "the ACK did not come before the retained messages")
        link.send(p.DISCONNECT)
    finally:
        link.sock.close()

    a.publish(exact, b"live", retain=True)
    require(not b.expect(exact, b"live").retained, "a live message had the retained flag set")
    a.publish(exact, b"", retain=True)
    a.client.ping()
    b.client.disconnect()
    c = run.peer()
    c.subscribe(run.topic("retained/+"))
    c.expect(other, b"kept two")
    c.expect_nothing(exact, "an empty retained publish did not remove the retained message")
    return "ACK first, flag set on replay and clear on live, empty payload removes"


def check_ping(run: Run) -> str:
    peer = run.peer()
    times = [peer.client.ping() for _ in range(5)]
    return f"5 of 5, slowest {max(times) * 1000:.0f} ms"


def check_burst(run: Run) -> str:
    a, b = run.peer(), run.peer()
    topic = run.topic("burst")
    b.subscribe(topic)
    for number in range(run.burst):
        a.publish(topic, str(number).encode())
    seen: list[int] = []
    duplicates = 0
    deadline = time.monotonic() + max(ARRIVAL, run.burst * 0.1)
    while len(seen) < run.burst and time.monotonic() < deadline:
        try:
            message = b.inbox.get(timeout=0.1)
        except queue.Empty:
            continue
        if message.topic != topic:
            continue
        number = int(message.payload)
        if number in seen:
            duplicates += 1
        else:
            seen.append(number)
    require(len(seen) == run.burst, f"{len(seen)} of {run.burst} messages arrived")
    require(seen == list(range(run.burst)), "messages arrived out of order")
    a.client.ping()
    note = f" ({duplicates} duplicate(s))" if duplicates else ""
    return f"{run.burst} of {run.burst} in order{note}"


def check_largest(run: Run) -> str:
    a, b = run.peer(), run.peer()
    limit = p.topic_limit(run.namespace)
    topic = run.topic("large/").ljust(limit, "x")
    b.subscribe(run.topic("large/+"))
    payload = os.urandom(p.MAX_DATA - 2 - len(topic))
    a.publish(topic, payload)
    b.expect(topic, payload)
    a.client.disconnect()

    # One byte more no longer fits with the prefix: dropped, and the session lives on.
    link = run.authenticated()
    try:
        link.send(p.MESSAGE, p.message_data(topic + "x", b"too long", False))
        ping = link.send(p.PING)
        while True:
            frame = link.receive(time.monotonic() + ARRIVAL)
            if frame.type == p.PONG and frame.message_id == ping:
                break
            require(frame.type == p.ERROR and frame.data == bytes([p.REJECTED]),
                    "unexpected answer to a topic that is too long")
        b.expect_nothing(topic + "x", "a topic over 192 bytes with its prefix was delivered")
        link.send(p.DISCONNECT)
    finally:
        link.sock.close()
    return f"{p.MAX_DATA} bytes on a {limit} byte topic arrived intact; {limit + 1} bytes was dropped"


def check_will_on_drop(run: Run) -> str:
    observer = run.peer()
    topic = run.topic("will/drop")
    observer.subscribe(topic)
    victim = run.peer(will=Will(topic, b"gone", retain=False))
    victim.client.ping()
    victim.client.drop()
    observer.expect(topic, b"gone")
    return "will published"


def check_no_will_on_disconnect(run: Run) -> str:
    observer = run.peer()
    topic, control = run.topic("will/clean"), run.topic("will/control")
    observer.subscribe(topic)
    observer.subscribe(control)
    leaver = run.peer(will=Will(topic, b"gone", retain=False))
    leaver.client.ping()
    leaver.client.disconnect()
    observer.expect_nothing(topic, "the will was published after a clean DISCONNECT")
    other = run.peer()
    other.publish(control, b"still listening")
    observer.expect(control, b"still listening")
    return "no will"


def check_replacement(run: Run) -> str:
    observer = run.peer()
    topic = run.topic("will/replaced")
    observer.subscribe(topic)
    shared = test_id()
    old = run.peer(client_id=shared, will=Will(topic, b"gone", retain=False))
    old.client.ping()

    try:
        handshake(run.host, run.port, os.urandom(32), run.namespace, shared, timeout=8).sock.close()
        raise Failed("a wrong key was accepted")
    except p.AuthError:
        pass
    time.sleep(0.5)
    try:
        old.client.ping()
    except p.LinkError:
        raise Failed("an unauthenticated connection replaced the session") from None

    new = run.peer(client_id=shared)
    require(old.wait_dropped(ARRIVAL), "the old session was not closed")
    observer.expect_nothing(topic, "the old session's will was published")
    new.client.ping()
    new.subscribe(run.topic("replaced/in"))
    observer.publish(run.topic("replaced/in"), b"to the new one")
    new.expect(run.topic("replaced/in"), b"to the new one")
    return "old session closed without its will; a wrong key did not replace it"


def check_garbage(run: Run) -> str:
    version = p.version_byte(run.namespace)
    send_and_expect_close(run.raw(), b"GET / HTTP/1.1\r\nHost: x\r\n\r\n", "HTTP request")
    send_and_expect_close(run.raw(), b"\xff" * 40, "0xFF bytes")
    send_and_expect_close(run.raw(), struct.pack("<H", 30) + bytes(30), "frame with version 0")
    wrong = p.encode_plain(p.Frame(p.CONNECT, 1, 0, bytes(20)), 0x11)
    send_and_expect_close(run.raw(), wrong, "frame with another version")

    # After authentication: nothing that fails to decrypt may be answered.
    link = run.authenticated()
    forged = p.HEADER.pack(3, version, p.PING, link.cid, 0, 1, 0)
    reply = send_and_expect_close(link.sock, struct.pack("<H", 26) + forged + os.urandom(16), "forged frame")
    require(not reply, "the gateway answered a frame that fails to decrypt")

    link = run.authenticated()
    ping = link.up.seal(p.Frame(p.PING, 3, link.cid), version)
    link.sock.sendall(ping)
    require(link.receive(time.monotonic() + 5).type == p.PONG, "no PONG")
    reply = send_and_expect_close(link.sock, ping, "replayed frame")
    require(not reply, "the gateway answered a replayed frame")

    link = run.authenticated()
    altered = bytearray(link.up.seal(p.Frame(p.PING, 3, link.cid), version))
    altered[2] ^= 1  # messageId, covered by the tag but not encrypted
    reply = send_and_expect_close(link.sock, bytes(altered), "altered header")
    require(not reply, "the gateway answered an altered frame")

    run.still_serves()
    return "7 kinds of bad input closed the connection; the next client was served"


def check_oversized(run: Run) -> str:
    version = p.version_byte(run.namespace)
    long_connect = p.encode_plain(p.Frame(p.CONNECT, 1, 0, bytes(55)), version)  # length 65
    send_and_expect_close(run.raw(), long_connect, "length 65 before authentication")
    send_and_expect_close(run.raw(), b"\xff\xff", "length 65535 before authentication")

    link = run.authenticated()
    send_and_expect_close(link.sock, b"\xff\xff", "length 65535 in a session")

    link = run.authenticated()
    size = p.MAX_DATA + 1
    head = p.HEADER.pack(3, version, p.MESSAGE, link.cid, 0, 1, size)
    send_and_expect_close(link.sock, struct.pack("<H", p.HEADER_SIZE + size + 16) + head,
                          "dataLength 8193")

    run.still_serves()
    return "4 oversized frames closed the connection; the next client was served"


def check_auth_timeout(run: Run) -> str:
    version = p.version_byte(run.namespace)
    silent = run.raw()
    halfway = run.raw()
    started = time.monotonic()
    try:
        halfway.sendall(p.encode_plain(p.Frame(
            p.CONNECT, 1, 0, p.connect_data(os.urandom(8), run.namespace, test_id())), version))
        times = []
        for sock, what in ((silent, "a silent connection"), (halfway, "a connection that stopped after CONNECT")):
            try:
                wait_closed(sock, max(started + 10 - time.monotonic(), 0.1))
            except Failed:
                raise Failed(f"{what} was still open after 10 s") from None
            took = time.monotonic() - started
            require(took >= 3.5, f"{what} was closed after only {took:.1f} s")
            times.append(took)
    finally:
        silent.close()
        halfway.close()
    run.still_serves()
    return "closed after " + " and ".join(f"{t:.1f} s" for t in times)


CHECKS = [
    ("handshake succeeds", check_handshake),
    ("wrong key or namespace is refused", check_wrong_key),
    ("ping and pong", check_ping),
    ("two sessions exchange a message", check_exchange),
    ("a message is not sent back to its publisher", check_no_echo),
    ("unsubscribe stops delivery", check_unsubscribe),
    ("retained messages are replayed on subscribe", check_retained),
    ("a burst arrives complete and in order", check_burst),
    ("the largest message and longest topic arrive", check_largest),
    ("Last Will after a drop without DISCONNECT", check_will_on_drop),
    ("no Last Will after DISCONNECT", check_no_will_on_disconnect),
    ("same clientId replaces the session without its will", check_replacement),
    ("garbage closes the connection", check_garbage),
    ("oversized frames close the connection", check_oversized),
    ("unauthenticated connection closed after about 5 s", check_auth_timeout),
]


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", required=True)
    parser.add_argument("--port", type=int, default=p.PORT)
    parser.add_argument("--namespace", default="home")
    parser.add_argument("--key-header", required=True, help="creds.h that defines NM_ESPNOW_PSK")
    parser.add_argument("--burst", type=int, default=50, help="messages in the burst check")
    args = parser.parse_args(argv)
    try:
        key = key_from_header(args.key_header)
    except ValueError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2

    run = Run(args.host, args.port, args.namespace, key, args.burst)
    print(f"Gateway {args.host}:{args.port}, namespace '{args.namespace}', test topics under {run.root}/")
    failures = 0
    performed = 0
    try:
        for name, check in CHECKS:
            performed += 1
            try:
                detail = check(run)
                print(f"PASS  {name}: {detail}", flush=True)
            except Exception as error:  # whatever goes wrong, report it and clean up
                failures += 1
                print(f"FAIL  {name}: {error}", flush=True)
                if check is check_handshake:
                    print("      Nothing else can work without a handshake; stopping.")
                    break
            finally:
                run.close_peers()
                note = run.cleanup()
                if note:
                    print(f"      {note}", flush=True)
    finally:
        # Anything still there: an interrupted check, or a gateway that was briefly gone.
        run.close_peers()
        note = run.cleanup(attempts=3)
        if note:
            print(note)
    skipped = len(CHECKS) - performed
    print(f"{performed - failures} passed, {failures} failed" + (f", {skipped} not run" if skipped else ""))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
