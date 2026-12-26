---
title: TCP link
description: Nodes on the IP network connect to the Gateway over encrypted TCP.
section: modules
order: 47
---

# TCP link

A node on the IP network can connect to the [Gateway](gateway.md) over TCP and
get what an ESP-NOW child gets: publish, subscribe, retained replay and a Last
Will, encrypted both ways with the namespace's network key.

It carries the same session as ESP-NOW, specified in
[`spec/links/session.md`](../../spec/links/session.md) with test bytes in
`spec/links/session-vectors.json`; [`spec/links/tcp.md`](../../spec/links/tcp.md) is what TCP
adds. This page covers the gateway's implementation. The board's side is in
[Network](network.md#tcp-link-to-a-gateway).

## Turning it on

```cpp
// include/NightMareConfig.h
#define NM_GATEWAY_TCP 1
```

Nothing else is needed when the gateway already runs ESP-NOW: TCP uses the same
network key, and listens on port 7411 once the station has an address. To change
either:

```cpp
NightMareGatewayConfig config;
config.espnowConfig.psk = psk;
config.espnowConfig.pskLength = pskLength;
config.tcpConfig.key = otherKey;          // 16..64 bytes; null: the ESP-NOW key
config.tcpConfig.keyLength = otherKeyLength;
config.tcpConfig.port = 7411;
config.tcpServer = true;                  // the default when compiled in
```

The key is copied at init. `NightMareGateway_init()` returns `false` without a
usable key or without `ipReady`.

### Sockets

The link can hold 13 sockets: the listener, 8 sessions and 4 connections still
in the handshake. Add them to what the application already uses (MQTT, an HTTP
server, mDNS) in the ESP-IDF configuration:

```text
CONFIG_LWIP_MAX_SOCKETS=32
CONFIG_LWIP_MAX_ACTIVE_TCP=32
```

With too few, new connections are refused until a socket frees up.

## Settings

```text
NM_GATEWAY_TCP                      the TCP ingress                       default 0
NM_GATEWAY_TCP_PORT                 listening port                        default 7411
NM_GATEWAY_TCP_HEARTBEAT_MS         told to nodes; silent for 4 = gone    default 15000
NM_GATEWAY_TCP_SEND_QUEUE           bytes waiting per session, PSRAM      default 262144
NM_GATEWAY_TCP_SEND_QUEUE_INTERNAL  the same on a board without PSRAM     default 24576
NM_GATEWAY_TCP_POLL_MS              own task's sleep with connections     default 10
```

## What the gateway does with a TCP node

A TCP session is routed exactly like an ESP-NOW session:

- What it publishes reaches matching subscribers on both links, except itself,
  and goes to the MQTT broker. The broker does not send it back: the gateway
  subscribes with MQTT 5 `no_local`.
- Retained messages are kept in the gateway's vault. The vault accepts topics up
  to 192 bytes. One over 63 bytes is not replayed or forwarded to ESP-NOW
  children with older firmware, whose frames cannot carry it.
- A message from the broker that does not fit one frame (topic and payload over
  8190 bytes together) is not sent to TCP subscribers.
- A retained `<name>/status` from the broker is ignored while a session speaks
  for that name. A session speaks for the node named by its Last Will and for
  every node whose status it publishes (up to 16, for a host and its hosted
  nodes).
- It appears in `<gateway-id>/gateway/clients` with `"transport":"tcp"` and its
  Last Will, so another gateway can publish that will if this one dies.
  ESP-NOW entries then carry `"transport":"espnow"`.
- `<gateway-id>/gateway/network` gains `capabilities.tcp` (the port is open) and
  `tcp.port`.
- `GATEWAY GET` gains a `tcp` section, `GATEWAY CLIENTS` lists TCP sessions with
  `transport` and `ip`, and the `gateway:clients` Resource counts both links.

`gateway:downlink:tcp` switches the link off and on, remembered across reboots
([gateway controls](gateway.md#controls)). Switching it off, `GATEWAY DISABLE`
and a restart close it cleanly: the Last Wills are published, every session gets
a DISCONNECT with the reason and how long to stay away, and the port closes. A
connection that cannot be served (no free session, or the link closing during
its handshake) gets BUSY. The wire format is in
[spec/links/tcp.md](../../spec/links/tcp.md). ESP-NOW has its own switch and is
not affected.

## Limits and failure behaviour

| | |
| --- | --- |
| Sessions | 8; a ninth node gets BUSY (retry after 30 s) |
| Unauthenticated connections | 4; one more closes the oldest, preferring one that sent nothing |
| Handshake | 5 s, frames of at most 64 bytes |
| Subscriptions per session | 128 |
| Silence | 60 s (4 heartbeats), then the Last Will |
| A subscriber that stops reading | dropped when its send queue is full, with its Last Will |

The server runs on the gateway tick and never blocks: sockets are non-blocking,
at most 16 frames per session are handled per pass, and what a slow node has not
taken waits in its own queue. TCP data does not wake the gateway task, so with a
connection open the task sleeps at most `NM_GATEWAY_TCP_POLL_MS`. In `MANUAL`
tick mode the link is served as often as the application calls
`NightMareGateway_tick()`.

The port is reachable by anyone on the network. Without the key a connection can
only occupy one of the 4 handshake slots, for at most 5 s. A flood of such
connections can still delay real nodes from connecting, though not disturb the
ones already connected.

## Code

```text
src/Network/Tcp/NmTcpCodec      framing, header checks, key derivation, AES-256-GCM
                                (mbedTLS only; the board's client uses it too)
src/Gateway/Tcp/TcpServer       sockets, sessions, subscriptions, wills
src/Gateway/Tcp/tcpIngress      the server bound to the ESP32 and the gateway core
src/Gateway/GatewayIngress.h    what the core needs from a link that has children
```

`python tests/host/tcp/run.py --docker` runs the codec against the
specification's vectors and drives the server over real sockets on a PC.

A new link implements the `GatewayIngress` table (deliver, counts, `hasNode`,
snapshot), hands what its children publish to `GatewayIngress_publish()`, gets
retained messages from `GatewayIngress_retained()`, and adds itself to
`s_ingresses` in `NightMareGateway.cpp`. Starting, ticking and stopping it are
added next to the other links' calls.
