---
title: Commands
description: NightMare command grammar, sources, built-ins, and USER Scheduler jobs.
section: protocols
order: 40
---

# Commands

NightMare has one text command grammar that can be executed from different sources.

The parser and built-in command handler are shared. A command behaves as the same command whether it came from serial, MQTT console, controlled MQTT request/response, an HTTP endpoint, or a Scheduler std::string job.

## Config commands

The built-in command path routes the complete text after `CONFIG` directly to
`configManager().handle(...)`. The manager grammar is:

```text
list
get <name>
set <name> <payload>
manifest
```

`set` decodes before calling the optional global change handler and the typed
per-Config `onWrite` handler, then commits only when every stage succeeds.
`manifest` returns Base64 of the canonical MessagePack
Config declaration manifest; it does not publish it. That manifest is
explicitly versioned: encoding version is position 0 and declaration-manifest
version is position 1.

Unlike ordinary commands, CONFIG bypasses generic argument tokenization.
Everything after `set <name>` is one opaque payload, so its spaces and quotes
are preserved exactly.

## Resource command expressions

When Resources are enabled, any command whose first non-whitespace character is `>` is handled by `ResourcesManager` **before** the generic command parser.

The character immediately after `>` selects one of two grammars.

### ResourceManager operations

No space after `>` selects an internal ResourceManager operation:

```text
>list
>manifest [publish] [json|msgpack]
>raw <topic> [payload]
```

`>list` returns the manager's currently bound Resources as a text table
(`KIND`, `NAME`, `TYPE`, `OWNER`, `VALUE`).

`>manifest json` returns the readable manifest. `>manifest msgpack` republishes
the retained compact manifest and returns `Republished.` because raw
MessagePack is not useful on a text command response. `publish` explicitly
requests MQTT publication; with no format it republishes canonical MessagePack
and the optional JSON sibling only when `NM_ENABLE_JSON_WIRE=1`.
Bare `>manifest` selects MessagePack and republishes only that manifest.

`>raw` sends the supplied MQTT-shaped topic and opaque payload through `ResourcesManager::handleIngressMessage()`.

Examples:

```text
>list
>raw bedroom-ac/resource/power/set true
>raw weather-node/resource/temperature/state 23.5
```

### Bound Resource operations

A space after `>` selects a Resource by unique short name:

```text
> <name>
> <name> get
> <name> set <payload>
> <name> invoke [payload]
> <name> source [OWNER/RESOURCE|CLEAR]
> <name> advertise [signed-ms]
> <name> poll [signed-ms|RESET]
```

A bare Value defaults to `get`.

A bare Action defaults to `invoke` with an empty payload.

`get` accepts no payload and returns the encoded **effective current Value**.

`set` requires a Value and a payload. A Managed Value goes through its normal managed write path; a Remote writable Value goes through its normal typed request path, preserving RemoteState optimism.

`invoke` requires an Action. A ManagedAction returns its local `ActionResult`; a RemoteAction can only report whether publication was accepted.

`source` requires a Remote Resource. With no payload it returns the current
source. `OWNER/RESOURCE` changes and persists the source; `CLEAR` removes it.
It also accepts `{"source":"OWNER/RESOURCE"}` or
`{"owner":"OWNER","resource":"RESOURCE"}`.

`advertise` requires a Managed Value. With no payload it queries the signed
millisecond policy. Positive values periodically reaffirm state, `0` is
event-driven, and negative values suppress publication (`-1` is canonical).
Changing from negative to non-negative immediately advertises current available
state; changing to negative tombstones retained transport state without changing
Resource availability.

`poll` requires an opted-in Managed Value hardware policy. With no payload it
queries the effective interval. Writes require `CONFIGURABLE_POLL`; negative
writes additionally require `CAN_DISABLE`. `RESET` removes the persisted
override and restores the firmware-declared default. Hardware connection state
is firmware-reported and cannot be written remotely.

`ResourcesManager::executeCommand()` returns an unformatted `ActionResult`.
At the external command-response boundary, unsuccessful Resource commands are
rendered as `ERROR: <message>`. The shell protocol remains plain text; success
responses remain specific to the command.

```text
ERROR: ADVERTISE expects signed milliseconds
ERROR: POLL is not configurable
ERROR: Resource not found
ERROR: Could not persist advertisement setting
```

The implementation also accepts `action` as an alias for `invoke`, but `invoke` is the canonical spelling.

A short name must identify exactly one bound Resource. Ambiguous names are rejected.

Everything after `set` or `invoke` is kept as one opaque Resource payload rather than being parsed as command arguments.

### Resource-command size limits

Normal commands remain limited to:

```text
512 characters
```

Resource-command expressions use:

```text
NetResourceMaxCommandLength
    = NetResourceMaxManifestLength + 256
    = 16640 bytes
```

Individual Value/Action payloads are still limited to:

```text
2048 bytes
```

The larger expression envelope exists so `>raw` can carry Resource ingress such as a manifest-sized payload.

## Grammar

The parser accepts:

```text
COMMAND [ARG0 [ARG1 [ARG2 [ARG3 [ARG4]]]]]
```

The conventional interpretation is:

```text
COMMAND SUBCOMMAND ARG1 ARG2 ARG3 ARG4
```

because `args[0]` is also exposed as `subcommand`.

Current limits:

```text
maximum command-line length: 512 characters
maximum arguments after command: 5
```

The command word and subcommand are converted to uppercase.

Remaining arguments preserve their case.

## Whitespace

Runs of whitespace outside quoted/literal regions are treated as separators.

For example:

```text
JOB    LIST
```

parses like:

```text
JOB LIST
```

## Double quotes

Double quotes group whitespace into one argument and are removed.

Example:

```text
JOB AFTER once 1000 "PING"
```

An explicitly empty argument is preserved:

```text
""
```

The parser reports an unterminated quote as an error instead of guessing.

## Backtick literals

Backticks create a verbatim argument region.

Example:

```text
JOB AFTER once 1000 `CONFIG SET message hello world`
```

The content inside the backtick fence is kept verbatim, including whitespace and quote characters.

A run of `N` opening backticks is closed only by a run of exactly `N` backticks. This permits literal backticks inside a fenced argument by choosing a longer fence.

## Backslash behavior

Backslash only escapes:

```text
"
`
```

before those delimiters.

Otherwise the backslash is preserved.

This lets filesystem-style text such as:

```text
C:\tmp
/a\b.json
```

round-trip without requiring every backslash to be doubled.

## Parse errors

Malformed commands return explicit parser errors for cases such as:

```text
empty command
too many arguments
unterminated quote
unterminated ` literal
message too long
```

They do not silently fall through as unknown commands.

## Command sources

The same command handler is used by several sources.

### Serial

When:

```cpp
NM_CONSOLE_SERIAL
```

is enabled, `tickNightMareESP()` services the serial resolver. It reads
standard input without blocking and resolves each line ending in CR or LF,
printing the answer to standard output.

On ESP-IDF with a UART console, the first call installs that UART's driver,
with an `NM_SERIAL_RX_BUFFER`-byte receive buffer (default 512; 1024 with `NM_ENABLE_OTA_STREAM`), unless the
application already installed one. It then routes standard input through the
driver, so input waits in the driver's buffer between ticks instead of
overrunning the 128-byte hardware FIFO. An application that installs the
console UART driver itself keeps it. Arduino builds leave the port to `Serial`.

### MQTT console

Request:

```text
<device>/console/in
```

Response:

```text
<device>/console/out
```

Broadcast request:

```text
all/console/in
```

Each receiving device responds on its own `<device>/console/out`.

### Controlled MQTT / MQTTP

Request:

```text
<device>/console/controlled/<id>/in
```

Response:

```text
<device>/console/controlled/<id>/out
```

See [MQTTP](mqttp.md).

### Scheduler

A std::string command job runs through the same `handleNightMareCommand()` path with command source `JOB`.

## Built-in precedence

When built-ins are enabled, built-in commands are handled before the project resolver.

An application command resolver registered with:

```cpp
setCommandResolver(...)
```

receives commands that the built-in preprocessor does not recognize.

Applications therefore extend the command set; they do not override an enabled built-in with the same name.

## Feature-dependent commands

Not every command exists in every build.

```text
JOB
    requires NM_ENABLE_JOBS

INFO
    requires NM_ENABLE_TELEMETRY

MQTT
    requires NM_ENABLE_MQTT

NETWORK
    requires NM_ENABLE_NETWORK or NM_ENABLE_WIFI

HTTPSERVER
    requires NM_ENABLE_HTTP

WS
    requires NM_ENABLE_WEBSOCKET

GATEWAY
    requires NM_ENABLE_GATEWAY

OTA
    requires NM_ENABLE_OTA_STREAM

general built-ins
    require NM_CONSOLE_BUILTINS
```

## HELP

```text
HELP
```

Answers `HELP` and then one command per line: the commands compiled into this
build, followed by the ones the application added. A resolver cannot describe its
own commands, so the application registers each:

```cpp
addCommandHelp("PUMP ON|OFF", "Runs the pump");
```

```text
PUMP ON|OFF - Runs the pump
```

`HELP` is a built-in: a resolver never receives it.

## PING

```text
PING
```

Response:

```text
PONG
```

## STATUS

```text
STATUS
```

A human-readable list, one fact per row, returned as the single text response of the
command (so it reads the same on the serial console and over any text channel). Rows for
a layer that is not compiled in are omitted.

```text
STATUS      VALUE
name        adler
address     adler
firmware    1.4.2
uptime      0h12m05s
free heap   182340 bytes
wifi radio  READY
wifi ip     CONNECTED 192.168.1.40 (Home, -52 dBm)
mqtt        CONNECTED (REMOTE)
esp-now     CONNECTED
active      ESP_NOW (CONNECTED)
preferred   ESP_NOW
```

The layer rows show the same `ConnectivityState` names that `OnNetworkStatus()` reports.
For the JSON forms use `INFO` and `NETWORK GET`.

## REBOOT

```text
REBOOT
```

Calls:

```cpp
ESP.restart();
```

This is an immediate device restart operation.

## LABEL and CHANGE NAME

```text
LABEL
LABEL SET <label>
LABEL CLEAR
CHANGE NAME <label>
```

The label is the name people read. It is free text (at most 64 characters, no
control characters), takes effect at once, refreshes `/status` and `/info`,
and moves no topic. Quote a label with spaces, or give several words: they are
joined with single spaces. Every form answers
`{"label": "...", "address": "..."}`.

## NAMESPACE

```text
NAMESPACE
NAMESPACE <id> [<root>]
NAMESPACE -
NAMESPACE RESET
```

Reads or sets the namespace ID and the topic root (see
[Namespaces](../architecture/namespaces.md)). A non-empty namespace puts `<root>/<ns>/` in front of every MQTT topic ([topics](topics.md#namespace-prefix)).

- `NAMESPACE` prints the state.
- `NAMESPACE <id>` stores a namespace ID (1-16 characters of `[a-z0-9-]`, starting with a
  letter). The ID is lowercase; `RESET` is a command word and cannot be an ID. An optional
  `<root>` also stores the topic root (one topic segment, at most 16 characters, no `/ + #`
  or control characters).
- `NAMESPACE -` stores an explicit empty namespace: the legacy unprefixed layout, even when
  the firmware was built with a non-empty `NM_NAMESPACE`. The stored topic root is kept.
- `NAMESPACE RESET` removes both stored values, so the compile-time `NM_NAMESPACE` and
  `NM_TOPIC_ROOT` apply again.

Changes are persisted and take effect after reboot. Every successful form answers JSON:

```json
{
  "namespace": "",
  "topic_root": "nm",
  "stored_namespace": "home",
  "stored_topic_root": "nm",
  "reboot_required": true
}
```

`namespace` and `topic_root` are the values active in this boot; empty `namespace` means the
legacy layout. `stored_*` is what will be active after reboot. A failure answers a usage or
validation message with a false result.

## ADOPT

```text
ADOPT <address>
```

`ADOPT` moves the address, the topic root, for a board that replaces another
and takes over its address. It calls `DeviceIdentity::beginAdoption()`, so
validation, address locking, reboot behavior and old-identity cleanup all
remain in force. A successful response is JSON:

```json
{
  "address": "Esp32-nm-6ca172e0",
  "active_address": "Esp32-nm-1a2b3c4d",
  "reboot_required": true
}
```

`active_address` is the address still in use by the current boot. When it was
already locked, `reboot_required` is true and the new address becomes active
after reboot.

A second adoption is rejected while cleanup from the previous identity remains pending.

## TIMEZONE and CHANGE TIMEZONE

Query the active timezone:

```text
TIMEZONE
```

Persist and immediately apply a POSIX timezone:

```text
TIMEZONE SET <posix-tz>
CHANGE TIMEZONE <posix-tz>
```

The two mutation forms are equivalent. Timezones must be non-empty printable strings no longer than 128 characters. Quote an argument when needed by the general command grammar.

The response is:

```json
{
  "timezone": "EST5EDT,M3.2.0,M11.1.0"
}
```

When MQTT is connected, a successful change refreshes retained `/status` and `/info` identity data. Epoch timestamps remain UTC-based.

## INFO

Query the complete aggregate:

```text
INFO
```

Query one section:

```text
INFO IDENTITY
INFO HARDWARE
INFO BUILD
INFO BOOT
INFO SYSTEM
INFO NETWORK
```

Publication:

```text
INFO PUBLISH
INFO PUBLISH SYSTEM
INFO PUBLISH NETWORK
```

`INFO PUBLISH` with no document argument defaults to the aggregate `/info` document.

Only:

```text
INFO
SYSTEM
NETWORK
```

are MQTT documents. The other section names are query-only.

See [Status, info, and telemetry](status-info.md).

## TIME

```text
TIME
TIME STATUS
```

Both forms return the same JSON clock-status document with:

```text
synced
valid
epoch
local
timezone
uptime_ms
```

`valid` reports whether the wall clock is usable. `synced` additionally requires NightMare's synchronization state to be set. `local` is formatted in the process timezone.

See [Time](../modules/time.md).

## JOB

All JOB commands operate on Scheduler scope:

```text
USER
```

They cannot list, delete, or clear MANAGED framework/application jobs.

### List

```text
JOB LIST
```

Returns Scheduler JSON containing only USER jobs.

### Delete by label

```text
JOB DELETE night
```

### Delete by ID

```text
JOB DELETE #12
```

The numeric ID form requires the `#` prefix.

### Clear

```text
JOB CLEAR
```

Clears all USER jobs.

It does not clear MANAGED jobs.

### Run once at wall time

```text
JOB AT <label> <epoch_s> "<command>"
```

Example:

```text
JOB AT lights-off 1790000000 "CONFIG SET mode sleep"
```

`epoch_s` is a 32-bit unsigned Unix-seconds value.

### Run once after a monotonic delay

```text
JOB AFTER <label> <delay_ms> "<command>"
```

Example:

```text
JOB AFTER prefer_mqtt 5000 "NETWORK TRANSPORT SET MQTT"
```

### Repeat

```text
JOB EVERY <label> <WALL|MONO> <interval> "<command>"
```

For:

```text
WALL
```

the interval unit is seconds.

For:

```text
MONO
```

the interval unit is milliseconds.

Examples:

```text
JOB EVERY hourly WALL 3600 "INFO PUBLISH"
JOB EVERY poll MONO 5000 "PING"
```

The interval must be greater than zero.

### USER label namespace

USER job labels are unique within USER scope.

A USER job and MANAGED job may use the same label without blocking each other.

## Scheduler persistence through JOB

Only wall-clock std::string command jobs persist.

Therefore:

```text
JOB AT ...
JOB EVERY ... WALL ...
```

are persistence-capable.

```text
JOB AFTER ...
JOB EVERY ... MONO ...
```

are runtime-only.

See the Scheduler module documentation for the full job model.

## NETWORK

Connectivity lifecycle and NMNW routing use explicit namespaces:

```text
NETWORK GET

NETWORK WIFI GET
NETWORK WIFI ENABLE
NETWORK WIFI DISABLE
NETWORK WIFI IP
NETWORK WIFI SCAN
NETWORK WIFI CHANGE <ssid> <password> [dBm|AUTO]
NETWORK WIFI TXPOWER [dBm|AUTO]

NETWORK ESPNOW GET
NETWORK ESPNOW ENABLE
NETWORK ESPNOW DISABLE
NETWORK TCP GET
NETWORK TCP ENABLE
NETWORK TCP DISABLE

NETWORK MQTT GET
NETWORK MQTT ENABLE [REMOTE|LOCAL]
NETWORK MQTT DISABLE

NETWORK TRANSPORT GET
NETWORK TRANSPORT SET <MQTT|ESP_NOW|TCP|AUTO>
```

`NETWORK GET` returns readable named states for `transport`, `wifi_radio`,
`wifi_ip`, `esp_now`, `mqtt`, and `gateway_candidate`. `supported`, `enabled`, and `state` are
independent fields. Transport reports both `preferred` and `active`.

On a [gateway](#gateway), `NETWORK WIFI DISABLE` is accepted only from the serial
console.

Lifecycle commands affect only their named service. MQTT enable is rejected
when WiFiIP is disabled, and WiFiIP disable is rejected while MQTT is enabled:

```json
{"ok":false,"reason":"wifi_ip_disabled","state":"STOPPED"}
```

```json
{"ok":false,"reason":"mqtt_enabled","state":"CONNECTED"}
```

Successful lifecycle requests include the resulting requested/runtime state,
for example `{"ok":true,"state":"CONNECTING"}`. ESP-NOW does not block WiFiIP
disable. MQTT disable leaves WiFiIP unchanged, and ESP-NOW enable/disable leaves
WiFiIP and MQTT unchanged.

`NETWORK TRANSPORT SET` changes only the persisted NMNW routing preference. It
does not enable, disable, connect, or disconnect a service. An unavailable but
compiled transport may still be preferred; the current usable active transport
remains until routing policy can use the preference.
`LOCAL_MQTT` is not a transport or command alias. Local versus remote broker
selection belongs to the single MQTT service profile.

`NETWORK WIFI SCAN` starts an asynchronous scan when no results are present,
reports `SCANNING` while active, and returns `DONE` plus `networks` afterward.
Each entry contains `ssid`, `rssi`, `mac`, `channel`, and `encryptionType`.
When ESP-NOW is enabled, it is temporarily suspended and is resumed after scan
completion, failure, abort, or timeout without changing its enable state or the
transport preference.

The ambiguous pre-decoupling forms `NETWORK SET`, `NETWORK STATE`, `NETWORK IP`,
`NETWORK SCAN`, `NETWORK CHANGE`, `NETWORK TXPOWER`, and `NETWORK RECONNECT` are
not aliases and return `unknown_network_command`.

## OTA

Firmware update by the OTA stream service ([design](../architecture/ota.md)); present only
with `NM_ENABLE_OTA_STREAM`. Not related to `NM_ENABLE_OTA_ARDUINO`, the ArduinoOTA wrapper.

```text
OTA START <sid> <sender> <manifest-b64> [flags]
OTA COMMIT <sid> [now|at <epoch>]
OTA CANCEL <sid>
OTA STATUS
OTA CONFIRM
OTA ROLLBACK
OTA DATA <sid> <offset> <crc32-hex> <base64>
```

Replies are plain text, and errors are `error <code>` with the command result false:

| Command | Reply |
|---|---|
| `START` | `ready <chunk> <window>` or `error <code>` |
| `COMMIT` | `verifying`, `scheduled <epoch>` or `error <code>` |
| `CANCEL` | `cancelled` or `error <code>` |
| `STATUS` | the `<device>/ota/state` JSON document |
| `CONFIRM` | `confirmed` or `error not_ready` |
| `ROLLBACK` | `rolling_back` or `error <code>` |
| `DATA` | nothing when the chunk is taken; `error <code>` for a malformed line |

`sid` is a non-zero decimal u32; `sender` is 1..40 characters of `A-Z a-z 0-9 @ : . _ -`;
`flags` is `downgrade`, `dirty`, both separated by a comma, or `-`. Codes: `busy`,
`unavailable`, `unsupported_target`, `wrong_chip`, `wrong_board`, `older_version`,
`dirty_image`, `too_big`, `bad_manifest`, `bad_signature`, `unknown_key`, `session_mismatch`,
`hash_mismatch`, `flash_error`, `stalled`, `cancelled`, `self_test_failed`, `not_ready`,
`bad_args`, `no_clock`. The manifest encoding, the data topics and the state machine are
`OTA DATA` is the serial form of the `ota/data` topic: one chunk per line, base64 of at most
546 bytes, the CRC-32 as 8 hex digits. It is recognised before the generic tokenizer and has
its own limit of 768 characters instead of `NM_MAX_MESSAGE_LEN`; its error codes are
`bad_args`, `bad_sid`, `bad_offset`, `bad_crc_field`, `bad_base64`, `bad_crc` and
`line_too_long`. A session started from the serial console answers on it: the board writes
`@ota need <json>` and `@ota state <json>` lines to the console, one write each and never
interleaved with log lines. A session started from any other source keeps using the MQTT
topics. Details: [Serial transport](../architecture/ota.md#serial-transport).

specified in [Firmware over the air](../architecture/ota.md).

## GATEWAY

Operator control of the [NightMare Gateway](../modules/gateway.md). Answers
are JSON; a refused or unknown request is `{"ok":false,"reason":...}`, with a
`usage` field when the form was wrong.

```text
GATEWAY GET
GATEWAY ENABLE
GATEWAY DISABLE                  serial console only
GATEWAY CLIENTS

GATEWAY ESPNOW GET

GATEWAY TRACE GET
GATEWAY TRACE ENABLE
GATEWAY TRACE DISABLE

GATEWAY MQTT GET
GATEWAY MQTT TEST [bytes [count]]
GATEWAY MQTT LINKDEBUG GET
GATEWAY MQTT LINKDEBUG ENABLE
GATEWAY MQTT LINKDEBUG DISABLE
```

`GATEWAY` alone is `GATEWAY GET`: `enabled`, `state`, `link`
(`NONE`/`LOCAL`/`REMOTE`/`BRIDGED`), `id`, `generation`, and `espnow`, `mqtt`,
`vault` and `trace` sections. A side that is not compiled in reports
`{"supported":false}`, and its commands return `unsupported`. `espnow.enabled`
is the downlink's switch and `espnow.beacon` whether it is up now. With the
[TCP link](../modules/tcp-link.md) compiled in there is also a `tcp` section:
`enabled`, `listening`, `port`, `sessions`, `subscribers`. A gateway with a
local web dashboard has `web`: `enabled`, `url`.

`ENABLE`/`DISABLE` start or stop the whole gateway, uplink included; children
are told to leave and reconnect later. `DISABLE` is accepted only from the
serial console (elsewhere: `{"ok":false,"reason":"serial_only"}`), because
nothing sent over the network could undo it. It does not survive a reboot. The
request is applied by the next gateway tick, so the answer is `{"ok":true}` for
the request and `GATEWAY GET` shows when it took effect.

The downlinks, the web dashboard and the hardware trace are Resources, not
`GATEWAY` verbs ([gateway controls](../modules/gateway.md#controls)):

```text
> gateway:downlink:espnow set false
> gateway:downlink:tcp set true
> gateway:web_dashboard set false
> gateway:hardware_trace set false
```

`ESPNOW PAUSE` and `RESUME` were replaced by `gateway:downlink:espnow`.

On a gateway, `NETWORK WIFI DISABLE` and a
`CONFIG SET nightmare:connection:wifi_enabled` to anything but `true` are also
serial only: that Wi-Fi carries the uplink.

`CLIENTS` lists ESP-NOW sessions: `mac`, `name` (learned from the device's
`/status`), `cid`, `state`, `suspended`, `subscriptions`, `rssi`, `rtt_ms`,
`last_seen_s`, `last_will` and `disconnect_candidate`. With the TCP link
compiled in, its sessions follow, every entry has a `transport` (`espnow` or
`tcp`), and a TCP one has its `ip` (`rssi` and `rtt_ms` are null).

`TRACE` switches the per-hop log of `<device>/hardware` documents at runtime
(only firmware from before the hardware document was removed publishes them).
`MQTT TEST` publishes `count` QoS 1 messages of `bytes` (defaults 1024 x 10,
at most 32768 x 200) to `<gateway-id>/diag` one at a time and logs each PUBACK
latency on the `mqtttest` log module; the answer only confirms the start.
`MQTT LINKDEBUG` dumps the Wi-Fi driver statistics at every MQTT disconnect.

## CONFIG

`CONFIG` addresses firmware-declared values registered with `configManager()`. It no
longer exposes the generic `PersistentSettings` store.

### List declarations

```text
CONFIG LIST
CONFIG LIST JSON
```

`CONFIG LIST` returns a text table (`TYPE`, `NAME`, `REBOOT`, `VALUE`), one
Config per row. `CONFIG LIST JSON` returns compact JSON containing each Config's name, wire type,
`require_reboot` metadata, and current canonical std::string value:

```json
[{"name":"heartbeat:period","type":"integer","require_reboot":false,"value":"15"}]
```

The versioned Config manifest remains declaration-only and does not contain
current values.

### Read one Config

```text
CONFIG GET <name>
```

Returns the current `NetCodec<T>` text encoding.

### Set one Config

```text
CONFIG SET <name> <payload>
```

The payload is opaque command text. It is decoded according to the declared
`Config<T>` type, offered to the optional global change handler and then the
Config's typed `onWrite` handler, persisted in canonical form, and committed
to the runtime value only when every stage succeeds. Rejection or persistence
failure leaves the runtime value unchanged. An accepted value survives reboot.

### Manifest

```text
CONFIG MANIFEST
```

Returns Base64 of the canonical versioned MessagePack manifest. The decoded
shape is `[encodingVersion, manifestVersion, configs[]]`; each declaration is
`[name, NetValueType, requireReboot]`.

## FS

Filesystem commands are part of the general built-in command set.

### List

```text
FS LIST
```

Returns JSON:

```json
{
  "files": [
    {
      "name": "/configs.json",
      "size": 123
    }
  ]
}
```

SPIFFS exposes a flat file list. The serialized JSON response is limited to 4096 bytes.

### Read

```text
FS READ <filename>
```

### Status

```text
FS STATUS
```

Returns fields:

```text
totalBytes
usedBytes
usedPercentage
initialized
```

### Delete

```text
FS DELETE <filename>
```

### Format

The current implementation authorizes formatting when the second argument is:

```text
-p
```

so the accepted form is:

```text
FS FORMAT -p
```

One failure string in the current implementation still says `FS FORMAT CONFIRM`; that message does not match the actual argument check and should be treated as stale text rather than protocol syntax.

## Optional HTTPSERVER commands

Only present when HTTP is compiled in.

```text
HTTPSERVER PRIORITY <high|normal>
HTTPSERVER STATUS
HTTPSERVER RESET
HTTPSERVER ENABLE <1|0>
```

HTTP is an optional surface that has not received the same architecture pass as the core Resource/network model.

## Optional WS commands

Only present when WebSocket support is compiled in.

```text
WS LIST
WS <message>
```

`WS LIST` reports active clients.

Any other subcommand is broadcast to WebSocket clients by the current implementation.

WebSocket command support is peripheral to the current core architecture.

## TEST

```text
TEST "<command text>"
```

This is a parser/debug command. It runs the older `parseNightMareMessage()` parser over the supplied first argument and reports the parsed fields.

It should not be treated as part of application protocol design.

## Commands vs Resource Actions

Commands and Resource Actions remain intentionally different.

Use a **command** for framework/operator control such as:

```text
INFO
TIME
JOB
MQTT
NETWORK
CONFIG
```

Use a **Resource Action** for an application capability such as:

```text
learn_ir
pair_remote
run_cycle
```

A Resource Action remains discoverable through the Resource manifest and belongs to the device's application contract.

The `>` syntax is a bridge between command sources and already-bound Resources; it does not redefine a Resource Action as a command family.
