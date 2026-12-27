---
title: ESP-NOW protocol
description: Frames, discovery, the authenticated handshake, session encryption, and fragmentation between devices and the Gateway.
section: modules
order: 46
---

# ESP-NOW connection protocol

Status: **pre-freeze**. Two NM protocol versions exist and a node speaks exactly
one of them:

| NM protocol | Spoken by | Handshake |
|---:|---|---|
| `0` | a node with an **empty** namespace (legacy) | the original handshake, unchanged |
| `1` | a node with a **namespace** | the namespaced handshake ([below](#namespaced-handshake-nm-protocol-1)) |

There is no negotiation and no fallback: a namespace migrates as a whole, its
gateway and its devices flashed together. No compatibility with the earlier
(unversioned-session) ESP-NOW frames either.

This is the contract between a NightMareNetwork device (`Network/EspNow/`) and
the Nightmare Gateway. The wire definitions live in
`Network/EspNow/NightMareEspNow/Frame.*` and the handshake crypto in
`NightMareEspNow/Auth.*`. There is one copy of those four files: the gateway
(Holmes) consumes them through its `nightmarenetwork` submodule, so a change
here reaches both ends once the consumers are bumped.

What a current board and gateway say to each other is the session every link
shares, specified in [spec/links/session.md](../../spec/links/session.md); what the
radio adds is in [spec/links/espnow.md](../../spec/links/espnow.md). Those two are the
contract. This page explains the implementation, and is the reference for **older
firmware**, whose sessions the radio encrypts. Where it says LMK, PMK, "encrypted peer"
or SECURING, it speaks of those.

Scope: connection, authentication, session identity and link encryption. What
travels inside a session (topics, retained flag, last will) is unchanged, and
`NightMare::Message` knows nothing about sessions.

## Frame header

10 bytes, packed, little-endian:

| Offset | Field         | Type       | Meaning |
|-------:|---------------|------------|---------|
| 0      | `messageId`   | `uint16_t` | Request/response correlation. Fragments of one MESSAGE share it. |
| 2      | `version`     | `uint8_t`  | High nibble: ESP-NOW framing version. Low nibble: NM protocol version. |
| 3      | `type`        | `uint8_t`  | `FrameType` |
| 4      | `cid`         | `uint16_t` | Session id. `0` = no session. |
| 6      | `frameIndex`  | `uint8_t`  | `0..totalFrames-1` |
| 7      | `totalFrames` | `uint8_t`  | `1` except for a fragmented MESSAGE (up to 255, about 61 KB at V1). |
| 8      | `length`      | `uint16_t` | Data bytes after the header. |

**Version byte.** `makeVersion(espNow, nm) = (espNow << 4) | nm`.

- ESP-NOW framing (`EspNowFrameVersion`): `V1 = 0` is the 250-byte ESP-NOW
  payload (240 data bytes per frame). `V2 = 1` is the 1470-byte payload. V2 is
  reserved as a capability only: nothing sends it and it is rejected on
  receipt. `2` was the TCP link's own framing and is not used again. `SEALED = 3` is
  a session frame that we encrypted, on any link, see [sealed sessions](#sealed-sessions).
- NM protocol: `0` is the legacy contract (empty namespace), `1` the namespaced
  handshake. The version byte of a v0 frame is `0x00`, of a v1 frame `0x01`.
  A node validates against its own version only (`activeProtocolVersion()`,
  set once at init from the namespace): a frame of the other version fails
  `validateFrame()` as `UNSUPPORTED_PROTOCOL`.

## Frame types

| Value | Type        | Direction | cid | Data | Encrypted |
|------:|-------------|-----------|-----|------|-----------|
| 0  | BEACON      | gateway → broadcast | 0 | `[count][EspNowFrameVersion…][idLength][gatewayId][bootGeneration:8]` | no |
| 1  | CONNECT     | client → broadcast  | 0 | v0: `ConnectPayload` (10). v1: `ConnectPayloadV1` (20) | no |
| 2  | CHALLENGE   | gateway → client    | 0 | `ChallengePayload` (14); older firmware the nonce alone (8) | no |
| 3  | AUTH        | client → gateway    | 0 | `AuthPayload` (16) | no |
| 4  | CONNACK     | gateway → client    | new cid | `ConnAckPayload` (6) | sealed; to older firmware no |
| 5  | DISCONNECT  | client → gateway    | cid | — | yes |
| 5  | DISCONNECT  | gateway → client    | cid | `reason, retryAfterS` (3); to older firmware `GoodbyePayload` (11), [below](#goodbye-the-gateway-ends-a-session) | yes |
| 6  | PING        | client → gateway    | cid | — | yes |
| 7  | PONG        | gateway → client    | cid | — | yes |
| 8  | SUBSCRIBE   | client → gateway    | cid | topic filter | yes |
| 9  | UNSUBSCRIBE | client → gateway    | cid | topic filter | yes |
| 10 | MESSAGE     | both                | cid | `[flags u8][topicLen u8][topic][payload]`; older firmware `[retained:1][reserved:1][topicLen:6][topic][payload]` | yes |
| 11 | LAST_WILL   | client → gateway    | cid | same encoding as MESSAGE; topic length 0 clears the will | yes |
| 12 | ACK         | gateway → client    | cid | — | yes |
| 13 | ERROR       | gateway → client    | any | `[ErrorCode]` (1) | if a session key is installed |
| 14 | FORWARD     | reserved (R1 relay) | cid | `[clientMac:6][inner frame]`, see below | yes |
| 15 | BUSY        | gateway → client    | 0 | `BusyPayload` (3), [below](#busy-the-gateway-cannot-serve-a-device-now) | no |

Replies echo the request's `messageId`: CHALLENGE echoes CONNECT, CONNACK
echoes AUTH, PONG echoes PING, and ACK/ERROR echo the frame they answer.

**Validation.** Every packet is checked before any payload is read
(`validateFrame()`):

- at least a header, and `length` equal to the bytes that follow it;
- V1 framing and the node's own NM protocol (`0` legacy, `1` namespaced);
- a known type; FORWARD is known but reserved, and is reported as unsupported
  (below) rather than accepted;
- `totalFrames ≠ 0`, `frameIndex < totalFrames`, and only MESSAGE may be
  fragmented;
- the cid rule for the type: handshake types carry `0`, CONNACK and session
  types carry a non-zero cid, and ERROR may carry either;
- exact payload size for fixed-size types; DISCONNECT is empty, or 3 or 11 bytes.

Anything else is dropped. The gateway answers a bad frame only when it comes
from a MAC that holds a session.

**Reserved: FORWARD (14) and the RELAY capability.** Both are space held for a
trusted relay (see "Future: R1 trusted relay"); nothing sends or parses them yet.

- `FORWARD` is an envelope: `data = [clientMac:6][one inner frame]`, the inner
  frame being a complete `FrameHeader` plus its data, so it fits in
  `MaxFrameDataSize - 6 = 234` bytes. The envelope itself carries the relay's
  session cid and is encrypted with the relay's session key. `FrameHeader` stays
  10 bytes.
- `CAPABILITY_RELAY` is bit 1 (`1 << 1`) of the `capabilities` field in CONNECT
  and CONNACK (bit 0 is `CAPABILITY_FRAME_V2`). Nothing advertises it yet.
- A gateway that receives FORWARD treats it as an unsupported request.
  `validateFrame()` returns `UNSUPPORTED_TYPE`, so the frame never reaches
  payload handling. If the sender holds a live, unsuspended session the gateway
  answers `ERROR UNSUPPORTED_VERSION` (cid of that session, `messageId` 0);
  from any other sender it stays silent, like for every other invalid frame.
  The same applies to a client that receives one: it drops it.

## Sealed sessions

Current firmware encrypts session frames itself, with AES-256-GCM, instead of
leaving it to the radio. Older firmware still connects, the way the rest of this
document calls "encrypted with the LMK".

**Why.** The radio encrypts per peer and holds 20 peers, at most 17 of them
encrypted, so one session needed one peer for as long as it lasted. A sealed
session needs a peer only while something is being sent to it, so the number of
sessions no longer depends on the radio. It also lets the receiver tell that a
frame is genuine, which ESP-IDF does not report for the radio's encryption.

**Agreeing.** The client sets `CAPABILITY_SEALED` (bit 2) in CONNECT, and sends its id
also without a namespace. The gateway answers with its own id in CHALLENGE, and sets the
bit in CONNACK, which is the first sealed frame.

| | Older gateway | Current gateway |
|---|---|---|
| **Older board** | radio encryption | radio encryption, unless `gateway:downlink:espnow:old_encryption` is false: then BUSY |
| **Current board** | refused by the board, which leaves that gateway alone for 30 s | sealed |

So update gateways before boards. A board knows an older gateway by its 8-byte CHALLENGE
and never falls back: that frame is not authenticated, and falling back would let anyone
nearby undo the encryption.

**In use at once.** Both ends have the keys when AUTH is sent. The gateway's session is
CONNECTED once it has verified AUTH, and the board's once CONNACK has opened. There is no
SECURING step; the board pings right away only to learn the round trip time.

**Keys, frame and counter** are in the specification. The code is `NightMareEspNow/Seal.*`
here and `Network/Tcp/NmTcpCodec.*` for TCP, whose frames are larger; `tests/host/tcp`
checks that both make the same bytes.

- In a sealed session an unsealed frame does nothing, on either side. Only a
  BEACON still counts, for its boot generation. A spoofed CONNECT no longer
  pauses the session.
- A fragment holds 220 bytes instead of 240, and so does a Last Will. A board
  whose offline status is longer leaves its will as just `address` and `online`.
- Topics may have up to 192 bytes, root and namespace included, as on TCP. A message on
  a longer topic than 63 bytes is not passed to boards with older firmware.
- The goodbye needs no tag: that it opens proves who sent it.

**Peers at the gateway.** Handshakes and sealed sessions share whatever the peer
table has left; the least recently used gives way. Older boards keep an encrypted
peer each.

## Handshake

```
Gateway                              Client
   | -------- BEACON (broadcast) ------> |   every 5 s
   | <------- CONNECT (broadcast) ------ |   fresh clientNonce
   | -------- CHALLENGE ---------------> |   fresh gatewayNonce
   | <------- AUTH --------------------- |   proof
   | -------- CONNACK(cid) ------------> |   last plaintext frame
   |     both derive + install the LMK    |
   | <======= PING(cid) encrypted ====== |
   | ======== PONG(cid) encrypted ======> |
   |              CONNECTED               |
```

The client always broadcasts CONNECT. This does two jobs:

- It is the discovery probe: a CHALLENGE reply reveals the gateway's address.
- It reaches a gateway that still holds an encrypted peer for this MAC from a
  session the client has lost, for example because the client rebooted.
- The appended stable gateway id is the same id used by MQTT gateway topics.
  It correlates discovery with retained readiness but is public metadata, not
  authentication; only the PSK handshake authenticates the peer.
- A client whose gateway answered the CONNECT before any beacon arrived has no
  gateway id yet. It takes it from that gateway's next beacon and publishes its
  status and Last Will again with `via.gateway`.
- The appended boot generation is a hardware-random 64-bit value created once
  inside NMNW on each gateway boot. Legacy beacons may omit it.

**An existing session survives the handshake; only a verified AUTH replaces
it.** A CONNECT proves nothing — anyone in radio range can send one — so it
never costs a session anything. When the sender MAC already has a session, the
gateway:

1. keeps the session, with its cid, subscriptions and last will;
2. turns the peer back to plaintext, because the device asking for a handshake
   cannot hold the current session's key, and **suspends** the session for the
   duration: nothing is delivered to it, and nothing claiming to be it is
   accepted (silently — an error here would tell the real device to tear down a
   session it is about to get back);
3. runs CHALLENGE and AUTH in plaintext.

Then one of two things happens:

- **AUTH verifies.** The sender holds the network key, so it is the device.
  Only now is the old session dropped, without firing its last will, and
  replaced by a new one with a fresh cid. The client restores its last will,
  then its CONNECTED event tells each logical owner to reinstall its own
  subscriptions. Replacing needs no room in the session table, so a device can
  always reconnect even when the gateway is full.
- **AUTH fails, or the handshake times out (5 s).** The session resumes exactly
  as it was, its key put back on the peer. Nothing was lost.

- *Benefit:* a client that rebooted and lost its cid and LMK recovers as soon
  as it proves itself, without waiting out the session timeout.
- *Cost:* a CONNECT that spoofs a device's MAC pauses that device's delivery
  for up to 5 s, and the device's own traffic is dropped meanwhile. Repeated,
  it is a denial of service against delivery, but the session itself is never
  lost and the device does not notice (5 s is well inside its heartbeat
  tolerance).

No reconnect proof or session resumption guards against the pause before v1.

**Auth proof and session key (NM protocol 0).** Both are HMAC-SHA256 keyed with
the network PSK and truncated to 16 bytes. They are computed over:

```
label | clientMac(6) | gatewayMac(6) | clientNonce(8, LE) | gatewayNonce(8, LE)
```

- `label = "NM-AUTH"` gives the proof sent in AUTH. The gateway compares it in
  constant time.
- `label = "NM-LMK"` gives the ESP-NOW peer LMK. It is never sent or stored, and
  a new one is derived for every handshake.
- The MACs are the ones ESP-NOW reports as the sender, never values a frame
  claims.
- Nonces come from the hardware RNG and are fresh for each attempt.

**PMK.** Both ends set the ESP-NOW primary key right after `esp_now_init()`,
before any encrypted peer exists, instead of relying on Espressif's default:

```
PMK = first16(HMAC-SHA256(PSK, "NM-PMK"))
```

It is the same on every node of the network and is wiped after
`esp_now_set_pmk()`. The three labels `NM-AUTH`, `NM-LMK` and `NM-PMK` keep the
proof and the two keys independent of each other.

### Namespaced handshake (NM protocol 1)

Spoken by every node whose namespace is non-empty (`NightMare::Namespace()`,
see [namespaces](../architecture/namespaces.md)). The frame flow is the v0 flow;
what changes is CONNECT and every derivation.

**Key.** One ESP-NOW key per namespace. `NM_ESPNOW_PSK` stays the key source,
with the same format and limits (16 to 64 bytes). The key itself is not
derived from anything.

**CONNECT payload** (`ConnectPayloadV1`, 20 bytes, packed, little-endian):

| Offset | Field | Type | Meaning |
|-------:|-------|------|---------|
| 0  | `clientNonce`  | `uint64_t` | Fresh from the hardware RNG, as in v0. |
| 8  | `capabilities` | `uint16_t` | As in v0 (none defined; bit 1 is reserved for RELAY). |
| 10 | `nsTag`        | `uint32_t` | First 4 bytes of `SHA-256(nsId)`. The wire bytes are the digest bytes verbatim, so the value is the digest read little-endian (`"home"` → bytes `4E A1 40 58`, value `0x5840A14E`). |
| 14 | `clientMac`    | `uint8_t[6]` | The MAC the proof and LMK bind to. |

The v0 CONNECT is the first 10 bytes only. The size is checked per version, so
a 10-byte CONNECT is `BAD_PAYLOAD` at v1 and the reverse.

**Derivations.** `nsId` is the namespace ID bytes, written **length-prefixed**
(`1` length byte, then the ID, 1 to 16 bytes of `[a-z0-9-]`) so it cannot run
into the label or the fields that follow:

```
PMK   = first16(HMAC-SHA256(key, "NM-PMK"  | len | nsId))
proof = first16(HMAC-SHA256(key, "NM-AUTH" | len | nsId | clientMac | gatewayMac | clientNonce | gatewayNonce))
LMK   = first16(HMAC-SHA256(key, "NM-LMK"  | len | nsId | clientMac | gatewayMac | clientNonce | gatewayNonce))
```

MACs are raw 6 bytes, nonces 8 bytes little-endian. Binding the ID makes a
proof made in one namespace unverifiable in another, even if two namespaces
were given the same key. The ESP-NOW PMK is radio-global, so each side computes
it once at init from its namespace, right after `esp_now_init()`. With an empty
namespace nothing is inserted at all (no length byte): the v0 inputs, and so the
v0 proof, LMK and PMK, are byte for byte what they were before namespaces
existed. Known-answer vectors for both are in `tests/vectors/espnow_vectors.py`
(reference implementation) and `tests/pio_smoke_core/src/EspNowVectors.h`.

**`clientMac` rule.** The proof and LMK use the `clientMac` **field** of CONNECT,
not the radio sender address. Until relays exist (see
[namespaces](../architecture/namespaces.md#4-relay-preparation-r1-not-built-yet))
the gateway **rejects a CONNECT whose `clientMac` differs from the radio sender
MAC**: it logs a warning and sends nothing (no CHALLENGE, no ERROR), because it
would have to add a peer for an address it has not vetted just to answer. Relay
support will relax this rule explicitly; nothing else in the handshake needs to
change for it. The session table is still keyed by the sender MAC.

**`nsTag`.** A gateway whose namespace differs ignores a v1 CONNECT with a
foreign `nsTag` at once: no handshake state, no reply. This keeps neighbouring
namespaces from producing auth-failure noise. It is a hint, not a security
boundary: the proof is, and it binds the full `nsId`.

### Sessions: clientMac and linkMac

The gateway's session table (`espDeviceManager`) keys a session by `clientMac`,
the identity the proof and LMK bind to, and stores a separate `linkMac`, the
radio peer that frames are sent to and whose ESP-NOW peer entry carries the key.
Pending handshakes are keyed by the radio sender (`linkMac`) and remember their
`clientMac`.

- Every send (replies, errors, MESSAGE delivery) and every peer operation uses
  `linkMac`.
- Every lookup from a received frame resolves by the client identity. Today the
  gateway sets that identity to the radio sender, and a v1 CONNECT whose
  `clientMac` differs from the sender is ignored, so `clientMac == linkMac`
  always and behaviour is unchanged.
- Message reassembly and last-will bookkeeping belong to the client.

### Version policy

A node speaks one NM protocol, chosen at init from its namespace.

| Gateway \ device | v0 CONNECT (legacy device) | v1 CONNECT (namespaced device) |
|---|---|---|
| **legacy gateway** (empty namespace) | normal v0 handshake | dropped as `UNSUPPORTED_PROTOCOL`. Silent unless the sender holds a live session on this gateway, in which case it gets `ERROR UNSUPPORTED_VERSION`. |
| **namespaced gateway** | dropped, same rule (silent unless the sender holds a live session) | handshake if `nsTag` matches the gateway's namespace and `clientMac` equals the sender; otherwise silently ignored |

Beacons follow the same rule: a node drops a BEACON of the other version. The
device rate-limits (30 s) one warning for it: `BEACON from <mac> speaks NM
protocol N but this device speaks M`. The sender of a CONNECT that gets no
answer sees `no CHALLENGE` on a namespaced device, with the hint that the
namespace or the protocol differs. That is distinct from `AUTH_FAILED`, which
the gateway only sends after it chose to answer, so it always means the key
differs.

**Encryption.** After CONNACK, both ends switch the peer to `encrypt = true`
with the LMK (`esp_now_mod_peer`). The gateway sends CONNACK first, then
installs the key. The session becomes CONNECTED on each side only after an
encrypted PING and PONG succeed. That exchange is what proves both ends
installed the same key.

**Session rules on the gateway.**

- A MAC with no session and no pending handshake may send only CONNECT.
  Nothing else creates any state.
- While a handshake is pending, only CONNECT and AUTH are admitted. Pending
  handshakes time out after 5 s, and at most 3 run at once.
- Session traffic needs both the sender MAC of the session and its cid.
  - A MAC that holds a session here but sends another cid gets
    `ERROR INVALID_SESSION` (cid 0).
  - A MAC with no session is ignored, whatever cid it sends. The gateway never
    adds a peer just to answer it.
  - A valid cid from any other MAC is ignored.
- Fragments are reassembled per sender MAC + cid + messageId. A messageId reused
  under a new session never joins fragments left over from the old one.
- Before CONNECTED (SECURING), only PING and DISCONNECT are admitted. Anything
  else gets `ERROR NOT_CONNECTED`. A session that has not secured after 5 s is
  dropped.
- A session suspended for a handshake accepts nothing at all and is answered
  with nothing. It cannot time out from silence either, since it is not allowed
  to speak; the 5 s handshake timeout decides its fate.
- The gateway allocates cids: non-zero, unique among live sessions, never
  persisted. A gateway reboot invalidates every cid.

## Keeping the session

The heartbeat interval is the gateway's and arrives in CONNACK (15 s today).
The client sends a PING each interval. It declares the session lost after
`Settings::missedBeforeLost` (default 3) unanswered PINGs. It then drops the
session (cid 0, plaintext peer), forgets the gateway and searches again.

The gateway drops a CONNECTED session after 4 heartbeat intervals of silence
and publishes its last will. A device's DISCONNECT, or a new CONNECT from the
same MAC, ends a session without the will. A gateway that ends sessions on
purpose says so first, see [goodbye](#goodbye-the-gateway-ends-a-session).

On `ERROR INVALID_SESSION` or `NOT_CONNECTED` from its gateway, a client in a
session starts a new handshake at once. The gateway sends these only when it
holds a session for that MAC.

**Gateway reboot.** A rebooted gateway has no sessions and no peers. Its next
BEACON has a new boot generation. A client accepts that signal only from the
exact MAC of its selected gateway; if the generation differs, it leaves
CONNECTED and starts a full authenticated handshake immediately. A legacy
gateway without a beacon generation, or a missed beacon, still recovers via
`missedBeforeLost` unanswered PINGs as the fallback.

## Goodbye: the gateway ends a session

The tag described here is only sent to, and checked by, older firmware. A sealed goodbye
is the first 3 bytes.

A gateway that is about to stop serving ESP-NOW on purpose tells every device
first, so a device searches (or fails over to its other transport) at once
instead of after three missed heartbeats. That happens when the ESP-NOW
downlink is switched off, on `GATEWAY DISABLE`, and on any `esp_restart()`
(`REBOOT`, an OTA update). A crash or a power cut says nothing; heartbeats cover
those.

`GoodbyePayload`, 11 bytes, packed, little-endian:

| Offset | Field | Type | Meaning |
|-------:|-------|------|---------|
| 0 | `reason`      | `uint8_t`    | below |
| 1 | `retryAfterS` | `uint16_t`   | seconds to leave this gateway alone |
| 3 | `tag`         | `uint8_t[8]` | proof that it comes from this session's gateway |

| Reason | Name | `retryAfterS` sent |
|-------:|------|-------------------:|
| 0 | UNSPECIFIED | |
| 1 | DOWNLINK_OFF | 10 |
| 2 | RESTARTING | 3 |
| 3 | STOPPING | 10 |
| 4 | SESSIONS_FULL | 30 (BUSY only) |

The gateway, in order:

1. publishes the Last Will of every connected session, and forgets it;
2. waits (at most 1 s) for the uplink to confirm the broker has them;
3. sends DISCONNECT to every session, again if the radio got no acknowledgment
   (three sends at most);
4. drops the sessions and their peers, and listens 300 ms more, answering
   [BUSY](#busy-the-gateway-cannot-serve-a-device-now) to anyone who asks to
   connect;
5. leaves the radio, and republishes `gateway/clients` without them.

A device accepts it only in a session (SECURING or CONNECTED), from its
gateway's MAC, with its cid and a tag that verifies. It then drops the session,
sends nothing back, ignores that gateway's beacons and challenges for
`retryAfterS` (60 s at most), and searches. Another gateway may take it
meanwhile.

### What happens to the Last Wills

The gateway publishes them. A device gives the gateway a will only while ESP-NOW
is its transport, so when the gateway stops serving ESP-NOW, that device really
has become unreachable through it: leaving `online: true` retained upstream
would be wrong for as long as nobody else corrects it, and a device with no
other way to the network could never correct it. The device cannot publish the
will itself either, since its only path is the one being closed.

The order is what keeps this right for a device that does have another way. The
will reaches the broker **before** the device is told to leave, so whatever the
device publishes afterwards, over MQTT or through another gateway, is newer than
the will and wins. The other order would let a late `offline` overwrite the new
`online`. The price is that such a device shows offline for the seconds the
move takes, which is what happened.

The will is forgotten once published, and `gateway/clients` is republished
without the sessions, so it no longer lists the devices that left.

### Why the tag

ESP-IDF's receive callback does not say whether a frame arrived encrypted (see
[known limits](#known-limits)), so "it came on the encrypted session" cannot be
checked, and MAC and cid are both visible on the air. Without more, anyone in
range could send a plaintext DISCONNECT and drop a device. So the gateway proves
it holds the session's secret:

```
byeKey = first16(HMAC-SHA256(PSK, "NM-BYEK" | context))    both ends, at CONNACK
tag    = first8(HMAC-SHA256(byeKey, "NM-BYE" | cid(2) | reason(1) | retryAfterS(2)))
```

`context` is exactly what follows the label in the LMK derivation, namespace and
both nonces included, so `byeKey` is new for every session. A captured goodbye
is worthless against any other session, even one that got the same cid. The
frame is encrypted as well; the tag is what the receiver can check.

## BUSY: the gateway cannot serve a device now

"I hear you but cannot serve you now", in answer to CONNECT or AUTH, echoing its
`messageId`. cid 0, not encrypted. `BusyPayload`: `reason u8, retryAfterS u16`,
reasons as above. The gateway sends it when:

- its session table is full and this device holds no session there
  (SESSIONS_FULL, 30 s). It is sent instead of CHALLENGE, or instead of CONNACK
  if the table filled during the handshake;
- the downlink is closing: during the 300 ms after the goodbyes. A downlink that
  is off does not listen at all, so it answers nothing.

A device accepts BUSY only as the answer to its own pending CONNECT or AUTH,
and, once it has chosen a gateway, only from that one. It then ignores that
MAC's beacons and challenges for `retryAfterS` (**30 s at most**) and searches
again straight away, so another gateway can answer.

**Why that is enough.** BUSY cannot be authenticated: a gateway that is full has
no session with the sender, and the sender has nothing to verify it with. So it
is given no power that matters. It never touches an established session. A
stranger has to hear the CONNECT and answer inside the same second with its
`messageId`, and what that buys is one address ignored for 30 s, with a repeat
not extending the wait while it runs. Someone able to spoof the real gateway's
MAC can keep a searching device away by repeating it, which jamming already
does.

## Older firmware

| | Behaviour |
|---|---|
| older device, newer gateway, goodbye | An 11-byte DISCONNECT fails its validation (it expects none) and is dropped. It recovers as before, by missed heartbeats or the next boot generation. |
| older device, newer gateway, BUSY | Type 15 is unknown to it and dropped. It sees an unanswered CONNECT, as before. |
| newer device, older gateway | An older gateway sends neither; nothing changes. It still accepts the device's empty DISCONNECT. |

## Control frames are acknowledged

SUBSCRIBE, UNSUBSCRIBE and LAST_WILL are answered by the gateway with `ACK` (echoing the `messageId`), or
with `ERROR REJECTED` when it refuses. The client keeps each one until it is answered and repeats it every
400 ms, up to four sends in all, then logs a warning and gives up; the heartbeat decides whether the
session itself is still alive. A repeat is harmless: subscribing twice, setting the same will twice and
removing a filter that is not there (an UNSUBSCRIBE repeated after a lost ACK) all answer `ACK`. A refusal
is not repeated. The pending frames are dropped when the session ends, since the next session subscribes
again. A gateway keeps 128 filters for a session (32 before library support for spec SUB); a node told
`REJECTED` widens its filters to fit ([network](network.md#subscriptions-and-the-gateways-limit)). Data `MESSAGE` frames are not acknowledged and not repeated; state is retained and resynced.

## Reconnect restoration

`EspNowClient` keeps no subscriptions. A SUBSCRIBE or UNSUBSCRIBE call sends
one frame only while the authenticated session is CONNECTED, and `onRefused()`
reports the filter of a refused one. `NmConnection` knows what was asked for and
what the session holds, and forgets the latter with each new session. The ESP-NOW CONNECTED event reaches the connection
coordinator through `NmEspNowConnection`; when ESP-NOW becomes active, each
framework owner and the firmware connect callback install their own filters.

The last will remains session-owned by `EspNowClient` and is restored whenever
a new session reaches CONNECTED. None of this state rides in CONNECT.

## Future: R1 trusted relay

Not built. The wire and the session table are prepared so it can be added
without breaking devices that exist now.

- A relay is a member of the namespace and authenticates to the gateway as an
  ordinary client, advertising `CAPABILITY_RELAY`.
- Toward its children it acts like a gateway without MQTT: it beacons, answers
  CONNECT and holds sessions with them.
- It never holds the namespace key. It forwards a child's CONNECT and AUTH to
  the gateway inside FORWARD envelopes. The gateway verifies the child and
  returns the child's session key over the relay's encrypted session.
- The gateway then relaxes the `clientMac == radio sender` rule only for frames
  that arrive inside FORWARD from an authenticated relay. It records the relay's
  MAC as the child's `linkMac`, so replies go back through the relay while the
  session stays keyed by the child's `clientMac`. Frames outside FORWARD keep the
  strict rule.

## Errors

| Code | Name | Sent when |
|-----:|------|-----------|
| 1 | AUTH_FAILED | The AUTH proof does not verify (different key). The client backs off 10 s. |
| 2 | UNSUPPORTED_VERSION | A session peer sent a framing or protocol version the gateway does not run, or a reserved frame type (FORWARD). A sender without a session is never answered. |
| 3 | INVALID_SESSION | The cid does not match the sender's session. |
| 4 | INVALID_FRAME | A session peer sent a frame that failed validation. |
| 5 | NOT_CONNECTED | Session traffic arrived before the session was secured. |
| 6 | REJECTED | A well-formed SUBSCRIBE, UNSUBSCRIBE or LAST_WILL was refused. |

A full session table is not an error: it is answered with
[BUSY](#busy-the-gateway-cannot-serve-a-device-now).

Error payloads never carry secret-derived material.

## Configuration

- **Namespace.** `NM_NAMESPACE` / the `NAMESPACE` command. Empty runs NM
  protocol 0, anything else protocol 1. Read once at start; a change needs a
  reboot. The gateway and every device of an installation must agree.
- **Network key.** 16 to 64 bytes, the same on the gateway and every device of
  one namespace (one key per namespace).
  - Device: `NM_ESPNOW_PSK` in the project's `creds.h` (gitignored). A build
    with `NM_NETWORK_ESPNOW` fails without it.
  - Gateway: the application passes the key in
    `NightMareGatewayConfig::espnowConfig` to `start_nightmare_gateway()`.
    Today the gateway's `main` reads it from `NM_ESPNOW_PSK` in its `creds.h`.
    The gateway copies the key, hands it to `espBroker_init(psk, length)` (which
    keeps its own copy), and wipes the intermediate one.
- **Clients per gateway.** `NM_GATEWAY_MAX_CLIENTS`, 64, ESP-NOW and TCP together.
  At most 16 of them may be boards with older firmware, which is also what
  `CONFIG_ESP_WIFI_ESPNOW_MAX_ENCRYPT_NUM=16` has to allow. 64 has not been
  measured on hardware yet.
- **Memory per client at the gateway.** 272 bytes for the session, plus its
  filters and Last Will: about 1.5 KB for a typical board, 3.5 KB at most.

## Known limits

- **Older firmware only: plaintext injection is not detectable.** ESP-IDF's receive callback does
  not say whether a frame arrived encrypted. A plaintext frame that spoofs a
  session's MAC and its cid may be delivered. The cid is visible in the
  plaintext CONNACK and is not a credential. The protection that holds is on
  the other side: session traffic, including everything the gateway relays to
  the device, is encrypted, and only PSK holders can open a session.
- **Older firmware only: a spoofed CONNECT can pause a session.** A CONNECT is unauthenticated by
  design, and it suspends any session held by its sender MAC until the
  handshake is proven or times out (5 s). It can no longer end one: that takes
  a verified AUTH. Repeated, it withholds delivery, much as jamming would.
- **A spoofed same-MAC BEACON can force a reconnect.** BEACON is plaintext. A
  sender able to spoof the selected gateway MAC and a different generation can
  make a client restart its handshake. It cannot authenticate as the gateway,
  but repeated frames are a denial of service similar to radio jamming.
- **V2 framing** is reserved but has no runtime.
- **A SUBSCRIBE can still be lost.** It is sent four times at most; after that it
  is not sent again until the next session.

## Tests

`tests/host/espnow/run.py` (add `--docker` anywhere without g++) runs the real
client against the real gateway broker over a fake radio: the goodbye, forged
and replayed goodbyes, BUSY when full and when closing, and the limits on an
unauthenticated BUSY.

The gateway's on-device suite covers frame validation, the crypto (including
known-answer vectors computed independently) and the session table:
`pio test -e esp32-s3-devkitc1-n16r8 -f test_espnow_protocol` in the gateway
project.

The radio-level behaviour needs a gateway and a device. Checklist:

1. **Handshake.** A fresh device connects. The device log shows
   `authenticated as session N, securing` and then `connected ... session N`.
   The gateway shows `Session N (...) secured and connected`.
2. **Wrong PSK.** Change the device's `NM_ESPNOW_PSK`. The gateway logs
   `AUTH ... failed`, the device logs `AUTH_FAILED ... NM_ESPNOW_PSK differs`
   and backs off, and no session appears in the gateway's device list.
2a. **Wrong namespace.** Give the device another namespace than the gateway.
   The gateway logs nothing for the CONNECT (it is ignored). The device logs
   `no CHALLENGE: no answer from the gateway; wrong namespace or it is not
   running NM protocol 1`, never `AUTH_FAILED`.
2b. **Legacy against namespaced.** A legacy gateway next to a namespaced device
   (or the reverse) never completes a handshake: the device logs `BEACON ...
   speaks NM protocol N but this device speaks M` every 30 s at most.
2c. **Spoofed clientMac.** A v1 CONNECT whose `clientMac` is not its sender
   gets `CONNECT from <mac> claims another clientMac, ignored` on the gateway
   and no reply.
3. **Reconnect restoration.** After connecting, the gateway logs the last will
   and every subscription restored by `NmConnection` for the new session,
   without any application action.
4. **Client reboot.** Reset the device. The gateway logs
   `session N paused until it is proven`, then `proved itself; session N
   replaced`, and the device reconnects within seconds with a new cid.
5. **Spoofed CONNECT.** Send a CONNECT with a connected device's MAC and a
   wrong key (or let one time out). The gateway logs the pause, then
   `session N resumes`, and the device carries on with the same cid and its
   subscriptions intact.
6. **Gateway reboot.** Reset the gateway. On its first new-generation BEACON,
   the device logs `gateway ... rebooted ... reconnecting`, leaves CONNECTED,
   and completes a full new handshake with a new cid within seconds.
7. **Lost device.** Power the device off. After about 60 s the gateway publishes
   its last will.
8. **Clean stop.** `EspNowClient::end()` sends DISCONNECT. The gateway logs
   `disconnected` and no last will goes out.
9. **Gateway goodbye.** With a device connected, set
   `gateway:downlink:espnow` to false. The gateway logs `Closing ESP-NOW:
   ...`, the device logs `gateway ... ended session N` within a second, and the
   device's will appears on the broker. Set it back to true: the device
   reconnects after about 10 s.
10. **Restart.** `REBOOT` the gateway. The device logs the goodbye, then
    reconnects once the gateway is up.
