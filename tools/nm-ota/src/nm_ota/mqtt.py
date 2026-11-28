"""MQTT access for the tool: a namespace-aware wrapper around paho-mqtt.

Topics are given namespace-relative (`<device>/ota/state`, see docs/protocols/topics.md) and the
`<root>/<ns>/` prefix is added and removed here, as the device library does.
"""
import queue
import ssl
import threading
import time
import uuid
from urllib.parse import urlparse

import paho.mqtt.client as paho

from .errors import NmOtaError


class Sub:
    """A subscription whose messages arrive in `q` as (relative_topic, payload, retained)."""

    def __init__(self, filt, q):
        self.filter = filt
        self.q = q


class Bus:
    def __init__(self, profile, password="", client_id=None):
        self.profile = profile
        self.prefix = "%s/%s/" % (profile.topic_root, profile.ns) if profile.ns else ""
        self.client_id = client_id or "%s-%s" % (profile.client_id_prefix, uuid.uuid4().hex[:10])
        self.connected = threading.Event()
        self.reconnects = 0                   # grows on every connect after the first
        self._ever = False
        self._subs = []
        self._lock = threading.Lock()
        self._acked = set()
        self._ack_cv = threading.Condition()
        self._last_error = ""

        url = urlparse(profile.broker if "://" in profile.broker else "mqtt://" + profile.broker)
        if url.scheme not in ("mqtt", "mqtts", "ssl", "tls"):
            raise NmOtaError("broker URL must start with mqtt:// or mqtts://, got %r" % profile.broker)
        tls = url.scheme != "mqtt"
        self._host = url.hostname or "localhost"
        self._port = url.port or (8883 if tls else 1883)
        c = paho.Client(paho.CallbackAPIVersion.VERSION2, client_id=self.client_id, protocol=paho.MQTTv311)
        if profile.username:
            c.username_pw_set(profile.username, password)
        if tls:
            try:
                c.tls_set(ca_certs=profile.ca or None, cert_reqs=ssl.CERT_REQUIRED)
            except (OSError, ssl.SSLError) as e:
                raise NmOtaError("cannot load the CA %r: %s" % (profile.ca, e))
        c.reconnect_delay_set(1, 8)
        c.max_inflight_messages_set(64)
        c.on_connect = self._on_connect
        c.on_disconnect = self._on_disconnect
        c.on_subscribe = self._on_subscribe
        c.on_connect_fail = self._on_connect_fail
        self._c = c

    # ------------------------------------------------------------------ lifecycle
    def connect(self, timeout=10.0):
        try:
            self._c.connect_async(self._host, self._port, keepalive=30)
        except (OSError, ValueError) as e:
            raise NmOtaError("cannot connect to %s: %s" % (self.profile.broker, e))
        self._c.loop_start()
        if not self.connected.wait(timeout):
            self._c.loop_stop()
            raise NmOtaError("cannot connect to %s within %.0f s%s" % (
                self.profile.broker, timeout, ": " + self._last_error if self._last_error else ""))
        return self

    def close(self):
        try:
            self._c.disconnect()
        except Exception:
            pass
        self._c.loop_stop()

    def __enter__(self):
        return self.connect()

    def __exit__(self, *exc):
        self.close()

    # ------------------------------------------------------------------ callbacks (paho thread)
    def _on_connect(self, client, userdata, flags, rc, props=None):
        if rc.is_failure:
            self._last_error = str(rc)
            return
        with self._lock:
            subs = list(self._subs)
        for s in subs:
            client.subscribe(self.prefix + s.filter, 1)
        if self._ever:
            self.reconnects += 1
        self._ever = True
        self.connected.set()

    def _on_connect_fail(self, client, userdata):
        self._last_error = "connection refused or unreachable"

    def _on_disconnect(self, client, userdata, flags, rc, props=None):
        self.connected.clear()

    def _on_subscribe(self, client, userdata, mid, rcs, props=None):
        with self._ack_cv:
            self._acked.add(mid)
            self._ack_cv.notify_all()

    # ------------------------------------------------------------------ api
    def topic(self, device, rel):
        return "%s%s/%s" % (self.prefix, device, rel)

    def subscribe(self, filt, q=None, wait=5.0):
        """Subscribe to a namespace-relative filter. Messages go to `q` (a new queue by default)."""
        sub = Sub(filt, q if q is not None else queue.Queue())
        plen = len(self.prefix)

        def deliver(client, userdata, msg):
            sub.q.put((msg.topic[plen:], bytes(msg.payload), bool(msg.retain)))

        self._c.message_callback_add(self.prefix + filt, deliver)
        with self._lock:
            self._subs.append(sub)
        if self.connected.is_set():
            result, mid = self._c.subscribe(self.prefix + filt, 1)
            if result == paho.MQTT_ERR_SUCCESS and wait:
                end = time.monotonic() + wait
                with self._ack_cv:
                    while mid not in self._acked and time.monotonic() < end:
                        self._ack_cv.wait(0.1)
        return sub

    def unsubscribe(self, sub):
        with self._lock:
            if sub in self._subs:
                self._subs.remove(sub)
        self._c.message_callback_remove(self.prefix + sub.filter)
        try:
            self._c.unsubscribe(self.prefix + sub.filter)
        except Exception:
            pass

    def publish(self, device, rel, payload, qos=1, retain=False):
        self.publish_abs_rel("%s/%s" % (device, rel), payload, qos, retain)

    def publish_abs_rel(self, rel_topic, payload, qos=1, retain=False):
        if isinstance(payload, str):
            payload = payload.encode()
        full = self.prefix + rel_topic
        if len(full) > 192:
            raise NmOtaError("topic %s is longer than 192 characters" % full)
        self._c.publish(full, payload, qos=qos, retain=retain)
