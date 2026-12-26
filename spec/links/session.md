# NMNW session: what every link to a gateway carries

Since spec 1.2. A node logs in to a gateway and talks to it the same way on every link: the same header, login, encryption, frames and goodbye. [ESP-NOW](espnow.md) and [TCP](tcp.md) only say how a frame gets across. Behaviour is in rules LINK-1 to LINK-12, and the numbers are in [nmnw.yaml](../nmnw.yaml) under `session`.

Test bytes: [session-vectors.json](session-vectors.json), made by [make_vectors.py](make_vectors.py). An implementation MUST reproduce them. `frame` is the frame of this page; `wire` is the same frame on TCP.

All integers are little-endian.

## Frame

```text
login:       [ header 10 ][ data ]
in session:  [ header 10 ][ counter u32 ][ encrypted data ][ tag 16 ]
```

Header: `messageId u16, version u8, type u8, cid u16, frameIndex u8, totalFrames u8, length u16`.

- `version` has two halves. High: 0 for a readable frame, 3 for an encrypted one. Low: the protocol, 1 with a namespace and 0 without. A node takes only its own protocol.
- `cid` is the session. It is 0 in the login; CONNACK brings it.
- `length` counts everything after the header.
- An answer repeats the `messageId` of what it answers.
- `frameIndex` and `totalFrames` split a MESSAGE that does not fit one frame of the link. Every other frame has 0 and 1.

## Login

| Frame | From | Readable | Data |
| --- | --- | --- | --- |
| CONNECT (1) | node | yes | `clientNonce u64, capabilities u16, nsTag 4B, clientId 6B`. Without a namespace there is no `nsTag` |
| CHALLENGE (2) | gateway | yes | `gatewayNonce u64, gatewayId 6B` |
| AUTH (3) | node | yes | `proof 16B` |
| CONNACK (4) | gateway | encrypted | `capabilities u16, heartbeatMs u32`, and the new `cid` in the header |

- `clientId` is the node's MAC, or 6 random bytes it keeps across restarts. `gatewayId` is the gateway's MAC.
- `nsTag` is the first 4 bytes of SHA-256(namespace).
- Nonces come from a cryptographic random generator and are new for each login.
- `capabilities` is 4 (SEALED) from both sides. A gateway does not serve a node without it, except old boards on ESP-NOW. A node leaves a gateway without it.
- The session is in use once CONNACK has arrived. A CONNACK that does not decrypt is not from a gateway that holds the key.
- A gateway ends a login that takes more than 5 s.

What a gateway answers instead:

- **Nothing** to a CONNECT with another `nsTag`.
- **ERROR** `AUTH_FAILED` to a wrong proof, which it compares in constant time.
- **BUSY** when it cannot take the node now.

## Keys

`context` = `[len(namespace) u8, namespace]` (nothing at all without a namespace), then `clientId, gatewayId, clientNonce, gatewayNonce`.

```text
proof   = HMAC-SHA256(network key, "NM-AUTH" | context)   first 16 bytes
keyUp   = HMAC-SHA256(network key, "NM-UP"   | context)   32 bytes, node to gateway
keyDown = HMAC-SHA256(network key, "NM-DOWN" | context)   32 bytes, gateway to node
```

The network key is 16 to 64 bytes, one for each namespace.

## Encryption

Every frame from CONNACK on is AES-256-GCM:

| Input | Value |
| --- | --- |
| key | `keyUp` or `keyDown`, by direction |
| nonce (12 bytes) | the counter, then 8 zero bytes |
| additional data | the 10 header bytes, exactly as sent |
| tag | 16 bytes, at the end |

The counter starts at 1 in each direction and goes up by 1 for each frame. No counter is used twice: a session ends before it runs out. A receiver takes each one once.

Nobody without the network key can read, forge, alter or repeat a frame. There is no forward secrecy: whoever records a session and later learns the network key can read it.

## In a session

| Frame | From | Data |
| --- | --- | --- |
| DISCONNECT (5) | node | empty |
| DISCONNECT (5) | gateway | `reason u8, retryAfter u16` |
| PING (6), PONG (7) | node, gateway | empty |
| SUBSCRIBE (8), UNSUBSCRIBE (9) | node | the topic filter |
| MESSAGE (10) | both | `flags u8` (bit 0 = retained), `topicLength u8`, topic, payload |
| LAST_WILL (11) | node | as MESSAGE. `topicLength` 0 clears it |
| ACK (12) | gateway | empty. Answers SUBSCRIBE, UNSUBSCRIBE and LAST_WILL |
| ERROR (13) | gateway | `code u8` |

FORWARD (14) is reserved.

- A topic leaves out root and namespace. With them it fits in 192 bytes; a gateway drops a longer one.
- A published topic has no wildcards. A filter may use `+` and `#`.
- ERROR codes: 1 `AUTH_FAILED`, 2 `UNSUPPORTED_VERSION`, 3 `INVALID_SESSION`, 4 `INVALID_FRAME`, 5 `NOT_CONNECTED`, 6 `REJECTED`. `REJECTED` refuses one request. Any other ends the session.
- A gateway that hears nothing for 4 heartbeats ends the session and publishes its Last Will.

## Goodbye and BUSY

A gateway that stops a link on purpose publishes the Last Wills first, then sends DISCONNECT. The node leaves it alone for `retryAfter` seconds, 60 at most, and does not answer.

BUSY (15) answers CONNECT or AUTH. It is readable, has `cid` 0, and carries the same data. Anyone could have sent it, so a node waits 30 s at most, and it never touches a session.

| `reason` | Name | Meaning |
| --- | --- | --- |
| 0 | `UNSPECIFIED` | also any value the node does not know |
| 1 | `DOWNLINK_OFF` | this link was switched off at the gateway |
| 2 | `RESTARTING` | the gateway is restarting |
| 3 | `STOPPING` | the gateway service is stopping |
| 4 | `SESSIONS_FULL` | no room for another node |
