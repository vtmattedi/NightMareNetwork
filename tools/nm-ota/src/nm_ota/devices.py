"""Find devices in the namespace from their retained status, info and ota/state topics."""
import json
import queue
import time
from dataclasses import dataclass, field

from .errors import NmOtaError


@dataclass
class Device:
    address: str
    status: dict = field(default_factory=dict)
    info: dict = field(default_factory=dict)
    state: dict = field(default_factory=dict)

    @property
    def label(self):
        return self.status.get("name") or ""

    @property
    def online(self):
        return self.status.get("online")

    @property
    def ota(self):
        return self.info.get("ota") or {}

    @property
    def chip(self):
        return self.ota.get("chip") or (self.info.get("hardware") or {}).get("chip") or ""

    @property
    def board(self):
        return self.ota.get("board") or (self.info.get("hardware") or {}).get("board") or ""

    @property
    def version(self):
        boot = self.state.get("boot") or {}
        return boot.get("running") or (self.info.get("build") or {}).get("version") or ""


def _json(payload):
    try:
        v = json.loads(payload.decode("utf-8"))
        return v if isinstance(v, dict) else {}
    except (ValueError, UnicodeDecodeError):
        return {}


def discover(bus, settle=0.6, first_wait=1.5, limit=6.0):
    """Collect retained documents until the flow of messages stops. Returns {address: Device}."""
    q = queue.Queue()
    subs = [bus.subscribe(f, q) for f in ("+/status", "+/info", "+/ota/state")]
    devices = {}
    start = time.monotonic()
    last = None
    try:
        while True:
            now = time.monotonic()
            quiet = settle if last is not None else first_wait
            wait = min(quiet - (now - (last if last is not None else start)), limit - (now - start))
            if wait <= 0:
                break
            try:
                topic, payload, _ = q.get(timeout=wait)
            except queue.Empty:
                break
            last = time.monotonic()
            address, _, rest = topic.partition("/")
            dev = devices.setdefault(address, Device(address))
            if rest == "status":
                dev.status = _json(payload)
            elif rest == "info":
                dev.info = _json(payload)
            elif rest == "ota/state":
                dev.state = _json(payload)
    finally:
        for s in subs:
            bus.unsubscribe(s)
    return devices


def resolve(bus, target, devices=None):
    devices = devices if devices is not None else discover(bus)
    if target in devices:
        return devices[target]
    hits = [d for d in devices.values() if d.label.lower() == target.lower()]
    if len(hits) == 1:
        return hits[0]
    if len(hits) > 1:
        raise NmOtaError("label %r matches several devices (%s); use the address" % (
            target, ", ".join(d.address for d in hits)))
    known = ", ".join(sorted(d.label or d.address for d in devices.values())) or "none found"
    raise NmOtaError("no device %r in the namespace (seen: %s)" % (target, known))
