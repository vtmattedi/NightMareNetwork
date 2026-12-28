---
title: Gateway
description: The NightMare Gateway service -- an ESP-NOW and TCP broker bridged to MQTT that is itself a NightMare device.
section: modules
order: 45
---

# Gateway

The NightMare Gateway is an ESP-NOW broker for NightMare devices, bridged to an
MQTT broker. ESP-NOW clients ([ESP-NOW protocol](espnow-protocol.md)) reach the
network through it, and, when compiled in, so do nodes on the IP network over
the encrypted [TCP link](tcp-link.md). It is also a NightMare device in its own
right: it has a device identity, Configs, Resources and a command console.

A device connected through either link is a child of the gateway. What a child
publishes reaches matching subscribers on both links, except itself, and goes to
the broker. Sections below that speak of ESP-NOW children apply to TCP children
too unless they are about the radio.

It is compiled in with `NM_ENABLE_GATEWAY` and lives in `src/Gateway/`.

## Lifecycle

```cpp
#include <NightMare.h>

void setup()
{
    NightMareGatewayConfig config;
    config.espnowConfig.psk = psk;
    config.espnowConfig.pskLength = pskLength;
    config.mqttConfig.host = "broker.local";
    config.radioReady = appRadioReady;
    config.ipReady = appIpReady;
    NightMareGateway_init(config);   // in place of startNightMareESP()
}

void loop()
{
    NightMareGateway_tick();         // in place of tickNightMareESP()
}
```

The gateway owns NightMare's lifecycle. `NightMareGateway_init()` runs
`startNightMareESP()`, and every gateway tick runs `tickNightMareESP()`.
The gateway runs the normal device stack: its NMNW transport is the `GATEWAY`
connection, the gateway's own broker, so status, manifests, Resource states,
`/info`, `/hardware`, telemetry, heartbeat, the scheduler (in the gateway
tick), the Wi-Fi station and SNTP work as on any device. That
keeps Resources, Configs and the ESP-NOW device table on one task: whichever
task ticks the gateway. Bind application Resources before init, as with
`startNightMareESP()`.

`config.tickMode` chooses that task, like the Scheduler's run mode. Its default
comes from `NM_GATEWAY_OWN_TASK`.

```text
TASK    the gateway's own FreeRTOS task, woken by ESP-NOW and MQTT arrivals,
        at most NM_GATEWAY_TICK_MS apart otherwise; NightMareGateway_tick()
        returns at once, so a loop can call it in either mode
MANUAL  only NightMareGateway_tick(), from the application's loop; arrivals
        wait for the next call
```

Application work that touches Resources, such as reading a sensor into a
`ManagedSensor`, belongs in `config.onTick`, which every gateway tick runs.
`config.onLinkChange` reports `NONE`, `LOCAL`, `REMOTE` or `BRIDGED` for a
status indicator.

## Configuration

`NightMareGateway_init()` copies everything it keeps: the PSK and every MQTT
string. It returns `false` when the configuration is unusable.

```text
espnowBroker     run the ESP-NOW side (needs NM_GATEWAY_ESPNOW)
espnowConfig     the network PSK, 16..64 bytes, shared with every device
tcpServer        run the TCP link (needs NM_GATEWAY_TCP)
tcpConfig        its port, and a key if not the ESP-NOW one
mqttClient       run the MQTT uplink (needs NM_GATEWAY_MQTT)
mqttConfig       uplink REMOTE | LOCAL, host, port, tls, caCertificate,
                 username, password
webDashboard     the application's local web page: start, stop, url (all
                 three or none)
radioReady       whether the Wi-Fi driver is started; defaults to WiFiRadio
                 with the library's Wi-Fi compiled in
ipReady          whether the station has an address (mqttClient); defaults
                 to WiFiIP with NM_ENABLE_WIFI
tickMode         TASK | MANUAL
onTick           application work run by every gateway tick
onLinkChange     link status changes
```

With `NM_ENABLE_WIFI` the library's Wi-Fi station runs the gateway's Wi-Fi
(stored profile, `NETWORK WIFI ...` commands, SNTP) and the two callbacks
default to it. Without it, Wi-Fi belongs to the application, which provides
`radioReady` and `ipReady`. ESP-NOW starts once the radio is up; MQTT starts once there is an
address and, with `tls`, a valid clock, since the broker certificate's dates
are checked. `uplink` is what devices read in the gateway announcement
(`uplinks.remote_mqtt` / `uplinks.local_mqtt`).

### MQTT link supervision

esp-mqtt reconnects by itself, but a session can stay "connected" while the broker
no longer answers: QoS1 publishes pile up unacked until the publish window is full
and every later publish is dropped. A supervisor task (`MqttSupervisor`) watches the
uplink from outside and escalates:

```text
unacked publishes, no PUBACK for 120 s   drop the session (esp-mqtt reconnects)
offline with an IP for 5 min             stop and start the MQTT client
offline with an IP for 15 min            reboot
```

Time without an IP address is not counted: that is the Wi-Fi layer's to recover. A
recovery call that does not return within 60 s reboots the device. Every recovery
logs the link, session, TCP and heap state first; the heap line (internal and PSRAM
free, minimum free, largest block) is also logged every 5 minutes as
`espMqtt: periodic: heap ...`.

## Features

```text
NM_ENABLE_GATEWAY         the service                       default 0
NM_GATEWAY_ESPNOW         the local ESP-NOW broker          default NM_ENABLE_GATEWAY
NM_GATEWAY_MQTT           the MQTT uplink                   default NM_ENABLE_GATEWAY
NM_GATEWAY_TCP            the TCP link (tcp-link.md)        default 0
NM_GATEWAY_OWN_TASK       default tickMode: 1 TASK, 0 MANUAL  default 1
NM_GATEWAY_TASK_STACK     own task stack, bytes             default 12288
NM_GATEWAY_TASK_PRIORITY  own task priority                 default 5
NM_GATEWAY_TICK_MS        own task's longest sleep          default 50
```

The gateway requires `NM_ENABLE_RESOURCES`, `NM_ENABLE_CONSOLE` and
`NM_ENABLE_NETWORK`. It refuses three combinations:

- `NM_ENABLE_MQTT`: the uplink is the gateway's own MQTT client.
- `NM_NETWORK_ESPNOW`: a gateway is not also a client.
- `NM_SCHEDULER_OWN_TASK`: jobs run in the gateway tick (`MANUAL`).

## Standard Resources

Every gateway publishes the same quick status and accepts the same controls,
on the normal Resource topics (`<id>/resource/<name>/state`, `/set`):

```text
gateway:clients           sensor int     child sessions, ESP-NOW and TCP
gateway:uplink            sensor bool    MQTT uplink connected
gateway:rx_dropped        sensor int     ESP-NOW frames dropped (cumulative)
gateway:msgs_from_local   sensor int     messages from children (cumulative)
gateway:msgs_from_remote  sensor int     messages from the broker (cumulative)

gateway:downlink:espnow   state  bool    serve children over ESP-NOW
gateway:downlink:tcp      state  bool    serve children over TCP
gateway:web_dashboard     state  bool    the local web page
gateway:hardware_trace    state  bool    per-hop trace of <device>/hardware
```

Sensors refresh every `NM_GATEWAY_STATUS_INTERVAL_MS` (default 5000). The
states follow the gateway whoever changed it (a `/set` or the application).
Counters wrap at 2^31; consumers derive rates from two samples.

## Controls

The four states above are all that can be switched. Each is remembered across
reboots and is on until someone turns it off. The same switches are
`NightMareGateway_setDownlink()`, `NightMareGateway_setWebDashboard()` and
`NightMareGateway_setHardwareTrace()` in code, and from the serial console:

```text
> gateway:downlink:espnow set false
> gateway:web_dashboard set true
```

**Downlinks.** A build declares one switch per downlink it has: without the TCP
link there is no `gateway:downlink:tcp`. Switching one off closes it cleanly:
the children's Last Wills are published, each child is told to leave
([ESP-NOW](espnow-protocol.md#goodbye-the-gateway-ends-a-session),
[TCP](tcp-link.md)), and the gateway stops beaconing or listening on it. The
other downlink, Wi-Fi and MQTT carry on. Switching it on serves again;
children reconnect by themselves.

**The uplink cannot be switched off.** It has no Resource, because a gateway cut
off from the broker could not be told to come back. For the same reason, from
anywhere but the serial console the gateway refuses `GATEWAY DISABLE`,
`NETWORK WIFI DISABLE` and a `CONFIG SET nightmare:connection:wifi_enabled` to
anything but true. A gateway whose uplink is ESP-NOW (not built yet) must not
declare `gateway:downlink:espnow` for that link.

**Web dashboard.** The page belongs to the application; the gateway switches it
through `NightMareGatewayConfig::webDashboard`:

```cpp
config.webDashboard.start = startDashboard;   // bool: false is retried later
config.webDashboard.stop = stopDashboard;
config.webDashboard.url = dashboardUrl;       // "http://192.168.1.20/", or ""
```

It runs while the switch is on and the station has an address, also while the
gateway service is stopped. All three hooks are called from the gateway tick.
The page's address is not a Resource; `GATEWAY STATUS` and the serial log show
it. An application without the hooks declares no switch.

## Closing and restarting

Whenever a downlink ends on purpose (its switch, `GATEWAY DISABLE`, or any
`esp_restart()`, which covers `REBOOT` and OTA updates), the children are told
first and their wills go upstream. The restart case uses an ESP-IDF shutdown
handler, so it holds whoever calls `esp_restart()`; it adds up to about 2 s to a
restart. A crash or power cut is covered by heartbeats and the gateway's own MQTT
Last Will, as before.

## As a NightMare device

The gateway id is the NightMare device name (`gDeviceIdentity`). It is the
generated hardware signature unless a replacement board takes it over with
`ADOPT <address>`; `LABEL SET` gives it a readable name. The address is
locked at init, so an adoption takes effect after a reboot. The same id roots
the gateway's MQTT topics, is its MQTT client id, and is the id in every ESP-NOW
beacon.

The gateway's own Resources and manifests are published through the gateway
itself, to matching ESP-NOW subscribers and to the broker. Retained ones are
kept in the gateway's retained-message vault, which replays them on every MQTT
(re)connect and to every device that subscribes later. Traffic under the
gateway's own name is offered to its `ResourcesManager`. The broker's echo of
the gateway's own Resource topics is consumed rather than routed twice.

The gateway answers NightMare commands on `<id>/console/in` and
`<id>/console/controlled/<n>/in` (answered on the matching `/out`), and on
`all/console/in` (answered on `<id>/console/out` and still routed on). With
`NM_CONSOLE_SERIAL`, the serial console is read by `tickNightMareESP()`, so it
runs in the gateway tick like everything else.

Besides the common built-ins (`ADOPT`, `TIMEZONE`, `CONFIG`, `>` Resource
commands, ...), the gateway adds the `GATEWAY` family (`Gateway/GatewayCommands`)
for its own operation: status, enable/disable (disable from serial only),
sessions, the hardware trace and MQTT diagnostics. See
[GATEWAY commands](../protocols/commands.md#gateway).

## Logging

The gateway logs through NightMare's logger. Network events are `LOG` (info).
Routine detail is `LOG_DEBUG`. Problems are `LOG_WARNING` and `LOG_ERROR`.
NightMare log levels are compile-time, so the per-hop trace of
`<device>/hardware` documents has its own runtime switch,
`NightMareGateway_setHardwareTrace()` (on by default), on top of info level.

## Memory

A gateway runs out of internal RAM long before it runs out of PSRAM, so on a
board with PSRAM its policy is to use PSRAM for everything that allows it.
`NM_ENABLE_GATEWAY` turns the policy on (`NM_PSRAM_STACKS`); the application's
`sdkconfig.defaults` decides whether the build can follow it:

```ini
CONFIG_SPIRAM=y
CONFIG_SPIRAM_USE_MALLOC=y
# Code and constants run from PSRAM, so writing flash does not switch the cache
# off. This is what makes task stacks in PSRAM safe.
CONFIG_SPIRAM_XIP_FROM_PSRAM=y
CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y
# Allocations, Wi-Fi, lwIP, TLS and mDNS.
CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512
CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y
CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y
CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y
CONFIG_MDNS_TASK_CREATE_FROM_SPIRAM=y
CONFIG_MDNS_MEMORY_ALLOC_SPIRAM=y
```

With `CONFIG_SPIRAM_XIP_FROM_PSRAM` and external task stacks both set, the
gateway, MQTT publisher, scheduler, Wi-Fi monitor and library HTTP server tasks
take their stacks from PSRAM. Without them they stay in internal RAM and nothing
else changes. The cost is the firmware's size in PSRAM and a copy at boot.

Tasks that ESP-IDF creates itself (Wi-Fi, TCP/IP, system event, esp-mqtt, the
timers) keep internal stacks.

Mapping flash (`esp_partition_mmap`, and therefore `esp_ota_begin`,
`esp_ota_end`, `esp_ota_set_boot_partition` and
`esp_ota_mark_app_valid_cancel_rollback`) still needs an internal stack, and on
ESP-IDF 5 so does `esp_ota_get_running_partition` and whatever calls it. The
library's OTA already does this. Application code that maps flash from one of
the tasks above wraps the call:

```cpp
#include <Util/TaskMemory.h>
NightMare::TaskMemory::onInternalStack([&] { /* esp_partition_mmap(...) */ });
```

## Network contract

A random 64-bit hexadecimal `generation` is created once per boot. Generation
values are opaque equality tokens, not ordered counters.

The frozen retained MQTT topics are:

```text
<gateway-id>/status
<gateway-id>/gateway/network
<gateway-id>/gateway/clients
```

`status` is the normal presence document. It carries the gateway fields
(`schema`, `id`, `kind`, `generation`) and a NightMare device's own (`name`,
the label; `address`; `hardware`; `timezone`), with `online`. The device
stack's own status requests (reconnect, presence reassertion) republish this
document. Its MQTT LWT has `online=false` and
the current generation. `gateway/network` contains schema 1 identity,
capabilities, radio (`channel`, `ssid`, `bssid`) and remote/local MQTT uplink
readiness. `gateway/clients` is a schema 1 projection of the live session
tables; it does not maintain another liveness table. Each client contains its MAC
id, learned name, connected state, and LastWill topic, byte-array payload, and
retained flag. With the TCP link compiled in, each also has a `transport`
(`espnow` or `tcp`, the id of a TCP client being its client id), and
`gateway/network` has `capabilities.tcp` and `tcp.port`.

On MQTT connection the gateway synchronously publishes its locally-owned
retained vault, current status, network state, and client snapshot before it
subscribes to `#`. Consequently retained broker replay cannot precede the
gateway-owned truth. A retained device status from MQTT is ignored while the
same named device has a live authenticated session.

The gateway keeps its own `status`, `gateway/network` and `gateway/clients` present
for as long as it is connected. It sees an empty retained publish on any of them (a manual
clear, the backend's "Erase all retained", a broker that lost its store) and
republishes all three on its next tick. It also reasserts them every
`GATEWAY_REASSERT_INTERVAL_MS` (default 60000), so a clear it could not observe
is repaired within a minute.

Each layer speaks only for the one directly inside it. The broker publishes a
gateway's Last Will, and a gateway publishes those of the nodes that log in to
it, never of nodes further in. When a gateway goes offline nobody publishes a
status for its nodes: a reader treats a node as reachable only if it and every
gateway above it are online (spec GW-7, TREE-2). Its nodes' retained statuses
stay as they were.

A gateway that loses its uplink changes nothing for its nodes (spec GW-14):
their link to it keeps working, and only `gateway:uplink` tells. If one dies
meanwhile, its Last Will stays in the vault and is published when the uplink
returns.

The gateway id in an ESP-NOW beacon is discovery correlation only. The PSK
handshake and encrypted session remain the authentication boundary.

A device gives the gateway a Last Will only while ESP-NOW is its transport. A
`LAST_WILL` frame whose topic length is 0 clears the stored will, so a device
that moved its traffic to MQTT is not marked offline when its ESP-NOW session
later expires.

## Current limits

- A Resource tombstone published while the uplink is down reaches local
  subscribers and the vault but not the broker, so the broker keeps the old
  retained value.
- The application's `OnMessage` on a gateway receives only topics matching its
  `Subscribe()` filters: the gateway's broker carries the whole network.

## ESP-NOW uplink

With `NM_GATEWAY_ESPNOW_UPLINK 1` a gateway reaches the network through a parent
gateway instead of a broker. It needs only the radio: no Wi-Fi network and no IP
address. It searches every channel for the parent and follows it if it moves.

- It joins like any device, with `NM_ESPNOW_PSK`, and takes one of the parent's 64 places.
- On every new session it sends its Last Will and its retained state, then subscribes to
  `+/resource/+/set`, `+/resource/+/invoke`, `<id>/#`, `all/console/in` and `Control/time`.
- It asks for what its own nodes and application subscribe to as well, at most twice a second,
  and drops a filter once nothing needs it. Within the parent's limit it widens them like any
  node (spec SUB, see [network](network.md#subscriptions-and-the-gateways-limit)).
- While it has no valid clock it publishes `time` on `Control/request` once a minute.
- Topics are limited to 192 bytes, root and namespace included.
- The parent names the session by its Last Will, so the status of a node behind it does not rename it.
- The parent publishes only this gateway's Last Will. Readers mark the nodes behind it unreachable (TREE-2).

It is one uplink per build, and cannot be combined with `NM_GATEWAY_ESPNOW` yet: that needs loop
avoidance between gateways.

## Hosted nodes

With `NM_ENABLE_HOSTED_NODES 1` a gateway publishes nodes for devices that cannot speak for
themselves, such as Zigbee bulbs (spec HOST, BRIDGE). A program whose purpose is that also sets
`NM_NODE_KIND "bridge"`, which goes in its status as `kind`.

```cpp
#include <Gateway/HostedNodes.h>
namespace Hosted = NightMare::HostedNodes;

Hosted::Description bulb;
bulb.address = "zb-00158d0001a2b3c4";
bulb.transport = "ZIGBEE";
bulb.types = {"light"};
bulb.resources = {{"light:power", Hosted::Kind::VALUE, NetValueType::BOOLEAN, true, {}}};
Hosted::add(bulb);
Hosted::onSet([](const std::string &address, const std::string &resource, const std::string &text) {
    // send it to the device
});
Hosted::setValue(bulb.address, "light:power", "true"); // when the device reports it
```

- Call everything from the gateway tick, like Resources.
- A node is silent until `heard()`, `setValue()`, `emit()` or `lost()`. After a restart the bridge
  neither takes back a device that moved elsewhere nor shows a sleepy sensor as offline too early.
- `onSet` gets only valid requests, for writable values of a node that is online. The library
  publishes nothing for them: the new state is whatever the device then reports.
- When another host publishes a node's status, this one stops (HOST-8) until the device is heard again.
- `remove()` clears the retained topics. Do it while the uplink is connected: the clearing messages
  are not kept for later.

