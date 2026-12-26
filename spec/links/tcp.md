# NMNW link: TCP

Since spec 1.1. Test bytes: [tcp-vectors.json](tcp-vectors.json), made by [make_tcp_vectors.py](make_tcp_vectors.py). An implementation MUST reproduce them.

A node connects to a gateway over TCP and gets what an ESP-NOW child gets: publish, subscribe, retained replay and a Last Will. Both directions are encrypted. The frame header, frame types, error codes and handshake proof are the ESP-NOW ones.

## Connection

The gateway listens on TCP port **7411**. The node dials it, at an address from its configuration.

The key is the namespace's network key (the one ESP-NOW uses), 16 to 64 bytes.

All integers are little-endian.

## Frames

```text
handshake:  [ length u16 ][ header 10 ][ data ]
session:    [ length u16 ][ header 10 ][ encrypted data ][ tag 16 ]
```

`length` counts every byte after itself.

Header, 10 bytes: `messageId u16, version u8, type u8, cid u16, frameIndex u8, totalFrames u8, dataLength u16`.

- `version` is `0x20 | p`. The high nibble 2 means TCP framing. `p` is the NM protocol: 0 with an empty namespace, 1 otherwise. A receiver closes the connection on any other value.
- `frameIndex` is 0 and `totalFrames` is 1. TCP frames are never fragmented.
- `dataLength` is the length of the data before encryption (encryption does not change it) and is at most **8192**.

A receiver MUST check `length` before reading or allocating: `length` = 10 + `dataLength` in the handshake, 10 + `dataLength` + 16 in the session. Before authentication it MUST NOT accept `length` above 64.

## Handshake (not encrypted, no secrets in it)

| Step | Type | From | cid | Data |
| --- | --- | --- | --- | --- |
| 1 | CONNECT (1) | node | 0 | with a namespace: `clientNonce u64, capabilities u16, nsTag 4B, clientId 6B`; without: `clientNonce u64, capabilities u16, clientId 6B` |
| 2 | CHALLENGE (2) | gateway | 0 | `gatewayNonce u64, gatewayId 6B`. `messageId` echoes CONNECT |
| 3 | AUTH (3) | node | 0 | `proof 16B` |
| 4 | CONNACK (4) | gateway | new, not 0 | `capabilities u16, heartbeatMs u32`. **Encrypted.** `messageId` echoes AUTH |

- `clientId` is the node's MAC, or 6 random bytes it keeps across restarts.
- `gatewayId` is the gateway's base MAC.
- `nsTag` is the first 4 bytes of SHA-256(namespace).
- Nonces come from a cryptographic random generator and are new for every connection.
- `capabilities` is 0.

Let `context` = `[len(namespace) u8, namespace]` (nothing at all with an empty namespace) followed by `clientId, gatewayId, clientNonce, gatewayNonce`.

```text
proof     = HMAC-SHA256(key, "NM-AUTH"     | context)  first 16 bytes
keyUp     = HMAC-SHA256(key, "NM-TCP-UP"   | context)  all 32 bytes, node to gateway
keyDown   = HMAC-SHA256(key, "NM-TCP-DOWN" | context)  all 32 bytes, gateway to node
```

The gateway compares the proof in constant time. On a wrong proof, or a `nsTag` that is not its namespace's, it sends ERROR `AUTH_FAILED` and closes. It also closes a connection that has not authenticated within 5 s.

If the proof is right but there is no free session (and the `clientId` has none to replace), the gateway sends ERROR `REJECTED` and closes. It SHOULD send [BUSY](#refusal-busy) between the two.

An ERROR sent during the handshake, that is before CONNACK, is not encrypted.

A node that wants to fill `via.gateway` in its status uses `ESP-NM-` followed by `gatewayId` as 12 uppercase hex digits.

The node MUST decrypt CONNACK successfully before sending anything else. That proves the gateway holds the key.

## Encryption

Every frame from CONNACK on, in both directions, is **AES-256-GCM**:

| Input | Value |
| --- | --- |
| key | `keyUp` or `keyDown`, by direction |
| nonce (12 bytes) | `seq u64` followed by 4 zero bytes |
| additional data | the 2 `length` bytes followed by the 10 header bytes |
| plaintext | the data |
| tag | 16 bytes, appended |

`seq` starts at 0 in each direction and goes up by 1 for each frame. It is not sent: TCP keeps order. CONNACK is `seq` 0 of the gateway's direction.

A frame that fails to decrypt closes the connection with no reply. A sender closes the connection before `seq` reaches 2^32.

What this gives: nobody without the network key can read, forge, alter, reorder or replay traffic. What it does not give: forward secrecy. Someone who records traffic and later learns the network key can decrypt it.

## In a session

| Type | From | Data |
| --- | --- | --- |
| DISCONNECT (5) | node | empty |
| DISCONNECT (5) | gateway | `reason u8, retryAfter u16`. See [Goodbye](#goodbye-from-the-gateway) |
| PING (6) / PONG (7) | node / gateway | empty. PONG echoes `messageId` |
| SUBSCRIBE (8) / UNSUBSCRIBE (9) | node | the topic filter, as bytes |
| MESSAGE (10) | both | `flags u8` (bit 0 = retained), `topicLength u8`, topic, payload |
| LAST_WILL (11) | node | same layout as MESSAGE; `topicLength` 0 clears the will |
| ACK (12) | gateway | empty. Answers SUBSCRIBE, UNSUBSCRIBE and LAST_WILL, echoing `messageId` |
| ERROR (13) | gateway | `code u8` |

Error codes: 1 `AUTH_FAILED`, 2 `UNSUPPORTED_VERSION`, 3 `INVALID_SESSION`, 4 `INVALID_FRAME`, 5 `NOT_CONNECTED`, 6 `REJECTED` (a well-formed request refused, such as a full subscription table).

- Topics are relative to the namespace (no `nm/<namespace>/` prefix). With the prefix added they must still fit in **192** bytes (rule TOP-2); the gateway drops a publish that does not. This differs from ESP-NOW, which packs the topic length into 6 bits.
- ERROR echoes the `messageId` of the frame it answers. `REJECTED` leaves the session open; every other error closes it.
- A published topic has no wildcards. A subscribe filter may use MQTT's `+` and `#`.
- Every session frame carries the `cid` from CONNACK.

## Goodbye from the gateway

A gateway that is about to stop serving the link on purpose (the downlink is switched off, it restarts, it shuts down) SHOULD tell each session before closing it, so the node does not have to wait for a timeout.

For each session it:

1. publishes the session's Last Will, if it has one, and forgets it;
2. sends DISCONNECT, encrypted like any session frame, with `reason u8, retryAfter u16`;
3. closes the connection.

It publishes the will because the node really does become unreachable through this gateway. It does so **before** sending DISCONNECT, so that whatever the node publishes over another path afterwards, its `online` status included, is newer than the will.

A node that receives it closes the connection, does not send DISCONNECT back, and SHOULD NOT dial this gateway again for `retryAfter` seconds. A node with another way to the network uses it meanwhile. A node MUST ignore data after the first 3 bytes.

| `reason` | Name | Meaning |
| --- | --- | --- |
| 0 | `UNSPECIFIED` | |
| 1 | `DOWNLINK_OFF` | this link was switched off at the gateway |
| 2 | `RESTARTING` | the gateway is restarting |
| 3 | `STOPPING` | the gateway service is stopping |
| 4 | `SESSIONS_FULL` | no free session |

A node treats a value it does not know as `UNSPECIFIED`.

## Refusal: BUSY

BUSY (type 15) says "I hear you but cannot serve you now". Data: `reason u8, retryAfter u16`, the same as the gateway's DISCONNECT.

It only occurs **in the handshake**, so it is not encrypted, and its `cid` is 0. The gateway sends ERROR `REJECTED` first, then BUSY, then closes: a node that does not know BUSY has already read the ERROR.

A node that has read ERROR `REJECTED` during the handshake MAY read one more frame. If it is BUSY, the node waits `retryAfter` seconds before dialling this gateway again. If the connection just closes, the node uses its normal backoff.

Because BUSY is not authenticated, a node MUST NOT let it do more than delay the next attempt, and SHOULD cap that delay (60 s is enough).

## Gateway behaviour

- A session silent for 3 heartbeats (`heartbeatMs`, default 15000) is dropped.
- A session that ends **without** a DISCONNECT from the node publishes its Last Will. The node's DISCONNECT discards it. A session the gateway ends with its own DISCONNECT has had its will published first.
- A new session with the same `clientId` replaces the old one **without** publishing the old will. The old one is only replaced once the new one has authenticated.
- On SUBSCRIBE the gateway sends the ACK, then the matching retained messages it holds, with the retained flag set. A message forwarded live has the flag clear, as in MQTT, so a live `set` is never mistaken for a retained one (rule SET-1).
- A retained publish with an empty payload removes what was retained on that topic.
- A message is never sent back to the session that published it.
- A TCP session is an ingress like an ESP-NOW session: what it publishes reaches matching subscribers on every ingress and goes to the uplink.

## Limits

| | TCP | ESP-NOW, for comparison |
| --- | --- | --- |
| Sessions | 8 | 64, together with TCP; 16 with firmware before sealed sessions |
| Subscriptions per session | 128 | 32 |
| Topic | 192 bytes | 63 bytes |
| Data per message | 8192 bytes | fragmented, 220 per frame |
