# NMNW link: ESP-NOW

Since spec 1.2. It carries [the session](session.md) that every link shares, over the radio, with no Wi-Fi network and no IP address. This page is only what the radio adds. The [C++ document](../../docs/modules/espnow-protocol.md) explains more, and describes older firmware.

## Frames on the radio

One frame is one ESP-NOW packet, at most 250 bytes, so an encrypted frame carries up to **220** bytes of data.

- Only MESSAGE is split, into 255 frames at most. The parts share a `messageId`, and the message starts in the first. If one is lost, the message is lost.
- SUBSCRIBE, UNSUBSCRIBE and LAST_WILL fit one frame. The node repeats them every 400 ms until answered, four times at most.
- The radio may lose, repeat or reorder. A receiver takes each counter once, and up to 63 behind the newest.
- A frame that is wrong in any way is dropped without an answer, and the session goes on.

## Finding a gateway

BEACON (type 0) is broadcast by a gateway every 5 s, readable, with `cid` 0:

`count u8, framing numbers (count bytes), idLength u8, gateway address, bootGeneration u64`

- It is not protected, so it only says where to try.
- One from the node's own gateway with another `bootGeneration` means that it restarted: the node logs in again.
- A node looks on every channel, and follows its gateway if the channel changes.

## Login

- The node broadcasts CONNECT, also to a gateway it knows. The rest goes to one address.
- `clientId` and `gatewayId` are the radio addresses. A gateway ignores a CONNECT, and a node a CHALLENGE, that names another address than its sender's.
- A CONNECT alone never ends or pauses a session. Only a correct AUTH replaces it.

## Older firmware

Boards from before the shared session let the radio encrypt. A gateway may still take them (LINK-6), at most 16 at a time. They differ in this:

| | Older boards |
| --- | --- |
| CONNECT | `capabilities` without 4. Without a namespace it also has no `clientId` |
| CHALLENGE | the nonce alone, 8 bytes. A current node that gets this leaves the gateway alone for 30 s |
| CONNACK | readable; an encrypted PING and PONG follow |
| Session frames | high half of `version` is 0, up to 240 bytes of data, no counter or tag |
| MESSAGE and LAST_WILL | one byte in place of two: `retained` in bit 7, topic length in the low 6 bits, so topics up to 63 bytes |
| Goodbye | 8 more bytes that prove who sent it |
