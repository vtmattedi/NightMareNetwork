---
title: Device identity
description: Logical names, physical hardware signatures, timezone, adoption, and old-identity cleanup.
section: modules
order: 20
---

# Device identity

`DeviceIdentity` owns the address NightMare uses for this device on MQTT, the
label people read, and its persisted local-time timezone.

## Address and label

```cpp
const std::string &getDeviceName();   // the address, also getAddress()
const std::string &getLabel();        // empty when none was set
const std::string &getDisplayName();  // the label, or the address
bool setLabel(const std::string &label);
std::string hostname();               // DNS-safe, from the display name
```

The **address** is the topic root. It is the hardware signature
(`ESP-NM-48E7299FEB48`, see [Default name](#default-name)) and stays it: renaming a device never moves a topic, so
no Remote Resource source, dashboard binding or gateway client entry breaks.
It moves only when a replacement board takes over another's address
(`ADOPT`, below).

The **label** is the name people read ("Bedroom AC"). It is free text, at most
64 characters without control characters, changes at once without a reboot
(`LABEL SET`), and is published in `/status` (`name`) and `/info`
(`identity.name`, `identity.label`). The Wi-Fi and OTA host name is derived
from it.

### Migration from the single-name model

Before the split, the adopted name was both the topic root and the display
name. The first boot of a firmware with the split migrates once: a stored name
other than the hardware signature becomes the label, the address goes back to
the hardware signature, and the old root is cleaned up as after an adoption
(status, Resource states and manifests, and the `info`, `hardware` and
`telemetry` documents). `_identity_model` records that the migration ran
(`2`, or `3` after the move to full-MAC addresses), so a later deliberate
`ADOPT` is kept.

The public singleton is:

```cpp
gDeviceIdentity
```

Identity separates the logical network name, physical board identifiers, and local-time presentation because those values answer different questions.

## Device name

```cpp
const std::string &getDeviceName();
```

The device name is the current logical/network identity.

Example:

```text
bedroom-ac
```

It is used as the root of device-scoped MQTT topics:

```text
bedroom-ac/status
bedroom-ac/manifest
bedroom-ac/info
```

The name is adoptable.

## Hardware signature

```cpp
const std::string &getHardwareSignature();
```

The hardware signature is the generated name the board was born with.

Example:

```text
Esp32-nm-6ca172e0
```

It is based on the board's hardware ID and is the same value used as the default logical device name before adoption.

It does **not** change when the logical device name changes.

This is why status can identify both:

```json
{
  "name": "bedroom-ac",
  "hardware": "Esp32-nm-6ca172e0",
  "timezone": "<-03>3",
  "online": true
}
```

## Device ID

```cpp
const std::string &getDeviceId();
```

The device ID is a raw machine-oriented hardware identifier derived from `ESP.getEfuseMac()`.

It is formatted as 16 hexadecimal characters representing the 64-bit value.

Use it where a low-level stable identifier is required.

Do not treat it as the human-facing MQTT name.

## Timezone

```cpp
const std::string &getTimezone();
bool setTimezone(const std::string &timezone);
static bool validTimezone(const std::string &timezone);
```

The timezone is a persisted POSIX `TZ` string. It is applied to the process with `setenv("TZ", ...)` and `tzset()`, so local formatting and local wall-clock calculations change immediately.

Examples:

```text
UTC0
<-03>3
EST5EDT,M3.2.0,M11.1.0
```

`validTimezone()` accepts a non-empty printable string up to 128 characters. It checks the storage/wire boundary, not the semantic meaning of every POSIX timezone rule.

Unix epoch values remain UTC-based.

## Initialization

```cpp
gDeviceIdentity.begin();
```

Initialization:

1. reads the ESP hardware ID,
2. derives the hardware signature/default name,
3. initializes persistent settings when available,
4. loads the persisted logical name,
5. validates it,
6. falls back to the generated default when invalid,
7. loads and applies the persisted timezone, falling back to `NM_TIMEZONE`,
8. loads any pending identity-cleanup record,
9. loads the persisted namespace and topic root, falling back to `NM_NAMESPACE` and `NM_TOPIC_ROOT`.

The getters call `begin()` internally, so explicit initialization is normally handled by the framework lifecycle.

## Namespace and topic root

```cpp
const std::string &getNamespace();   // active namespace ID; empty = legacy unprefixed layout
const std::string &getTopicRoot();   // active topic root, "nm" by default
bool setNamespace(const std::string &id, const std::string &root = std::string()); // "" id = explicit legacy; "" root = leave as is
bool resetNamespace();                 // drop both stored values: compile-time defaults again
static bool validNamespace(const std::string &id);
static bool validTopicRoot(const std::string &root);
```

and the free functions `NightMare::Namespace()` and `NightMare::TopicRoot()`
(`Core/DeviceIdentity.h`), which return the same effective values for other
modules.

Design: [Namespaces](../architecture/namespaces.md). This section is the settings
part only (NS-L1): nothing in the library prefixes a topic or changes ESP-NOW
yet, so setting a namespace changes no behavior today.

- **Namespace ID:** 1-16 characters of `[a-z0-9-]`, starting with a letter.
- **Topic root:** one topic segment, 1-16 characters, no `/`, `+`, `#` or control characters.
- **Defaults:** compile-time `NM_NAMESPACE` (`""`) and `NM_TOPIC_ROOT` (`"nm"`).
  See [platform](platform.md#namespace-defaults).
- **Persistence:** `PersistentSettings` keys `_namespace` and `_topic_root`. A key that
  is present wins over the compile-time default. `_namespace` present and empty is an
  explicit legacy choice that overrides a non-empty `NM_NAMESPACE`.
- **Apply:** the active values are read once in `begin()`. `setNamespace()` and
  `resetNamespace()` only persist, so a change takes effect after reboot, like an
  adopted address. Invalid stored values fall back to the compile-time defaults.
- **Console:** the `NAMESPACE` command, see [commands](../protocols/commands.md#namespace).

## Default name

The default name is generated as:

```text
ESP-NM-<MAC>     e.g. ESP-NM-48E7299FEB48
```

`<MAC>` is the board's factory MAC address: 12 uppercase hex digits, in the order
the MAC is printed. Whether the board is a device or a gateway is not part of
the address; it is the `kind` in its status.

This default is also the hardware signature.

### Migration from `Esp32-nm-<hex>`

Older firmware used `Esp32-nm-<low-32-bits-of-MAC-in-hex>`. Boards from one
batch can share those bits, and then two boards had one address. The first boot
of a firmware with full-MAC addresses moves a board whose address is still its
old `Esp32-nm-` one to `ESP-NM-<MAC>`, and cleans up the old root as after an
adoption. An address set by `ADOPT` is kept. `_identity_model` `3` records that
this ran.

## Valid device names

Use:

```cpp
DeviceIdentity::validDeviceName(name);
```

A valid device name:

- contains 1 to 64 characters,
- is not exactly `all`,
- contains no `/`,
- contains no `+`,
- contains no `#`,
- contains no control character below `0x20`.

The reserved value:

```text
all
```

is used by the broadcast command topic:

```text
all/console/in
```

## Topic helpers

Build a device-relative topic with:

```cpp
gDeviceIdentity.topic("status");
```

For device name `bedroom-ac`:

```text
bedroom-ac/status
```

A leading slash is also accepted:

```cpp
gDeviceIdentity.topic("/status");
```

and produces the same logical shape.

## Testing whether a topic belongs to this device

```cpp
gDeviceIdentity.isDevice(fullTopic);
```

returns true for the exact device name or a child topic under it.

Example for `bedroom-ac`:

```text
bedroom-ac
bedroom-ac/status
bedroom-ac/resource/power/state
```

## Relative topic

```cpp
std::string relative;

if (gDeviceIdentity.relativeTopic(fullTopic, relative))
{
    // relative has the device prefix removed
}
```

Example:

```text
full:
bedroom-ac/custom/state

relative:
custom/state
```

The exact bare device root does not produce a relative child path.

## Address locking

```cpp
gDeviceIdentity.lockAddress();
```

marks the current logical address as already in active use for this boot.

NightMare calls this when network identity begins to matter, including Managed Resource binding and WiFi/MQTT initialization.

Address locking prevents adoption from trying to migrate a live topic namespace in place.

## Adoption

Request a new logical name with:

```cpp
gDeviceIdentity.beginAdoption("bedroom-ac");
```

Adoption is treated as a migration, not as an ordinary std::string assignment.

The operation records:

```text
new logical name
old logical name
which old retained artifacts still need cleanup
```

Only one migration can be pending at a time.

A second adoption is refused until cleanup of the previous identity has completed.

## Adoption before address lock

If the address has not yet been locked, a successful adoption can change the in-memory device name immediately:

```text
old -> new
```

The old identity is still recorded for cleanup.

## Adoption after address lock

If the address is already locked, NightMare does not attempt a live migration.

Instead:

```text
persist new name
remember old identity
continue current boot under old name
reboot
start next boot under new name
clean old retained network state
```

This avoids trying to atomically migrate:

- MQTT Last Will,
- subscriptions,
- queued traffic,
- Resource state,
- manifest,
- status,
- application assumptions.

## Persistence keys

The current implementation stores framework identity state in PersistentSettings under private keys including:

```text
_device_name
_timezone
_pending_identity_cleanup
```

These are implementation details.

Applications should use the `DeviceIdentity` API rather than editing these keys directly.

## Identity commands

Adopt a logical name with either command spelling:

```text
LABEL SET Bedroom AC
CHANGE NAME Bedroom AC
ADOPT Esp32-nm-6ca172e0
```

`LABEL SET` and `CHANGE NAME` set the label at once. `ADOPT` moves the address (board replacement); it uses `beginAdoption()` and therefore preserves the normal migration and cleanup rules. Its JSON response contains `address`, `active_address`, and `reboot_required`.

Query or change timezone with:

```text
TIMEZONE
TIMEZONE SET "EST5EDT,M3.2.0,M11.1.0"
CHANGE TIMEZONE "EST5EDT,M3.2.0,M11.1.0"
```

Timezone changes are persisted and applied immediately. When MQTT is connected, NightMare refreshes retained `/status` and `/info` identity data.

## Pending cleanup

Public cleanup state is represented by:

```cpp
struct PendingIdentityCleanup
{
    std::string oldName;
    uint8_t pendingFlags;
};
```

Current cleanup participants are:

```cpp
CLEANUP_RESOURCES
CLEANUP_STATUS
```

The pending record is persistent when settings are enabled.

## Cleanup lifecycle

The network-side coordinator is:

```cpp
processPendingIdentityCleanup();
```

It asks `DeviceIdentity` which parts still need cleanup and performs them through the appropriate network owners.

`DeviceIdentity` stores state.

It does not publish MQTT itself.

## Resource cleanup

Resource cleanup removes retained state under the old identity for:

- every currently declared Managed Value,
- the old Resource provider and consume manifests.

Actions need no retained cleanup because `/invoke` is transient.

A Managed Value removed from the firmware before cleanup cannot be discovered from the current registry and therefore cannot be automatically tombstoned.

## Status cleanup

Old status cleanup intentionally does two publications.

First:

```json
{
  "name": "<old-name>",
  "hardware": "<same-physical-board>",
  "timezone": "<current-posix-timezone>",
  "online": false
}
```

is published retained.

Then an empty retained payload tombstones:

```text
<old-name>/status
```

This lets active observers see a normal offline transition before the retained ghost is removed.

## Retry behavior

`startNightMareESP()` checks for pending cleanup.

When Scheduler + MQTT are enabled, it installs a MANAGED recurring callback job:

```text
_nm_identity_cleanup
```

at:

```text
NM_IDENTITY_CLEANUP_RETRY_MS
```

default:

```text
60000 ms
```

The job stays installed while cleanup is pending.

It removes itself when cleanup completes or there is nothing left to do.

Because it is MANAGED, `JOB CLEAR` cannot remove it.

## Cleanup waits for the new identity to be active

Immediately after a locked adoption, the current boot still runs under the old name.

At that point the old retained state is still live and must not be deleted.

`getPendingIdentityCleanup()` therefore reports no actionable cleanup while:

```text
pendingOldName == current deviceName
```

Cleanup becomes actionable after reboot when the current name is the new identity.

## Transactional cleanup bits

Each cleanup participant clears its own bit only after its operation succeeds.

If persisting the updated cleanup record fails, the in-memory state is rolled back so the next attempt still knows that cleanup is pending.

The migration is considered complete only when all pending bits are cleared.
