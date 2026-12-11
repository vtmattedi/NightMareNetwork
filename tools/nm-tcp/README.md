# nm-tcp

Python implementation of the encrypted TCP link in [`spec/links/tcp.md`](../../spec/links/tcp.md):
a client, a fake gateway, a test node and a check for a real gateway.

Needs Python 3 and `cryptography` (tested with Python 3.14).

## Publish something

Run these from `tools/nm-tcp`:

```sh
pip install -r requirements.txt
```

Without hardware, start the fake gateway in one terminal. The key is any text of 16 to 64 bytes
that both ends share:

```sh
python -m nm_tcp gateway --key "any-test-key-of-16-bytes-or-more"
```

Subscribe in a second terminal and publish in a third:

```sh
python -m nm_tcp sub "demo/#" --key "any-test-key-of-16-bytes-or-more"
python -m nm_tcp pub demo/hello "hi there" --key "any-test-key-of-16-bytes-or-more"
```

Against a real gateway, add its address and read the network key from your firmware's `creds.h`
(the `NM_ESPNOW_PSK` define), so that it never appears on a command line:

```sh
python -m nm_tcp pub demo/hello "hi there" --host 192.168.1.50 --key-header path/to/creds.h
```

## Options

Every command takes `--namespace` (default `home`, `""` for none), `--port` (default 7411) and one
of `--key-header <creds.h>`, `--key <text>` or the `NM_TCP_KEY` environment variable. `pub`, `sub`
and `node` take `--host` (default `127.0.0.1`).

Topics are relative to the namespace: write `demo/hello`, not `nm/home/demo/hello`.

| Command | Does |
| --- | --- |
| `pub <topic> [payload] [--retain]` | Publishes once. An empty retained payload clears the retained message |
| `sub <filter>...` | Prints messages until Ctrl+C, reconnecting if needed. MQTT `+` and `#` work |
| `node` | Runs a test light as a real node |
| `gateway [--listen 0.0.0.0]` | Runs the fake gateway |

## The test node

```sh
python -m nm_tcp node --host 192.168.1.50 --key-header path/to/creds.h
```

It is a spec 1.1 node: software `nm-tcp-light`, type `light`, with `light:power` (boolean) and
`light:brightness` (0 to 255), both writable, a manifest and a Last Will. It prints its address,
which looks like `TCP-NM-02A1B2C3D4E5`:

```sh
python -m nm_tcp pub TCP-NM-02A1B2C3D4E5/resource/light:power/set true --host ... --key-header ...
```

It keeps its client id in `nm-node.id` (change with `--id-file`), so it is the same node after a
restart. Its status stays retained on the broker after it stops, as for any node. To remove it,
publish an empty retained payload to its status, manifest and state topics.

`--gateway-address <name>` fills in `via.gateway`, which places the node under that gateway in the
tree. The handshake only gives the gateway's MAC, not its node address.

## Check a real gateway

```sh
python hardware_check.py --host 192.168.1.50 --namespace home --key-header path/to/creds.h
```

Prints PASS or FAIL for each behaviour and exits 0 only if all pass: handshake, wrong key, ping,
exchange between two sessions, no echo to the publisher, unsubscribe, retained replay, a burst in
order, the largest message, Last Will after a drop, no will after a clean disconnect, session
replacement, garbage and oversized frames, and the 5 s authentication timeout. It takes about
20 s, never prints the key, publishes only under `ESP-NM-TCPTEST000001/test/` and clears the
retained messages it leaves. It opens up to 3 sessions at once, so the gateway needs that many free
out of its 8.

## From Python

```python
from nm_tcp import Client, Will, key_from_header

client = Client("192.168.1.50", key_from_header("creds.h"), namespace="home",
                will=Will("my-thing/status", '{"address":"my-thing","online":false}'),
                on_connect=lambda c: c.publish("my-thing/status",
                                               '{"address":"my-thing","online":true}', retain=True))
client.subscribe("my-thing/resource/+/set", lambda m: print(m.topic, m.text, m.retained))
client.connect()          # raises AuthError or ConnectionClosed if it cannot
client.publish("my-thing/resource/x:y/state", "1", retain=True)
client.ping()             # returns once the gateway has everything sent before it
client.disconnect()       # clean: the will is discarded
```

- A lost connection is retried with a doubling delay (1 s up to 30 s). The will and the
  subscriptions are sent again. `reconnect=False` turns this off.
- `publish` is fire and forget, like MQTT QoS 0, and raises `ConnectionClosed` while disconnected.
- Callbacks run one at a time on their own thread, so they may call `publish` and `subscribe`.
- `client_id` (6 bytes) is random unless given. A real node passes the same one every run: the
  gateway then replaces its old session instead of holding two.
- `drop()` cuts the connection without saying goodbye, to test a will.

## Tests

```sh
pip install msgpack pyyaml
python -m unittest discover -s tests
```

They reproduce every vector in `spec/links/tcp-vectors.json`, run the client against the fake
gateway, check the test node against the files in `spec/`, and run `hardware_check.py` against the
fake gateway. About a minute. Without `msgpack` and `pyyaml` the node tests are skipped.

## The fake gateway

It implements the gateway side of the link, with no MQTT uplink and no ESP-NOW. Retained messages
live in memory. Where the specification does not say what a gateway does, it:

- answers a CONNECT for another namespace with `ERROR AUTH_FAILED`;
- answers a ninth session with an unencrypted `ERROR REJECTED` in place of CONNACK;
- answers a refused request with `ERROR` echoing its `messageId`, and keeps the session;
- answers a wrong `cid` or an unknown frame type with `ERROR`, then closes;
- forwards live messages with the retained flag clear, and sets it on replay, as MQTT does;
- removes a retained message when it gets an empty retained payload.
