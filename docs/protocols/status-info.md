---
title: Status, info, and telemetry
description: Presence, boot-scoped device description, and runtime telemetry documents.
section: protocols
order: 30
---

# Status, info, and telemetry

NightMare separates device-level information according to lifecycle:

```text
/status
    presence

/info
    boot-scoped / effectively static description

/hardware/msgpack
    canonical reconstructable hardware configuration

/hardware/json
    optional readable hardware configuration

/telemetry/system
    changing runtime system health

/telemetry/network
    changing network bookkeeping

/telemetry/heartbeat
    transient heartbeat when enabled
```

Application sensor and actuator state is not duplicated here. It belongs to Resources.

## Status

Topic:

```text
<device>/status
```

Status is retained.

Its JSON shape is:

```json
{
  "name": "bedroom-ac",
  "hardware": "Esp32-nm-6ca172e0",
  "timezone": "<-03>3",
  "online": true,
  "via": {"transport": "ESP_NOW", "gateway": "Gateway-Prime"}
}
```

Fields:

```text
name
    what people read: the label, or the address when there is none

address
    the topic root this status lives under (normally the hardware signature)

hardware
    stable hardware signature of the physical board

timezone
    persisted POSIX timezone used for local-time presentation

online
    current presence state represented by this publication

software
    online only: the program the node runs (see Software identity)

types
    online only: what the node can be used as (see Types)

via
    the route this document travelled, absent when there is none:
      transport  "MQTT" or "ESP_NOW"
      profile    MQTT only: "REMOTE" or "LOCAL"
      gateway    ESP-NOW only: the id of the gateway this device
                 authenticated with (absent with a gateway that predates
                 the beacon identity)
```

`via` answers "which gateway is this device connected to". A Last Will carries
the route it was installed on, so an offline document also says which gateway
or broker the device was last on.

The same JSON shape is used for:

- normal online publication,
- graceful offline publication,
- MQTT Last Will,
- cleanup of a previous adopted identity.

Observers therefore do not need separate status parsers for graceful and ungraceful disconnects.

### Software services

A software MQTT endpoint can publish `"kind": "service"` in its retained status.
Backend 2.0 displays it as a Service. The `online` field describes the endpoint or
integration it represents. For example, a vacuum bridge can report `online: false`
when the robot is unreachable and still answer controlled-console and Config
requests while its own MQTT connection stays up. Its Last Will stays offline.

### Software identity

Which program a node runs, as opposed to which board it runs on. Two boards running Sherlock
are one software and two nodes. Declare it in the project:

```cpp
// include/NightMareConfig.h
#define NM_SOFTWARE_ID "sherlock"
#define NM_SOFTWARE_NAME "Sherlock" // optional
```

The id is 1-32 characters of `[a-z0-9-]` starting with a letter. Keep it stable: consumers
match on it. The version is the firmware version.

The **online** status then carries:

```json
"software": { "id": "sherlock", "version": "1.0.5" }
```

and `info` carries the same object, with `name` when set. The offline status and the Last Will
leave it out, because over ESP-NOW the Last Will has to fit one 240-byte frame. A reader keeps
the last software it saw for a node; an `info` document without `software` means the node
declares none.

Software that is not firmware (a bridge, a script) publishes the same object, and gives
`hardware` a value that is unique to the unit it stands for, such as `XIAOMI-<MAC>`. The model
name belongs in `info.hardware.board`.

### Types

What a node can be used as, so a screen or a consumer can drive it without knowing who made it.
Each type in [`spec/types.yaml`](../../spec/types.yaml) promises a set of Resource names: a
`light` has a writable boolean `light:power`. Declare them in the project, next to the software
id:

```cpp
// include/NightMareConfig.h
#define NM_NODE_TYPES "light,sensor"
```

Names are lowercase and separated by commas, without spaces; the build fails otherwise. The
build does not check the Resources: list a type only when the firmware declares every Resource
it requires, and at least one of its `any_of` Resources.

The **online** status then carries:

```json
"types": ["light", "sensor"]
```

A gateway's status carries it too. The offline status and the Last Will leave it out, like
`software`, and a reader keeps the last list it saw. `info` always has `types`, an empty array
when the node declares none, which is how a reader learns that firmware dropped its types.

## Status and Last Will

The MQTT client installs an offline Last Will for the current device's status topic.

When the connection becomes active, NightMare publishes the same document with:

```json
"online": true
```

On graceful stop it publishes:

```json
"online": false
```

before ending the client.

The status document is the presence signal. It does not assert freshness of every Resource.

## Hardware signature

The `hardware` field is not the logical MQTT identity.

A device may be adopted from:

```text
Esp32-nm-6ca172e0
```

to:

```text
bedroom-ac
```

while status still reports:

```json
{
  "name": "bedroom-ac",
  "hardware": "Esp32-nm-6ca172e0",
  "timezone": "<-03>3",
  "online": true
}
```

This allows network identity and physical-board identity to remain distinguishable.

## Info

Topic:

```text
<device>/info
```

`/info` is retained.

It is an aggregate of facts that are static or boot-scoped enough that they do not need periodic refresh during one boot:

```text
identity
hardware
build
software   only when NM_SOFTWARE_ID is set
types      array, empty when the node declares none
boot
ota
```

A representative structure is:

```json
{
  "identity": {
    "name": "bedroom-ac",
    "hardware": "Esp32-nm-6ca172e0",
    "id": "0011223344556677",
    "timezone": "<-03>3"
  },
  "hardware": {
    "board": "ESP32-C3 SuperMini rev1",
    "chip": "ESP32-C3",
    "cores": 1,
    "revision": 4,
    "flash_bytes": 4194304,
    "heap_bytes": 327680,
    "psram_bytes": 0
  },
  "build": {},
  "boot": {
    "reset_reason": 1
  },
  "ota": {
    "available": true,
    "slotSize": 1900544,
    "running": "ota_0",
    "chip": "esp32",
    "board": "ESP32 DevKitC"
  }
}
```

Exact values depend on the board and build.

## Identity section

`identity` contains:

```text
name
hardware
id
timezone
```

`name` is the current logical identity.

`hardware` is the stable hardware signature.

`id` is the raw machine-oriented device ID.

`timezone` is the persisted POSIX `TZ` string. Changing it refreshes `/status` and `/info` while MQTT is connected.

## Hardware section

`hardware` contains:

```text
board
chip
cores
revision
flash_bytes
heap_bytes
psram_bytes
```

`board` is the effective model of `host_assembly` in the active NightMare hardware profile.

The remaining hardware fields come from the ESP runtime.

## Hardware configuration

Hardware configuration is not embedded in `/info`. It is retained canonically
as positional MessagePack at `<device>/hardware/msgpack`. The readable
`<device>/hardware/json` sibling is optional; the bare root is a namespace.

The top-level shape is:

```json
{
  "version": 2,
  "host_assembly": "controller/esp32",
  "definitions": [],
  "roots": [],
  "connections": []
}
```

Assemblies model physical composition. Boards are assembly kinds rather than a
universal container. Devices expose terminals and connectors expose contacts.
Connections contain `a` and `b` endpoint references plus optional wire
metadata. Endpoint references use `assembly`, `kind`, `owner`, and `endpoint`.

The graph is authoritative: normal electrical nets are inferred from connected
components and are not stored. Endpoint canonical identities may be `GND`,
`VCC`, `+3V3`, `+5V`, `AC_PHASE`, `AC_NEUTRAL`, or `PE`. Conflicting identities
make the document invalid.

These identities are exact. `VCC` is a specifically named `VCC` rail, not an
unknown-voltage positive-supply wildcard; omit `canonical_net` when the rail is
not known.

The exact field contract, containment rules, relative/absolute path behavior,
and definition semantics are normative in
[Hardware configuration v2](../hwconfig-v2-model.md).

## Build section

`build` contains:

```text
firmware_version
date
time
compiler
esp_idf_version
features
```

`firmware_version` comes from:

```cpp
NM_FIRMWARE_VERSION
```

The `features` object reports the compile-time state of:

```text
settings
network
wifi
mqtt
console
resources
scheduler
jobs
telemetry
time_sync
ota
ota_stream
http
websocket
lvgl
```

Next to `features`, the build section carries `ota_paths`: the update paths compiled into this firmware, by
name. `[]` means none (the board can only be updated by cable), `["arduino"]` is ArduinoOTA only,
`["arduino","stream"]` has both. Known names: `arduino`, `stream`; `push` and `pull` are reserved. Tools and
the backend read it to know how a board can be updated before they try.

Example:

```json
{
  "firmware_version": "1.1.141",
  "date": "Sep 21 2026",
  "time": "21:17:38",
  "compiler": "...",
  "esp_idf_version": "...",
  "features": {
    "settings": true,
    "network": true,
    "wifi": true,
    "mqtt": true,
    "console": true,
    "resources": true,
    "scheduler": true,
    "jobs": true,
    "telemetry": true,
    "time_sync": true,
    "ota": false,
    "ota_stream": false,
    "http": false,
    "websocket": false,
    "lvgl": false
  },
  "ota_paths": []
}
```

## Boot section

The current boot document contains:

```text
reset_reason
```

`reset_reason` is the numeric `esp_reset_reason()` value.

Changing information such as uptime is intentionally not placed in `/info`.

## OTA section

`ota` is the capability of the [OTA stream service](../architecture/ota.md):

```text
available   true when the build has NM_ENABLE_OTA_STREAM and the partition table has two
            application slots; otherwise false, and then no other field is reported
slotSize    bytes of the inactive application slot, the largest image that fits
running     label of the running slot, for example ota_0
chip        chip model as used in OTA manifests, for example esp32s3
board       the hardware profile's host model; unknown when it has none
```

The session and boot state are not part of `/info`: they are in `<device>/ota/state`.

## System telemetry

Topic:

```text
<device>/telemetry/system
```

The document is retained.

Current fields are:

```json
{
  "uptime_ms": 123456,
  "cpu_mhz": 160,
  "free_heap_bytes": 210000,
  "min_free_heap_bytes": 198000,
  "free_psram_bytes": 0
}
```

Fields:

```text
uptime_ms
cpu_mhz
free_heap_bytes
min_free_heap_bytes
free_psram_bytes
```

System telemetry is normally refreshed every:

```text
NM_TELEMETRY_INTERVAL_MS
```

whose default is:

```text
60000 ms
```

## Network telemetry

Topic:

```text
<device>/telemetry/network
```

The document is retained.

The document represents every connectivity service independently:

```json
{
  "transport": {
    "preferred": "ESP_NOW",
    "active": "ESP_NOW",
    "state": "CONNECTED"
  },
  "wifi_radio": {"supported": true, "enabled": true, "state": "READY"},
  "wifi_ip": {
    "supported": true,
    "enabled": true,
    "state": "CONNECTED",
    "ssid": "example",
    "ip": "192.168.1.50",
    "rssi": -55,
    "channel": 6,
    "tx_power_dbm": 20.0
  },
  "esp_now": {
    "supported": true,
    "enabled": true,
    "state": "CONNECTED",
    "gateway_connected": true,
    "channel": 6,
    "rtt_ms": 12,
    "session_id": 41
  },
  "mqtt": {
    "supported": true,
    "enabled": true,
    "state": "CONNECTED",
    "profile": "REMOTE"
  },
  "gateway_candidate": {
    "known": true,
    "id": "nmnw-gateway-a1b2c3",
    "probable": true,
    "esp_now_ready": true,
    "remote_mqtt_ready": true,
    "local_mqtt_ready": false,
    "ssid": "example",
    "bssid": "aa:bb:cc:dd:ee:ff",
    "channel": 6
  }
}
```

The schema can also represent an unavailable preference without contradiction:

```json
{
  "transport": {"preferred": "MQTT", "active": "ESP_NOW", "state": "CONNECTED"},
  "wifi_radio": {"supported": true, "enabled": true, "state": "READY"},
  "wifi_ip": {"supported": true, "enabled": false, "state": "STOPPED"},
  "esp_now": {"supported": true, "enabled": true, "state": "CONNECTED"},
  "mqtt": {"supported": true, "enabled": false, "state": "STOPPED", "profile": "REMOTE"}
}
```

`wifi_ip.ssid`, `ip`, `rssi`, `channel`, and `tx_power_dbm` are present only
while WiFiIP is connected. ESP-NOW session details are included from already
available state; telemetry does not initiate discovery. Unsupported services
remain present with `supported=false`, `enabled=false`, and `state=STOPPED`.

Network telemetry is normally refreshed every:

```text
NM_NETWORK_TELEMETRY_INTERVAL_MS
```

whose default is:

```text
300000 ms
```

## Last-known network bookkeeping

Network telemetry is retained, but it is not the authoritative presence signal.

If a device disappears unexpectedly, its last retained network telemetry may still say:

```json
"mqtt": {"state": "CONNECTED"}
```

because the device cannot rewrite telemetry after it has disappeared.

Use:

```text
<device>/status
```

for presence.

Use network telemetry as last-known bookkeeping.

## Publication on active transport and state changes

Every active NMNW transport connection requests a refresh of the static
retained information documents:

```text
<device>/info
<device>/hardware/msgpack
```

`tickNightMareESP()` publishes at most one ready document per call. A failed
publication moves behind other ready work and retries with exponential backoff
capped at five minutes. A fresh request resets its backoff. This spreads
allocations across cooperative ticks instead of the connection callback.

Each document is attempted even if publication of another document fails.

Meaningful WiFiIP, MQTT, ESP-NOW, preferred-transport, and active-transport
changes also request a network telemetry refresh. Duplicate requests are
coalesced; publication failure never changes connectivity state.

SYSTEM and NETWORK telemetry are additionally refreshed by periodic Scheduler jobs.
HEARTBEAT is published by its runtime-configured Scheduler job when enabled.

## Periodic publication

`Telemetry.start()` installs MANAGED monotonic callback jobs:

```text
nm.telemetry.system
nm.telemetry.network
nm.telemetry.heartbeat    when heartbeat:enable is true
```

They publish at the configured system and network intervals and at the current
`heartbeat:period` when heartbeat is enabled.

These are framework jobs, not USER jobs, so operator `JOB DELETE` and `JOB CLEAR` cannot remove them.

## INFO query interface

The same data can be queried without MQTT publication.

Supported sections are:

```text
INFO
IDENTITY
HARDWARE
BUILD
BOOT
SYSTEM
NETWORK
HEARTBEAT
```

`INFO` means the aggregate retained `/info` shape.

The others return only the requested section.

For example:

```text
INFO HARDWARE
```

returns an object containing only hardware fields.

Hardware connections use the separate command:

```text
HW [PUBLISH]
```

`HW` returns JSON directly. `HW PUBLISH` republishes the retained MQTT document.

## Publishable documents

Four `InfoType` values map to MQTT topics:

```text
INFO
SYSTEM
NETWORK
HEARTBEAT
```

Therefore:

```text
INFO PUBLISH
INFO PUBLISH SYSTEM
INFO PUBLISH NETWORK
INFO PUBLISH HEARTBEAT
```

are valid publication requests.

Section-only types such as `HARDWARE` or `BOOT` are queryable but are not independent MQTT documents. INFO, SYSTEM, and NETWORK are retained; HEARTBEAT is transient.

## Heartbeat

Topic:

```text
<device>/telemetry/heartbeat
```

The heartbeat is not retained. Its payload is:

```json
{
  "uptime_ms": 123456,
  "heartbeat": 42
}
```

Runtime Configs control publication:

```text
heartbeat:enable    boolean, default true
heartbeat:period    integer seconds, default 15, accepted range 15..86400
```

Changing either through `CONFIG SET` immediately updates the MANAGED heartbeat
job. Presence is still represented by retained status plus MQTT Last Will;
application state freshness remains represented by Resource `/state`.
