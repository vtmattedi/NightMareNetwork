"""Every vector in spec/links/session-vectors.json, byte for byte."""
import json
import socket
import struct
import threading
import unittest

from support import SPEC, Inbox, wait_until

from nm_tcp import Client, FakeGateway, Will
from nm_tcp import protocol as p

V = json.loads((SPEC / "links" / "session-vectors.json").read_text(encoding="utf-8"))
KEY = V["key_ascii"].encode()
NS = V["namespace"]
CLIENT_ID = bytes.fromhex(V["client_id"])
GATEWAY_ID = bytes.fromhex(V["gateway_id"])
CLIENT_NONCE = struct.pack("<Q", int(V["client_nonce"], 16))
GATEWAY_NONCE = struct.pack("<Q", int(V["gateway_nonce"], 16))
NODE = "ESP-NM-48E7299FEB48"
WILL = b'{"address":"ESP-NM-48E7299FEB48","online":false}'
STEPS = {step["name"]: step for step in V["steps"]}

# The data of every step, built from its meaning.
DATA = {
    "CONNECT": p.connect_data(CLIENT_NONCE, NS, CLIENT_ID),
    "CHALLENGE": p.challenge_data(GATEWAY_NONCE, GATEWAY_ID),
    "CONNACK": p.connack_data(15000),
    "LAST_WILL": p.message_data(f"{NODE}/status", WILL, True),
    "ACK": b"",
    "SUBSCRIBE": f"{NODE}/resource/+/set".encode(),
    "ACK_SUBSCRIBE": b"",
    "MESSAGE_UP": p.message_data(f"{NODE}/resource/led:power/state", b"true", True),
    "MESSAGE_DOWN": p.message_data(f"{NODE}/resource/led:power/set", b"false", False),
    "PING": b"",
    "PONG": b"",
    "DISCONNECT": b"",
    "GOODBYE": p.reason_data(p.RESTARTING, 3),
}


class Derivation(unittest.TestCase):
    def test_secrets(self):
        secrets = p.derive(KEY, NS, CLIENT_ID, GATEWAY_ID, CLIENT_NONCE, GATEWAY_NONCE)
        self.assertEqual(secrets.proof.hex(), V["proof"])
        self.assertEqual(secrets.key_up.hex(), V["key_up"])
        self.assertEqual(secrets.key_down.hex(), V["key_down"])
        self.assertEqual(p.ns_tag(NS).hex(), V["ns_tag"])


class Frames(unittest.TestCase):
    def test_every_step_is_encoded_and_decoded(self):
        secrets = p.derive(KEY, NS, CLIENT_ID, GATEWAY_ID, CLIENT_NONCE, GATEWAY_NONCE)
        keys = {"to_gateway": secrets.key_up, "to_node": secrets.key_down}
        sealers = {d: p.Cipher(k) for d, k in keys.items()}
        openers = {d: p.Cipher(k) for d, k in keys.items()}
        data = dict(DATA, AUTH=secrets.proof)
        self.assertEqual(set(data), set(STEPS), "a vector step has no test")
        version = p.version_byte(NS)
        for step in V["steps"]:
            with self.subTest(step["name"]):
                self.assertEqual(data[step["name"]].hex(), step["data"])
                frame = p.Frame(step["type"], step["message_id"], step["cid"], data[step["name"]])
                direction = step["direction"]
                if step["encrypted"]:
                    self.assertEqual(sealers[direction].counter, step["counter"])
                    wire = sealers[direction].seal(frame, version)
                else:
                    wire = p.encode_plain(frame, version)
                self.assertEqual(wire.hex(), step["wire"])

                left, right = socket.socketpair()
                with left, right:
                    left.sendall(bytes.fromhex(step["wire"]))
                    cipher = openers[direction] if step["encrypted"] else None
                    self.assertEqual(p.read_frame(right, version, cipher), frame)


class Tap:
    """A TCP proxy that records the bytes going each way."""

    def __init__(self, target_port):
        self.sent = {"to_gateway": bytearray(), "to_node": bytearray()}
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.target_port = target_port
        self.sockets = []
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        node, _ = self.listener.accept()
        gateway = socket.create_connection(("127.0.0.1", self.target_port))
        self.sockets = [node, gateway]
        for source, sink, name in ((node, gateway, "to_gateway"), (gateway, node, "to_node")):
            threading.Thread(target=self._pump, args=(source, sink, name), daemon=True).start()

    def _pump(self, source, sink, name):
        try:
            while chunk := source.recv(4096):
                self.sent[name] += chunk
                sink.sendall(chunk)
            sink.shutdown(socket.SHUT_WR)
        except OSError:
            pass

    def close(self):
        for sock in [self.listener, *self.sockets]:
            sock.close()


class LiveSession(unittest.TestCase):
    """The real Client and FakeGateway, with fixed nonces, put exactly the vectors on the wire."""

    def test_whole_conversation(self):
        gateway = FakeGateway(KEY, NS, gateway_id=GATEWAY_ID, first_cid=V["cid"],
                              nonce_source=lambda _: GATEWAY_NONCE).start()
        self.addCleanup(gateway.stop)
        tap = Tap(gateway.port)
        self.addCleanup(tap.close)
        inbox = Inbox()
        client = Client("127.0.0.1", KEY, NS, tap.port, CLIENT_ID,
                        will=Will(f"{NODE}/status", WILL, retain=True), reconnect=False,
                        nonce_source=lambda _: CLIENT_NONCE)
        client.subscribe(f"{NODE}/resource/+/set", inbox)
        client.connect()
        self.addCleanup(client.disconnect)
        client.publish(f"{NODE}/resource/led:power/state", b"true", retain=True)
        wait_until(lambda: gateway.uplink, what="the publish")
        # The vectors use messageId 6 for the gateway's message and 7 for the ping.
        gateway.sessions[CLIENT_ID].next_message_id = 6
        gateway.publish(f"{NODE}/resource/led:power/set", b"false")
        self.assertEqual(inbox.get().payload, b"false")
        client._session.link.next_message_id = 7
        client.ping()
        client.disconnect()
        wait_until(lambda: not gateway.sessions, what="the disconnect")

        # Everything but the goodbye, which this gateway does not say here.
        for direction, recorded in tap.sent.items():
            with self.subTest(direction):
                expected = "".join(s["wire"] for s in V["steps"] if s["direction"] == direction and s["name"] != "GOODBYE")
                wait_until(lambda: len(recorded) >= len(expected) // 2, what="all bytes")
                self.assertEqual(bytes(recorded).hex(), expected)


if __name__ == "__main__":
    unittest.main()
