"""The test light is a valid spec 1.1 node. Compared against the files in spec/."""
import json
import re
import unittest

from support import SPEC, Inbox, LinkCase, wait_until

from nm_tcp import mpack
from nm_tcp.node import BRIGHTNESS, POWER, LightNode, decode_boolean, decode_brightness

try:
    import msgpack
    import yaml
except ImportError:  # only the tests need these
    msgpack = yaml = None


def spec(name):
    return yaml.safe_load((SPEC / name).read_text(encoding="utf-8"))


@unittest.skipUnless(msgpack, "needs msgpack and pyyaml")
class NodeOnTheWire(LinkCase):
    def setUp(self):
        super().setUp()
        self.observer = self.client()
        self.inbox = Inbox()
        self.observer.subscribe("TCP-NM-020000000001/#", self.inbox)
        self.node = LightNode(self.client(connect=False, client_id=bytes.fromhex("020000000001")))
        self.node.start()
        self.addCleanup(self.node.stop)
        self.announced = [self.inbox.get() for _ in range(4)]

    def state(self, name):
        return f"{self.node.address}/resource/{name}/state"

    def send_set(self, name, payload, retain=False):
        self.observer.publish(f"{self.node.address}/resource/{name}/set", payload, retain)

    def test_announces_status_then_manifest_then_state(self):
        self.assertEqual([m.topic.split("/", 1)[1] for m in self.announced],
                         ["status", "manifest/msgpack",
                          f"resource/{POWER}/state", f"resource/{BRIGHTNESS}/state"])
        for message in self.announced:
            self.assertIn(message.topic, self.gateway.retained)

    def test_status(self):
        status = json.loads(self.announced[0].payload)
        data = spec("nmnw.yaml")
        self.assertEqual(status["address"], self.node.address)
        self.assertIs(status["online"], True)
        self.assertEqual(status["types"], ["light"])
        self.assertRegex(status["software"]["id"], data["names"]["software_id_pattern"])
        self.assertIn(status["via"]["transport"], data["documents"]["status"]["via_transports"])
        self.assertNotIn("host", status)
        self.assertEqual(status["via"]["gateway"],
                         "ESP-NM-" + self.gateway.gateway_id.hex().upper())

    def test_manifest_satisfies_the_light_type(self):
        data, types = spec("nmnw.yaml"), spec("types.yaml")
        layout = data["documents"]["manifest"]
        encoding, document, entries = msgpack.unpackb(self.announced[1].payload)
        self.assertEqual((encoding, document),
                         (layout["encoding_version"], layout["document_version"]))
        by_name = {}
        for entry in entries:
            self.assertEqual(len(entry), len(layout["layout"]["value"]))
            by_name[entry[1]] = dict(zip(layout["layout"]["value"], entry))
        light = types["types"]["light"]
        declared = {**light["required"], **light["optional"]}
        self.assertTrue(set(light["required"]) <= set(by_name))
        for name, entry in by_name.items():
            wanted = declared[name]
            self.assertEqual(entry["kind"], data["enums"]["kind"][wanted["kind"]])
            self.assertEqual(entry["type"], data["enums"]["type"][wanted["type"]])
            self.assertEqual(entry["access"], data["enums"]["access"][wanted["access"]])
            self.assertGreater(entry["advertise_ms"], 0)

    def test_set_changes_state(self):
        for name, sent, expected in [(POWER, "true", b"true"), (POWER, "0", b"false"),
                                     (POWER, "TRUE", b"true"), (BRIGHTNESS, "5", b"5")]:
            self.send_set(name, sent)
            message = self.next_on(self.state(name))
            self.assertEqual(message.payload, expected)
            self.assertEqual(self.gateway.retained[self.state(name)], expected)

    def next_on(self, topic):
        while True:
            message = self.inbox.get()
            if message.topic == topic:
                return message

    def test_bad_sets_publish_nothing(self):
        for name, payload in [(POWER, "yes"), (POWER, ""), (BRIGHTNESS, "five"),
                              (BRIGHTNESS, "5.0"), (BRIGHTNESS, "256"), (BRIGHTNESS, "-1"),
                              (BRIGHTNESS, "1" * 2049), ("light:unknown", "true")]:
            self.send_set(name, payload)
        self.inbox.assert_quiet()

    def test_retained_set_is_ignored(self):
        self.node.stop()
        while not self.inbox.queue.empty():
            self.inbox.get()
        self.send_set(POWER, "true", retain=True)
        self.observer.ping()
        node = LightNode(self.client(connect=False, client_id=bytes.fromhex("020000000001")))
        seen = []
        handle = node._on_set

        def record(message):
            handle(message)
            seen.append(message)

        node._on_set = record
        node.start()
        self.addCleanup(node.stop)
        wait_until(lambda: seen, what="the retained set to be replayed")
        self.assertTrue(seen[0].retained)
        self.assertFalse(node.values[POWER])

    def test_republishes_online_when_told_it_is_offline(self):
        for payload in (json.dumps({"online": False}), ""):
            self.observer.publish(f"{self.node.address}/status", payload, retain=True)
            message = self.next_on(f"{self.node.address}/status")
            self.assertIs(json.loads(message.payload)["online"], True)

    def test_clean_stop_says_offline_once(self):
        self.node.stop()
        status = json.loads(self.inbox.get().payload)
        self.assertIs(status["online"], False)
        self.assertNotIn("software", status)
        self.inbox.assert_quiet()

    def test_crash_sends_the_will(self):
        self.node.client.ping()
        self.node.client.drop()
        message = self.inbox.get()
        self.assertEqual(message.topic, f"{self.node.address}/status")
        status = json.loads(message.payload)
        self.assertIs(status["online"], False)
        self.assertTrue(status["via"]["gateway"].startswith("ESP-NM-"))

    def test_gateway_address_can_be_overridden(self):
        self.node.gateway_address = "Gateway-Prime"
        self.assertEqual(json.loads(self.node.status(True))["via"]["gateway"], "Gateway-Prime")


@unittest.skipUnless(msgpack, "needs msgpack and pyyaml")
class Encoding(unittest.TestCase):
    def test_msgpack_matches_the_reference_library(self):
        values = [None, True, False, 0, 127, 128, 255, 256, 65535, 65536, 2**32, -1, -32, -33,
                  -128, -129, -32769, -(2**31) - 1, "", "a" * 31, "a" * 32, "a" * 256,
                  [], [1] * 15, [1] * 16, [[3, 6, ["x", None]]]]
        for value in values:
            self.assertEqual(mpack.pack(value), msgpack.packb(value), repr(value)[:40])

    def test_decoders_follow_spec_value_cases(self):
        decoders = {"boolean": decode_boolean, "integer": decode_brightness}
        for case in spec("cases/values.yaml")["cases"]:
            decode = decoders.get(case["type"])
            if not decode:
                continue
            if case["type"] == "integer" and re.fullmatch(r"-\d+", case["text"]):
                continue  # negative is a valid integer but outside the brightness range
            value = decode(case["text"])
            self.assertEqual(value is not None, case["accept"], case["id"])


if __name__ == "__main__":
    unittest.main()
