"""A real NMNW 1.1 node over the TCP link: a dimmable light that exists only here.

It follows spec/rules.yaml: presence (PRES-1..4), a manifest (MAN-1), retained
state (STATE-1, STATE-4) and set handling (SET-1..4), with `software` and
`types: ["light"]` in its status.
"""
from __future__ import annotations

import json
import logging
import re
import threading
from typing import Optional

from . import mpack
from .client import Client, Message, Will

log = logging.getLogger("nm_tcp.node")

SOFTWARE_ID = "nm-tcp-light"
SOFTWARE_VERSION = "1.0.0"
PAYLOAD_LIMIT = 2048
ADVERTISE_MS = 60000

# Numbers from spec/nmnw.yaml `enums`; the tests compare them with it.
KIND_VALUE = 0
ACCESS_READ_WRITE = 1
TYPE_BOOLEAN = 1
TYPE_INTEGER = 2
MANIFEST_ENCODING = 3
MANIFEST_DOCUMENT = 6

POWER = "light:power"
BRIGHTNESS = "light:brightness"


def decode_boolean(text: str) -> Optional[bool]:
    return {"true": True, "1": True, "false": False, "0": False}.get(text.lower())


def decode_brightness(text: str) -> Optional[int]:
    if not re.fullmatch(r"-?[0-9]+", text):
        return None
    value = int(text)
    return value if 0 <= value <= 255 else None


RESOURCES = {
    POWER: (TYPE_BOOLEAN, decode_boolean, lambda v: "true" if v else "false"),
    BRIGHTNESS: (TYPE_INTEGER, decode_brightness, str),
}


def default_address(client_id: bytes) -> str:
    return "TCP-NM-" + client_id.hex().upper()


class LightNode:
    def __init__(self, client: Client, address: Optional[str] = None, name: str = "TCP test light",
                 gateway_address: Optional[str] = None, advertise_ms: int = ADVERTISE_MS):
        self.client = client
        self.address = address or default_address(client.client_id)
        self.name = name
        self.gateway_address = gateway_address
        self.advertise_ms = advertise_ms
        self.values = {POWER: False, BRIGHTNESS: 128}
        self._stop = threading.Event()
        self._lock = threading.Lock()

    # --- documents -----------------------------------------------------------

    def status(self, online: bool) -> bytes:
        via = {"transport": "TCP"}
        gateway = self.gateway_address
        if not gateway and self.client.gateway_id:  # known once connected
            gateway = "ESP-NM-" + self.client.gateway_id.hex().upper()
        if gateway:
            via["gateway"] = gateway
        document = {"address": self.address, "online": online, "name": self.name, "via": via}
        if online:
            document.update(hardware="python",
                            software={"id": SOFTWARE_ID, "version": SOFTWARE_VERSION},
                            types=["light"])
        return json.dumps(document, separators=(",", ":")).encode()

    def manifest(self) -> bytes:
        entries = [[KIND_VALUE, name, ACCESS_READ_WRITE, kind, None, self.advertise_ms, None]
                   for name, (kind, _, _) in RESOURCES.items()]
        return mpack.pack([MANIFEST_ENCODING, MANIFEST_DOCUMENT, entries])

    def topic(self, suffix: str) -> str:
        return f"{self.address}/{suffix}"

    def _publish_state(self, name: str) -> None:
        text = RESOURCES[name][2](self.values[name])
        self.client.publish(self.topic(f"resource/{name}/state"), text, retain=True)

    def _will(self) -> Will:
        return Will(self.topic("status"), self.status(False))

    def announce(self, *_ignored) -> None:
        """PRES-2: status, then manifest, then every value."""
        # The will again, now that it can name the gateway we reached.
        self.client.set_will(self._will())
        with self._lock:
            self.client.publish(self.topic("status"), self.status(True), retain=True)
            self.client.publish(self.topic("manifest/msgpack"), self.manifest(), retain=True)
            for name in RESOURCES:
                self._publish_state(name)

    # --- incoming ------------------------------------------------------------

    def _on_set(self, message: Message) -> None:
        parts = message.topic.split("/")
        name = parts[2] if len(parts) == 4 else ""
        if message.retained or name not in RESOURCES or len(message.payload) > PAYLOAD_LIMIT:
            return
        try:
            value = RESOURCES[name][1](message.payload.decode())
        except UnicodeDecodeError:
            return
        if value is None:
            return
        with self._lock:
            self.values[name] = value
            log.info("%s set to %s", name, RESOURCES[name][2](value))
            self._publish_state(name)

    def _on_own_status(self, message: Message) -> None:
        """PRES-4: someone says we are gone while we are here."""
        if self._stop.is_set():
            return
        if message.payload:
            try:
                if json.loads(message.payload).get("online") is not False:
                    return
            except (ValueError, AttributeError):
                return
        self.client.publish(self.topic("status"), self.status(True), retain=True)

    # --- lifecycle -----------------------------------------------------------

    def start(self) -> None:
        self._stop.clear()
        self.client.set_will(self._will())  # PRES-1
        self.client.on_connect = self.announce
        self.client.subscribe(self.topic("resource/+/set"), self._on_set)
        self.client.subscribe(self.topic("status"), self._on_own_status)
        self.client.connect()
        if self.advertise_ms > 0:
            threading.Thread(target=self._advertise, daemon=True).start()

    def _advertise(self) -> None:
        while not self._stop.wait(self.advertise_ms / 1000):
            if self.client.connected:
                try:
                    with self._lock:
                        for name in RESOURCES:
                            self._publish_state(name)
                except Exception as error:  # a drop here is handled by the client
                    log.info("could not publish state: %s", error)

    def stop(self) -> None:
        """PRES-3: say goodbye, then disconnect."""
        self._stop.set()
        if self.client.connected:
            try:
                self.client.publish(self.topic("status"), self.status(False), retain=True)
            except Exception as error:
                log.info("could not publish offline status: %s", error)
        self.client.disconnect()
