"""A tiny in-process MQTT 3.1.1 broker for tests (asyncio in a thread; no dependencies).

Supports CONNECT, PUBLISH QoS 0/1, retained messages, SUBSCRIBE/UNSUBSCRIBE with + and #,
PING and DISCONNECT. Enough for nm-ota and the fake receiver; not a general broker.
"""
import asyncio
import threading


def _varint(n):
    out = bytearray()
    while True:
        b = n % 128
        n //= 128
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def _str(s):
    b = s.encode()
    return len(b).to_bytes(2, "big") + b


def matches(filt, topic):
    f, t = filt.split("/"), topic.split("/")
    for i, part in enumerate(f):
        if part == "#":
            return True
        if i >= len(t) or (part != "+" and part != t[i]):
            return False
    return len(f) == len(t)


class _Client:
    def __init__(self, writer):
        self.writer = writer
        self.subs = {}          # filter -> qos
        self.pid = 0

    def next_pid(self):
        self.pid = self.pid % 65535 + 1
        return self.pid


class MiniBroker:
    def __init__(self):
        self.retained = {}
        self.clients = set()
        self.published = []         # (topic, payload) log, for assertions
        self.loop = asyncio.new_event_loop()
        self.port = 0
        self._ready = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._server = None

    # ---- lifecycle
    def start(self):
        self._thread.start()
        self._ready.wait(5)
        return self

    def _run(self):
        asyncio.set_event_loop(self.loop)
        self._server = self.loop.run_until_complete(asyncio.start_server(self._handle, "127.0.0.1", 0))
        self.port = self._server.sockets[0].getsockname()[1]
        self._ready.set()
        self.loop.run_forever()

    def stop(self):
        async def shutdown():
            self._server.close()
            for c in list(self.clients):
                c.writer.close()
        asyncio.run_coroutine_threadsafe(shutdown(), self.loop).result(5)
        self.loop.call_soon_threadsafe(self.loop.stop)
        self._thread.join(5)

    def drop_clients(self):
        """Close every connection (a broker restart / network drop)."""
        async def drop():
            for c in list(self.clients):
                c.writer.close()
        asyncio.run_coroutine_threadsafe(drop(), self.loop).result(5)

    @property
    def url(self):
        return "mqtt://127.0.0.1:%d" % self.port

    # ---- protocol
    async def _handle(self, reader, writer):
        client = _Client(writer)
        self.clients.add(client)
        try:
            while True:
                first = (await reader.readexactly(1))[0]
                mult, length = 1, 0
                while True:
                    b = (await reader.readexactly(1))[0]
                    length += (b & 0x7F) * mult
                    mult *= 128
                    if not b & 0x80:
                        break
                body = await reader.readexactly(length) if length else b""
                kind = first >> 4
                if kind == 1:
                    writer.write(b"\x20\x02\x00\x00")
                elif kind == 3:
                    self._on_publish(client, first, body)
                elif kind == 8:
                    self._on_subscribe(client, body)
                elif kind == 10:
                    pid = body[:2]
                    n = 2
                    while n < len(body):
                        ln = int.from_bytes(body[n:n + 2], "big")
                        client.subs.pop(body[n + 2:n + 2 + ln].decode(), None)
                        n += 2 + ln
                    writer.write(b"\xb0\x02" + pid)
                elif kind == 12:
                    writer.write(b"\xd0\x00")
                elif kind == 14:
                    break
                await writer.drain()
        except (asyncio.IncompleteReadError, ConnectionError, OSError):
            pass
        finally:
            self.clients.discard(client)
            writer.close()

    def _on_publish(self, client, first, body):
        qos, retain = (first >> 1) & 3, bool(first & 1)
        tlen = int.from_bytes(body[:2], "big")
        topic = body[2:2 + tlen].decode()
        pos = 2 + tlen
        if qos:
            client.writer.write(b"\x40\x02" + body[pos:pos + 2])
            pos += 2
        payload = body[pos:]
        self.published.append((topic, payload))
        if retain:
            if payload:
                self.retained[topic] = payload
            else:
                self.retained.pop(topic, None)
        for c in list(self.clients):
            for filt, sqos in list(c.subs.items()):
                if matches(filt, topic):
                    self._deliver(c, topic, payload, min(qos, sqos), False)
                    break

    def _deliver(self, c, topic, payload, qos, retain):
        head = 0x30 | (qos << 1) | (1 if retain else 0)
        var = _str(topic) + (c.next_pid().to_bytes(2, "big") if qos else b"")
        c.writer.write(bytes([head]) + _varint(len(var) + len(payload)) + var + payload)

    def _on_subscribe(self, client, body):
        pid = body[:2]
        n, granted, new = 2, b"", []
        while n < len(body):
            ln = int.from_bytes(body[n:n + 2], "big")
            filt = body[n + 2:n + 2 + ln].decode()
            q = body[n + 2 + ln] & 3
            client.subs[filt] = min(q, 1)
            granted += bytes([min(q, 1)])
            new.append(filt)
            n += 3 + ln
        client.writer.write(b"\x90" + _varint(2 + len(granted)) + pid + granted)
        for filt in new:
            for topic, payload in list(self.retained.items()):
                if matches(filt, topic):
                    self._deliver(client, topic, payload, client.subs[filt], True)
