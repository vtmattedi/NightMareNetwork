"""Client against the fake gateway: the behaviour in spec/links/tcp.md."""
import socket
import struct
import threading
import time
import unittest

from support import KEY, NAMESPACE, Inbox, LinkCase, wait_until

from nm_tcp import (AuthError, BusyError, Client, ConnectionClosed, FakeGateway, GatewayError,
                    LinkError, Will)
from nm_tcp import protocol as p
from nm_tcp.client import handshake


def closed(sock, timeout=3.0):
    """Everything received until the gateway closed; fails if it did not."""
    sock.settimeout(timeout)
    received = bytearray()
    try:
        while chunk := sock.recv(4096):
            received += chunk
    except socket.timeout:
        raise AssertionError("connection was not closed") from None
    except OSError:
        pass
    return bytes(received)


class Handshake(LinkCase):
    def test_connect(self):
        client = self.client()
        self.assertTrue(client.connected)
        self.assertEqual(client.gateway_id, self.gateway.gateway_id)
        self.assertEqual(client.heartbeat_ms, 15000)

    def test_wrong_key(self):
        with self.assertRaises(AuthError):
            self.client(key=b"x" * 32)
        self.assertFalse(self.gateway.sessions)

    def test_wrong_namespace(self):
        with self.assertRaises(AuthError):
            self.client(namespace="away")

    def test_empty_namespace_uses_the_other_version_byte(self):
        with FakeGateway(KEY, "") as gateway:
            client = Client("127.0.0.1", KEY, "", gateway.port, reconnect=False)
            client.connect()
            client.ping()
            client.disconnect()
            # A node with a namespace is cut off by the version byte alone.
            with self.assertRaises(LinkError):
                Client("127.0.0.1", KEY, NAMESPACE, gateway.port, reconnect=False, timeout=2).connect()

    def test_key_length(self):
        for size in (15, 65):
            with self.assertRaises(ValueError):
                Client("127.0.0.1", bytes(size))

    def test_nothing_listening(self):
        port = self.gateway.port
        self.gateway.stop()
        with self.assertRaises(ConnectionClosed):
            Client("127.0.0.1", KEY, NAMESPACE, port, reconnect=False, timeout=3).connect()

    def test_node_refuses_a_gateway_without_the_key(self):
        """An impostor can send a CHALLENGE but not a CONNACK that decrypts."""
        server = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(server.close)
        extra = []

        def impostor():
            sock, _ = server.accept()
            with sock:
                version = p.version_byte(NAMESPACE)
                p.read_frame(sock, version, deadline=time.monotonic() + 3)
                sock.sendall(p.encode_plain(p.Frame(p.CHALLENGE, 1, 0, bytes(14)), version))
                p.read_frame(sock, version, deadline=time.monotonic() + 3)
                sock.sendall(p.Cipher(bytes(32)).seal(
                    p.Frame(p.CONNACK, 2, 1, p.connack_data(15000)), version))
                extra.append(closed(sock))

        thread = threading.Thread(target=impostor, daemon=True)
        thread.start()
        with self.assertRaises(AuthError):
            Client("127.0.0.1", KEY, NAMESPACE, server.getsockname()[1], reconnect=False).connect()
        thread.join(5)
        self.assertEqual(extra, [b""], "the node sent something after a bad CONNACK")


class Traffic(LinkCase):
    def test_publish_and_subscribe(self):
        a, b, inbox = self.client(), self.client(), Inbox()
        b.subscribe("demo/+", inbox)
        a.publish("demo/x", "hello")
        message = inbox.get()
        self.assertEqual((message.topic, message.payload, message.retained), ("demo/x", b"hello", False))

    def test_wildcards(self):
        for topic_filter, topic, expected in [
            ("a/b", "a/b", True), ("a/+", "a/b", True), ("a/+", "a/b/c", False),
            ("a/#", "a/b/c", True), ("a/#", "a", True), ("#", "a/b", True),
            ("+/b", "a/b", True), ("a/b", "a/c", False), ("a/b/+", "a/b", False),
            ("#", "$SYS/x", False),
        ]:
            self.assertEqual(p.topic_matches(topic_filter, topic), expected, (topic_filter, topic))

    def test_not_echoed_to_publisher(self):
        a, b, mine, theirs = self.client(), self.client(), Inbox(), Inbox()
        a.subscribe("t", mine)
        b.subscribe("t", theirs)
        a.publish("t", "1")
        theirs.get()
        mine.assert_quiet()

    def test_overlapping_filters_reach_both_callbacks_once(self):
        a, b, one, two = self.client(), self.client(), Inbox(), Inbox()
        b.subscribe("t/x", one)
        b.subscribe("t/+", two)
        a.publish("t/x", "1")
        one.get()
        two.get()
        one.assert_quiet()
        two.assert_quiet()

    def test_retained_replay_and_clear(self):
        a = self.client()
        a.publish("r/one", "old", retain=True)
        a.publish("r/one", "new", retain=True)
        a.publish("r/not", "live only")
        a.ping()
        b, inbox = self.client(), Inbox()
        b.subscribe("r/#", inbox)
        message = inbox.get()
        self.assertEqual((message.payload, message.retained), (b"new", True))
        inbox.assert_quiet()
        a.publish("r/one", "", retain=True)
        a.ping()
        self.assertEqual(inbox.get().payload, b"")
        c, empty = self.client(), Inbox()
        c.subscribe("r/#", empty)
        empty.assert_quiet()

    def test_unsubscribe(self):
        a, b, inbox = self.client(), self.client(), Inbox()
        b.subscribe("u", inbox)
        b.unsubscribe("u")
        a.publish("u", "1")
        a.ping()
        inbox.assert_quiet()

    def test_burst_keeps_order(self):
        a, b, inbox = self.client(), self.client(), Inbox()
        b.subscribe("burst", inbox)
        for number in range(500):
            a.publish("burst", str(number))
        self.assertEqual([int(inbox.get().payload) for _ in range(500)], list(range(500)))

    def test_concurrent_publishers_do_not_corrupt_the_stream(self):
        a, b, inbox = self.client(), self.client(), Inbox()
        b.subscribe("c/#", inbox)

        def spam(name):
            for number in range(100):
                a.publish(f"c/{name}", str(number))

        threads = [threading.Thread(target=spam, args=(n,)) for n in "wxyz"]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        got = {}
        for _ in range(400):
            message = inbox.get()
            got.setdefault(message.topic, []).append(int(message.payload))
        self.assertTrue(all(v == list(range(100)) for v in got.values()))

    def test_largest_message_and_longest_topic(self):
        a, b, inbox = self.client(), self.client(), Inbox()
        topic = "t" * 184  # nm/home/ takes the other 8 of 192
        b.subscribe(topic, inbox)
        payload = bytes(p.MAX_DATA - 2 - 184)
        a.publish(topic, payload)
        self.assertEqual(inbox.get().payload, payload)
        with self.assertRaises(ValueError):
            a.publish(topic, payload + b"x")
        with self.assertRaises(ValueError):
            a.publish("t" * 185, b"")
        with self.assertRaises(ValueError):
            a.set_will(Will("t" * 185, b""))
        with self.assertRaises(ValueError):
            a.publish("a/+", b"")
        with self.assertRaises(ValueError):
            a.subscribe("a/#/b", inbox)

    def test_topic_limit_counts_the_prefix(self):
        self.assertEqual(p.topic_limit("home"), 184)
        self.assertEqual(p.topic_limit(""), 192)
        self.assertEqual(p.topic_limit("home", "other"), 181)

    def test_gateway_drops_a_topic_that_is_too_long(self):
        b, inbox = self.client(), Inbox()
        b.subscribe("#", inbox)
        link = handshake("127.0.0.1", self.gateway.port, KEY, NAMESPACE, b"\x02longt")
        self.addCleanup(link.sock.close)
        link.send(p.MESSAGE, p.message_data("t" * 185, b"x", True))
        link.send(p.PING)
        self.assertEqual(link.receive(time.monotonic() + 2).type, p.PONG)
        inbox.assert_quiet()
        self.assertEqual(self.gateway.retained, {})

    def test_rejected_leaves_the_session_open_other_errors_close_it(self):
        client = self.client(client_id=b"\x02error")
        session = self.gateway.sessions[b"\x02error"]
        with self.assertLogs("nm_tcp.client", "WARNING"):
            session.send(p.ERROR, bytes([p.REJECTED]), 999)
            client.ping()
            session.send(p.ERROR, bytes([p.INVALID_FRAME]), 999)
            wait_until(lambda: not client.connected, what="the client to close")

    def test_ping(self):
        self.assertLess(self.client().ping(), 2)

    def test_callback_may_publish_and_subscribe(self):
        a, b, done, later = self.client(), self.client(), Inbox(), Inbox()

        def react(message):
            b.subscribe("later", later)
            b.publish("done", "ok")

        a.subscribe("done", done)
        b.subscribe("go", react)
        a.publish("go", "")
        self.assertEqual(done.get().payload, b"ok")
        a.publish("later", "x")
        later.get()

    def test_failing_callback_does_not_stop_delivery(self):
        a, b, inbox = self.client(), self.client(), Inbox()

        def explode(message):
            raise RuntimeError("expected by this test")

        b.subscribe("bad", explode)
        b.subscribe("good", inbox)
        with self.assertLogs("nm_tcp.client", "ERROR"):
            a.publish("bad", "")
            a.publish("good", "1")
            inbox.get()


class Wills(LinkCase):
    def setUp(self):
        super().setUp()
        self.inbox = Inbox()
        self.observer = self.client()
        self.observer.subscribe("w/#", self.inbox)

    def test_drop_publishes_will_and_retains_it(self):
        victim = self.client(will=Will("w/status", "offline", retain=True))
        victim.drop()
        self.assertEqual(self.inbox.get().payload, b"offline")
        self.assertEqual(self.gateway.retained["w/status"], b"offline")
        self.assertIn(("w/status", b"offline", True), self.gateway.uplink)

    def test_disconnect_discards_will(self):
        self.client(will=Will("w/status", "offline")).disconnect()
        self.inbox.assert_quiet(0.5)

    def test_will_can_be_changed_and_cleared(self):
        client = self.client(will=Will("w/a", "first"))
        client.set_will(Will("w/b", "second", retain=False))
        client.drop()
        self.assertEqual(self.inbox.get().topic, "w/b")
        self.inbox.assert_quiet()
        client = self.client(will=Will("w/a", "first"))
        client.set_will(None)
        client.drop()
        self.inbox.assert_quiet()

    def test_same_client_id_replaces_without_will(self):
        old = self.client(client_id=b"\x02aaaaa", will=Will("w/status", "offline"))
        new = self.client(client_id=b"\x02aaaaa")
        wait_until(lambda: not old.connected, what="the old session to close")
        self.inbox.assert_quiet()
        new.ping()
        self.assertEqual(len(self.gateway.sessions), 2)

    def test_unauthenticated_connection_does_not_replace(self):
        old = self.client(client_id=b"\x02aaaaa", will=Will("w/status", "offline"))
        with self.assertRaises(AuthError):
            self.client(client_id=b"\x02aaaaa", key=b"y" * 32)
        old.ping()
        self.inbox.assert_quiet()


class SessionLimit(LinkCase):
    def test_eight_sessions(self):
        clients = [self.client(client_id=bytes([2, 0, 0, 0, 0, n])) for n in range(8)]
        with self.assertRaises(GatewayError) as caught:
            self.client()
        self.assertEqual(caught.exception.code, p.REJECTED)
        self.assertIsInstance(caught.exception, BusyError)
        self.assertEqual((caught.exception.reason, caught.exception.retry_after),
                         (p.SESSIONS_FULL, 30))
        # Replacing one is not a ninth.
        self.client(client_id=bytes([2, 0, 0, 0, 0, 3]))
        clients[0].disconnect()
        wait_until(lambda: len(self.gateway.sessions) == 7)
        self.client()


class Goodbye(LinkCase):
    def test_goodbye_publishes_the_will_then_says_why(self):
        drops = []
        client = self.client(will=Will("a/status", "offline"), on_disconnect=drops.append)
        watcher, wills = self.client(), Inbox()
        watcher.subscribe("a/status", wills)
        self.gateway.goodbye(p.RESTARTING, 3)
        self.assertEqual(wills.get().payload, b"offline")
        wait_until(lambda: drops and not client.connected, what="the goodbye")
        self.assertIn("RESTARTING", drops[0])
        self.assertIn("retry after 3 s", drops[0])
        # Published once, and upstream.
        self.assertEqual(self.gateway.uplink.count(("a/status", b"offline", True)), 1)

    def test_client_stays_away_as_long_as_asked(self):
        connects = []
        client = self.client(reconnect=True, backoff=(0.05, 0.1), on_connect=connects.append)
        wait_until(lambda: len(connects) == 1)
        port = self.gateway.port
        said = time.monotonic()
        self.gateway.goodbye(p.DOWNLINK_OFF, 2)
        self.gateway = FakeGateway(KEY, NAMESPACE, port=port).start()
        self.addCleanup(self.gateway.stop)
        wait_until(lambda: len(connects) == 2 and client.connected, 10, "the reconnect")
        self.assertGreaterEqual(time.monotonic() - said, 1.9)

    def test_a_busy_without_authentication_is_only_a_bounded_delay(self):
        self.assertEqual(p.BusyError(p.SESSIONS_FULL, 65535).retry_after, p.MAX_BUSY_WAIT)

    def test_rejected_without_busy_is_still_rejected(self):
        """A gateway that does not know BUSY sends ERROR and closes."""
        server = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(server.close)

        def old():
            sock, _ = server.accept()
            version = p.version_byte(NAMESPACE)
            p.read_frame(sock, version, deadline=time.monotonic() + 3)
            sock.sendall(p.encode_plain(p.Frame(p.ERROR, 1, 0, bytes([p.REJECTED])), version))
            sock.close()

        threading.Thread(target=old, daemon=True).start()
        with self.assertRaises(GatewayError) as caught:
            Client("127.0.0.1", KEY, NAMESPACE, server.getsockname()[1], reconnect=False).connect()
        self.assertEqual(caught.exception.code, p.REJECTED)
        self.assertNotIsInstance(caught.exception, BusyError)


class SubscriptionLimit(LinkCase):
    def test_client_stops_at_128(self):
        client = self.client()
        for number in range(128):
            client.subscribe(f"s/{number}", Inbox())
        with self.assertRaises(ValueError):
            client.subscribe("one/more", Inbox())


class RefusedSubscription(LinkCase):
    gateway_options = {"max_subscriptions": 2}

    def test_gateway_refusal_is_raised_and_the_session_survives(self):
        client = self.client()
        client.subscribe("a", Inbox())
        client.subscribe("b", Inbox())
        with self.assertRaises(GatewayError) as caught:
            client.subscribe("c", Inbox())
        self.assertEqual(caught.exception.code, p.REJECTED)
        client.ping()
        self.assertNotIn("c", client._subscriptions)


class Heartbeat(LinkCase):
    gateway_options = {"heartbeat_ms": 200}

    def test_client_pings_keep_the_session(self):
        client = self.client()
        time.sleep(1.5)
        self.assertTrue(client.connected)
        client.ping()

    def test_silent_session_is_dropped_and_its_will_sent(self):
        observer, inbox = self.client(), Inbox()
        observer.subscribe("w", inbox)
        link = handshake("127.0.0.1", self.gateway.port, KEY, NAMESPACE, b"\x02quiet")
        self.addCleanup(link.sock.close)
        link.send(p.LAST_WILL, p.message_data("w", b"timed out", False))
        started = time.monotonic()
        self.assertEqual(inbox.get().payload, b"timed out")
        self.assertGreater(time.monotonic() - started, 0.45)


class BadInput(LinkCase):
    gateway_options = {"auth_timeout": 0.5}

    def raw(self):
        sock = socket.create_connection(("127.0.0.1", self.gateway.port))
        self.addCleanup(sock.close)
        return sock

    def link(self):
        link = handshake("127.0.0.1", self.gateway.port, KEY, NAMESPACE, b"\x02badin")
        self.addCleanup(link.sock.close)
        return link

    def test_never_authenticating(self):
        sock = self.raw()
        started = time.monotonic()
        closed(sock)
        self.assertGreater(time.monotonic() - started, 0.4)

    def test_trickling_bytes_does_not_extend_the_deadline(self):
        sock = self.raw()
        started = time.monotonic()
        try:
            for byte in struct.pack("<H", 30) + bytes(30):
                sock.sendall(bytes([byte]))
                time.sleep(0.1)
        except OSError:
            pass
        self.assertLess(time.monotonic() - started, 2.5)

    def test_long_frame_before_authentication(self):
        sock = self.raw()
        sock.sendall(struct.pack("<H", 65))
        started = time.monotonic()
        closed(sock)
        self.assertLess(time.monotonic() - started, 0.4, "waited for the auth timeout instead")

    def test_other_version(self):
        sock = self.raw()
        sock.sendall(p.encode_plain(p.Frame(p.CONNECT, 1, 0, bytes(20)), 0x11))
        self.assertEqual(closed(sock), b"")

    def test_undecryptable_frame_gets_no_reply(self):
        link = self.link()
        head = p.HEADER.pack(3, 0x21, p.PING, link.cid, 0, 1, 0)
        link.sock.sendall(struct.pack("<H", 26) + head + bytes(16))
        self.assertEqual(closed(link.sock), b"")

    def test_replayed_frame_gets_no_reply(self):
        link = self.link()
        wire = link.up.seal(p.Frame(p.PING, 3, link.cid), link.version)
        link.sock.sendall(wire)
        self.assertEqual(link.receive(time.monotonic() + 2).type, p.PONG)
        link.sock.sendall(wire)
        self.assertEqual(closed(link.sock), b"")

    def test_wrong_cid(self):
        link = self.link()
        link.sock.sendall(link.up.seal(p.Frame(p.PING, 3, link.cid + 1), link.version))
        frame = link.receive(time.monotonic() + 2)
        self.assertEqual((frame.type, frame.data), (p.ERROR, bytes([p.INVALID_SESSION])))
        closed(link.sock)

    def test_oversized_data_length(self):
        link = self.link()
        head = p.HEADER.pack(3, 0x21, p.MESSAGE, link.cid, 0, 1, 8193)
        link.sock.sendall(struct.pack("<H", 10 + 8193 + 16) + head)
        self.assertEqual(closed(link.sock), b"")

    def test_gateway_still_serves_afterwards(self):
        self.raw().sendall(b"\xff" * 100)
        self.client().ping()


class Reconnect(LinkCase):
    def test_reconnects_resubscribes_and_reinstalls_the_will(self):
        connects, drops, inbox = [], [], Inbox()
        client = self.client(connect=False, reconnect=True, backoff=(0.05, 0.2),
                             will=Will("w", "offline", retain=False),
                             on_connect=connects.append, on_disconnect=drops.append)
        client.subscribe("in", inbox)
        client.connect()
        wait_until(lambda: len(connects) == 1)
        port = self.gateway.port
        self.gateway.stop()
        wait_until(lambda: drops and not client.connected, what="the drop")
        with self.assertRaises(ConnectionClosed):
            client.publish("x", "")
        time.sleep(0.5)  # a few failed attempts
        self.gateway = FakeGateway(KEY, NAMESPACE, port=port).start()
        self.addCleanup(self.gateway.stop)
        wait_until(lambda: len(connects) == 2 and client.connected, 10, "the reconnect")

        other, wills = self.client(), Inbox()
        other.subscribe("w", wills)
        other.publish("in", "again")
        self.assertEqual(inbox.get().payload, b"again")
        client.drop()
        self.assertEqual(wills.get().payload, b"offline")

    def test_disconnect_stops_reconnecting(self):
        client = self.client(reconnect=True, backoff=(0.05, 0.1))
        client.disconnect()
        time.sleep(0.4)
        self.assertFalse(self.gateway.sessions)
        client.connect()  # and it can be started again
        client.ping()

    def test_client_notices_a_gateway_that_stops_answering(self):
        """A connection that is open but dead: no PONG ever comes back."""
        server = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(server.close)
        held = []

        def mute():
            sock, _ = server.accept()
            held.append(sock)
            version = p.version_byte(NAMESPACE)
            connect = p.read_frame(sock, version, deadline=time.monotonic() + 3)
            sock.sendall(p.encode_plain(p.Frame(p.CHALLENGE, 1, 0, bytes(14)), version))
            p.read_frame(sock, version, deadline=time.monotonic() + 3)
            secrets = p.derive(KEY, NAMESPACE, connect.data[-6:], bytes(6), connect.data[:8], bytes(8))
            sock.sendall(p.Cipher(secrets.key_down).seal(
                p.Frame(p.CONNACK, 2, 1, p.connack_data(100)), version))

        threading.Thread(target=mute, daemon=True).start()
        client = Client("127.0.0.1", KEY, NAMESPACE, server.getsockname()[1], reconnect=False)
        client.connect()
        self.addCleanup(lambda: [s.close() for s in held])
        wait_until(lambda: not client.connected, 8, "the client to give up")


if __name__ == "__main__":
    unittest.main()
