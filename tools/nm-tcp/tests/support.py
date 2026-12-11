"""Shared helpers for the tests."""
import queue
import sys
import time
import unittest
from pathlib import Path

TOOL = Path(__file__).resolve().parents[1]
SPEC = TOOL.parents[1] / "spec"
sys.path.insert(0, str(TOOL))

from nm_tcp import Client, FakeGateway  # noqa: E402

KEY = b"test-only-key-0123456789abcdef!!"
NAMESPACE = "home"


def wait_until(condition, timeout=5.0, what="condition"):
    deadline = time.monotonic() + timeout
    while not condition():
        if time.monotonic() > deadline:
            raise AssertionError(f"timed out waiting for {what}")
        time.sleep(0.01)


class Inbox:
    def __init__(self):
        self.queue = queue.Queue()

    def __call__(self, message):
        self.queue.put(message)

    def get(self, timeout=3.0):
        try:
            return self.queue.get(timeout=timeout)
        except queue.Empty:
            raise AssertionError("no message arrived") from None

    def assert_quiet(self, seconds=0.3):
        try:
            message = self.queue.get(timeout=seconds)
        except queue.Empty:
            return
        raise AssertionError(f"unexpected message on {message.topic}: {message.payload[:60]!r}")


class LinkCase(unittest.TestCase):
    gateway_options: dict = {}

    def setUp(self):
        self.gateway = FakeGateway(KEY, NAMESPACE, **self.gateway_options).start()
        self.addCleanup(self.gateway.stop)

    def client(self, connect=True, **options):
        options.setdefault("reconnect", False)
        options.setdefault("timeout", 5.0)
        key = options.pop("key", KEY)
        namespace = options.pop("namespace", NAMESPACE)
        client = Client("127.0.0.1", key, namespace, self.gateway.port, **options)
        self.addCleanup(client.disconnect)
        if connect:
            client.connect()
        return client
