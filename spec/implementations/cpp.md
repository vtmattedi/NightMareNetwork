# What the C++ library adds

Not part of the specification: other implementations need none of it, and a program that wants to work with any node uses only what the specification has. It is listed here so that nobody has to read the code to know it exists. A change to it does not change the version of the specification.

The reference for each command is [commands.md](../../docs/protocols/commands.md).

## Console commands

| Command | What it does | In builds with |
| --- | --- | --- |
| `REBOOT` | restarts the board at once | console built-ins |
| `CHANGE NAME <label>`, `CHANGE TIMEZONE <tz>` | older forms of `LABEL SET` and `TIMEZONE SET` | console built-ins |
| `TIME`, `TIME STATUS` | the clock as JSON: `synced, valid, epoch, local, timezone, uptime_ms` | console built-ins |
| `INFO <section>`, `INFO PUBLISH` | one section of the info document, or publishes it again | telemetry |
| `NETWORK GET` | the state of every link as JSON | network |
| `NETWORK WIFI GET, ENABLE, DISABLE, IP, SCAN, CHANGE, TXPOWER` | the Wi-Fi station | Wi-Fi |
| `NETWORK MQTT, ESPNOW, TCP` + `GET, ENABLE, DISABLE` | one link each. `MQTT ENABLE` also takes `REMOTE` or `LOCAL` | that link |
| `NETWORK TRANSPORT GET`, `SET <MQTT, ESP_NOW, TCP or AUTO>` | which link the node prefers | network |
| `GATEWAY GET, ENABLE, DISABLE, CLIENTS` | the gateway service and its sessions. `DISABLE` only from the serial port | gateway |
| `GATEWAY ESPNOW GET`, `GATEWAY TRACE ...`, `GATEWAY MQTT GET, TEST, LINKDEBUG` | diagnostics | gateway |
| `OTA DATA <sid> <offset> <crc32> <base64>` | one piece of an update over the serial port | updates |
| `CONFIG LIST` | the configs as a table for people | configs |
| `>list`, `>manifest`, `>raw`, `>drop <name>`, and `> <name> source, advertise, poll` | inspect and adjust resources | resources |
| `FS LIST, READ, STATUS, DELETE, FORMAT -p` | the files on the board. `FORMAT` erases them all | console built-ins |
| `HTTPSERVER ...`, `WS ...` | the optional local servers | HTTP, WebSocket |
| `TEST "<text>"` | shows how the older parser reads a line | console built-ins |

`REBOOT`, `NETWORK WIFI CHANGE`, `FS DELETE` and `FS FORMAT` act at once and ask nothing. Anyone who may write to a node's console may send them.

## Send results and help

`RemoteState::setValue()` and `RemoteAction::invoke()` return a `SendResult`: `Sent`, or why nothing left the board. `addCommandHelp(usage, description)` adds an application's command to `HELP`.

## Subscriptions

A link starts at 128 filters (SUB-1) and, refused, comes down to 32 and then to what the gateway did take.

## Configs

| Config | Type | What it is |
| --- | --- | --- |
| `nightmare:connection:preferred_connection` | text | what `NETWORK TRANSPORT SET` stores |
| `nightmare:connection:wifi_enabled`, `mqtt_enabled`, `espnow_enabled`, `tcp_enabled` | boolean | each link's switch |
| `nightmare:connection:mqtt_profile` | text | `REMOTE` or `LOCAL` broker |
| `nightmare:connection:tcp_host` | text | the gateway's address for the TCP link |
| `gateway:downlink:espnow:old_encryption` | boolean | whether a gateway takes boards with older firmware |

`heartbeat:enable` and `heartbeat:period` are in the specification (TEL-4).

## Resources of a gateway

Beside those of `nmnw.yaml`: `gateway:web_dashboard` (the local web page, if the application has one) and `gateway:hardware_trace` (a log for each hop of an old document).

## Topics

| Topic | What it is |
| --- | --- |
| `<device>/console/out` with `Booted` or `Connected` | sent on each connect, for people. No program should read it |
| `<device>/manifest/json`, `<device>/manifest/consume/json` | readable copies, only with `NM_ENABLE_JSON_WIRE` |
| `<gateway>/diag` | what `GATEWAY MQTT TEST` publishes |

## Build option without signature check

`NM_ENABLE_OTA_ARDUINO` accepts an image from the local network without checking who signed it (against OTA-2). It is for the bench only.

## Not done yet

| Rules | What is missing |
| --- | --- |
| SLEEP-1, SLEEP-2, SLEEP-4 | sleep, on the board that sleeps and on those that read it |
| SEND-1 | a board checks the status of the node it commands, not of the gateways above it (TREE-2) |
| SEND-3 | keeping a request until the node is back (optional) |
| ADDR-2, ID-2 | clearing the values of resources a new firmware no longer has |
| BRIDGE-3, BRIDGE-4 | bridges that take nodes out of the network |
| TYPE-1 | checking that a node's resources match the types it lists |
| INFO-1 | `info.runtime`, which is for programs |
| DEP-1 | freshness is exposed, and each application has to use it |
| VER-1 | a test with mixed versions |
| GW-5 | a gateway does not keep or pass on another gateway's `gateway/clients` |
| SUB-4 | a gateway sends the retained messages of a wide filter at once, without pacing them; how many an ESP-NOW node takes that way is not measured |
