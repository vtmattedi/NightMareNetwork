---
title: Firmware over the air (OTA)
description: Design of firmware updates streamed over NightMare Network itself, for Wi-Fi boards and ESP-NOW children alike.
section: architecture
order: 60
---

# Firmware over the air (OTA)

**Status:** receiver side implemented in the library (OTA-L1, `NM_ENABLE_OTA_STREAM`,
`src/Ota/`); the MQTT sender `nm-ota` (OTA-T1, `tools/nm-ota/`) is implemented, the serial
transport and the backend are later tasks. Replaces the ArduinoOTA
wrapper in `src/Util/OTA.cpp` as the way to update boards in the field; ArduinoOTA
(`NM_ENABLE_OTA_ARDUINO`, formerly `NM_ENABLE_OTA`) stays available for the bench only and is independent of this service.
Where this page and the code differ, the code is right; see [Implementation](#implementation).

## Goal

Update any board in a namespace by its address, wherever it is: on Wi-Fi with its own MQTT
connection, or behind a gateway on ESP-NOW (later also behind a relay). The image travels
over NightMare Network itself, so there is one protocol, the gateway only forwards, and
the namespace's broker ACLs and ESP-NOW key already limit who can reach a board.

Out of scope: Secure Boot and flash encryption (they burn eFuses), updating anything other
than the application (see [Targets](#targets)), and resuming a transfer across a reboot of
the receiver.

## Prior art

Two mechanisms used at WakeCap were studied (read-only):

- **Mesh OTAP** (`gateway-esp-backend-transport`, `wirepas_ota_helper.py`): the sender
  pushes 5 KB chunks with a CRC-16 and a 1-byte chunk ID over MQTT and waits up to 60 s for
  `ACK`/`NAK` per chunk. Simple, but the 1-byte ID caps the image at about 1.25 MB, there
  is no resume, one NAK fails the transfer, and the sender blocks.
- **AWS IoT OTA** (`gateway-v2.0`, `aws_ota_jobs.yaml`): a job document announces the
  update, the **device requests** blocks over an MQTT stream and tracks missing blocks in a
  bitmap, the image is verified against a code-signing certificate, and a self-test after
  the reboot accepts the image or rolls back.

This design follows the second: the receiver drives the transfer.

## Concepts

OTA is a **platform service**, like Status, Info and Telemetry. It is not a Resource: an
application does not declare it, it is not in the manifest and it has no STRICT/OPTIMISTIC
synchronization.

| Role | Who | Keeps |
|---|---|---|
| Sender | the `nm-ota` tool now, the backend later | nothing it cannot rebuild from `ota/state` |
| Receiver | the board being updated | the authoritative session state |
| Forwarder | a gateway, later a relay | nothing; it forwards topics as usual |

### Senders

- **`nm-ota`** is the primary sender and needs no backend, much like `esptool`: it packs
  and signs on the developer's PC and sends to a board by address or label.
- **The backend** is optional, a helper for a fleet: it stores signed images, shows every
  board's version, and runs staged or scheduled rollouts. It sends exactly what `nm-ota`
  sends and never signs.
- `OTA START` carries a short `sender` label (`nm-ota@vitor-pc`, `backend:rollout-12`)
  that `ota/state` reports, so a second sender is told `busy` and who holds the session.

### Transports

The method (commands, `need`/`data`, state) is the same on every transport; only the
carrier changes.

| Transport | Reaches | Carrier |
|---|---|---|
| MQTT | any board in the namespace, directly or behind a gateway | the topics below |
| Serial | the board on the USB port | the serial console, see [Serial transport](#serial-transport) |

### How `nm-ota` joins

- **MQTT:** `nm-ota` is a namespace member that is not a device (no address, no
  `/status`), like an HMI. It uses its own broker login per PC and namespace, issued on the
  super admin Broker page as a `tool` client with role `nm-<ns>` (for example
  `nm-home-tool-vitorpc`), so it reaches `nm/<ns>/#` only and can be disabled alone. It needs
  the broker URL and the NM Root CA, and uses a fresh client ID per run. `nm-ota login --ns
  <ns>` stores the profile; the password goes to the OS keyring (Windows Credential
  Manager), never to a plain file.
- **Serial:** no credentials; physical access to the port is the authorization.
- In both cases the image signature still decides what the board runs.

- **Image:** the application binary plus a manifest, identified by its SHA-256.
- **Session:** one transfer to one board, identified by a 32-bit `sid` the sender chooses.
  A board has at most one session.
- **Boot record:** kept in NVS across reboots; drives probation and rollback.

## Manifest

| Field | Meaning |
|---|---|
| `target` | what is written. Only `app` in v1 |
| `chip` | chip model, for example `esp32`, `esp32c3`, `esp32s3`, `esp32p4` |
| `board` | a label for people (by default the chip); never checked by the receiver, see [Chip check](#chip-check) |
| `version` | display version, for example `1.2.0+14.gabc1234` |
| `order` | `[major, minor, patch, commits]`, used for the downgrade check |
| `dirty` | built from uncommitted changes |
| `lib` | the library's `git describe` |
| `size`, `sha256` | of the binary |
| `keyId`, `sig` | Ed25519 signature over the canonical manifest without `sig` |

### Canonical encoding

The manifest is **binary with a fixed layout**, so there is nothing to canonicalise: the bytes
that are signed are exactly the bytes that are sent. All integers are little-endian. The
manifest on the wire (the `<manifest-b64>` of `OTA START`) is `body || sig`, base64 with
`=` padding and nothing else (no line breaks; the decoder rejects non-canonical padding bits).

```text
body:
  u8        format      1
  u8        target      0 = app (another value parses, then START answers unsupported_target)
  u8        flags       bit 0 = dirty; every other bit must be 0
  u32       size        bytes of the application binary
  u8[32]    sha256      of the application binary
  u16 u16 u16 u32       order: major, minor, patch, commits
  str       chip        1..16 chars
  str       board       1..40 chars
  str       version     1..40 chars
  str       lib         0..40 chars
  str       keyId       1..16 chars
sig:
  u8[64]    Ed25519 signature
str = u8 length, then that many printable ASCII bytes (0x20..0x7E)
```

The signature is Ed25519 (RFC 8032, "pure" mode) over the **domain prefix**
`"NM-OTA-MANIFEST-V1"` plus a NUL byte (19 bytes), followed by `body`. The prefix keeps a
manifest signature from being valid for anything else the same key might sign. The
parser is strict: an unknown format, an unknown flag bit, a bad string, a length that does
not match, or trailing bytes make the manifest `bad_manifest`. The longest possible manifest is
270 bytes (360 base64 characters), so `OTA START` fits `NM_MAX_MESSAGE_LEN` (512).

`tests/vectors/ota_vectors.py` is the reference implementation (it contains an RFC 8032
signer) and generates the known-answer vectors used by `tests/host`. A signing tool must
produce byte-identical output.

### Signed file (`.nmfw`)

`nm-ota pack` writes the signed image as one file, so it can be stored, copied and flashed
later without the build tree. The container is for the PC only; the board never sees it.

```text
"NMFW"          4 bytes magic
u8              container version, 1
u16 LE          manifest length (the wire manifest, body || sig)
manifest        exactly the bytes that `OTA START` carries before base64
binary          the application image, `size` bytes
```

`nm-ota` checks the length and the SHA-256 when it loads the file; the signature is the
board's to verify.

### Target: the chip

What an image targets is the **chip model** and nothing else: an `esp32c3` image runs on any
ESP32-C3 board, whichever module or carrier it sits on. The chip is a fact of the silicon, read
by the ESP-IDF SDK on both sides: `nm-ota pack` reads it from the image header the SDK wrote
(`--chip` only overrides, with a warning when it disagrees), and the receiver takes it from
`esp_chip_info()` and reports it in `/info` `ota.chip`. Senders (`nm-ota`, the backend) compare
`chip` before sending; the receiver's own check stays the final word.

`board` stays in the manifest so the wire format does not change, but it is only a label for
people: `nm-ota pack` fills it with the chip unless `--board` or `custom_nm_board` in
`platformio.ini` give something more readable. No receiver or sender compares it.

**Older receivers.** Firmware built before 2026-12-08 compared `board` with its (since
removed) hardware profile's model exactly (`wrong_board`). To update such a board, pack its first chip-only image
with `--board` set to the model it reports in `/info` `ota.board`; once it runs the new
firmware the label no longer matters.

`lib` is the `git describe` of the NightMareNetwork the project builds with: found in
`include/nightmarenetwork` (submodule), `lib/nightmarenetwork`, or `.pio/libdeps/*/NightMareNetwork*`
(then `library.json`'s version, since a PlatformIO copy has no `.git`); `--lib` and `--lib-dir` override.

### Trusted keys

A board carries a short list of Ed25519 public keys, compiled in through one macro:

```cpp
#define NM_OTA_TRUSTED_KEYS {"nm-2026", "<64 hex digits>"}, {"nm-2027", "<64 hex digits>"},
```

Every entry is followed by a comma; `keyId` of the manifest selects the entry. Rotating a
key means shipping an image that trusts both, then one that drops the old one. With no keys
the board refuses every image (`unknown_key`) and logs a warning at boot.

### Versions

A firmware project's version lives in its git tags and nowhere else. A release is an annotated
tag `vMAJOR.MINOR.PATCH`; a build computes its version with `git describe --tags`:

| The tree | `version` | `order` |
| --- | --- | --- |
| on the tag `v1.2.0` | `1.2.0+0.gabc1234` | `[1, 2, 0, 0]` |
| 14 commits after it | `1.2.0+14.gabc1234` | `[1, 2, 0, 14]` |
| with uncommitted or new files | `1.2.0+14.gabc1234.dirty.f3a91c` | `[1, 2, 0, 14]`, `dirty` |
| no tag yet | `0.1.0+<commits>.g<hash>` | `[0, 1, 0, <commits>]` |

The six digits after `.dirty` fingerprint the uncommitted edits, so two bench builds of one
commit never report the same version.

When to bump:

- **major:** a breaking change for whoever uses the device: a Resource or Config renamed or
  removed, or a value that changes meaning. While the project is at `0.x`, bump minor instead.
- **minor:** new Resources, Configs or behaviour.
- **patch:** fixes.

`nm-project-version show` prints the version; `nm-project-version bump patch|minor|major` tags a
clean tree as the next release. Pushing the tag stays a separate `git push`.

#### Stamping a build

```ini
extra_scripts = pre:${platformio.libdeps_dir}/${this.__env__}/NightMareNetwork/tools/nm-ota/platformio/nm_version_stamp.py
```

The pre-script writes `nm_version.h` and `nm_version.json` into the build directory; no tracked
file changes. The library compiles the header into one translation unit
(`Core/FirmwareVersion.cpp`), so a new version does not rebuild the firmware, and `nm-ota` reads
the JSON next to `firmware.bin`. The board and the manifest therefore report the same string.
It needs git and Python, which PlatformIO already has; `nm-ota` does not have to be installed.

### Bench and release

Both lanes send the same signed image with the same key. They differ in what the sender allows.

| | Bench | Release |
| --- | --- | --- |
| For | trying an edit on one board, many times an hour | what the fleet runs |
| Tree | anything, committed or not | clean, tagged |
| Command | `pio run -t upload --upload-port <device>` with `custom_nm_flags = --bench` in a bench environment | `nm-project-version bump ...`, build, `nm-ota flash` or the backend |
| Dirty or older image | accepted (`--bench` lifts both) | refused |
| `sender` | `bench@<host>` | `nm-ota@<host>` or the backend |

A board on a bench build says so in its version (`.dirty.` for uncommitted edits). Going back to
a release is an ordinary flash of it; when the bench build has a higher `order`, that needs
`--allow-downgrade`. Probation and rollback apply to both lanes.

### Chip check

A board accepts an image only if `chip` matches its own chip. There is no board, firmware or
project identity: any image signed with a trusted key and built for the same chip may be
installed, and the `board` label is ignored. The image header's chip ID is checked as well,
and `size` must fit the inactive slot.

### Targets

`target` is in the format now so later uses do not need a new protocol version: writing a
file to the filesystem or an SD card, a filesystem image, a co-processor (Dash-P4's C6).
They behave differently (no second slot, no rollback, a different verify path), so v1
accepts only `app` and answers `unsupported_target` for anything else.

## Wire protocol

All topics are namespace-relative and follow [MQTT topics](../protocols/topics.md).

### Control: commands

Control uses NightMare commands, so it works from the serial console, `console/in` and
MQTTP (`console/controlled/<id>/in|out`) with no new transport.

```text
OTA START <sid> <sender> <manifest-b64> [flags]  → "ready <chunk> <window>" | "error <code>"
OTA COMMIT <sid> [now|at <epoch>]   → "verifying" | "scheduled <epoch>" | "error <code>"
OTA CANCEL <sid>                    → "cancelled"
OTA STATUS                          → the ota/state document
OTA CONFIRM                         → "confirmed": accept the image on probation now
OTA ROLLBACK                        → "rolling_back": leave probation, boot the previous image
```

- `sid` is a decimal u32 chosen by the sender, never 0. `sender` is 1..40 characters from
  `A-Z a-z 0-9 @ : . _ -`.
- `flags` is optional: a comma-separated list of `downgrade` (lifts `older_version`) and
  `dirty` (lifts `dirty_image`), or `-`. Nothing else lifts those two checks.
- `ready <chunk> <window>`: the chunk size in bytes and the window in chunks (8). The chunk
  is 2048 when the board is an ESP-NOW child, 4096 otherwise.
- `START` with the session that is already open and the same manifest (a restarted sender, or
  a paused session) answers `ready` again and carries on; any other `START` while a session is
  open or on probation answers `error busy`.
- `COMMIT` is valid when the state is `received`. `at <epoch>` needs a valid clock
  (`error no_clock`); an epoch already in the past means now. `CANCEL` also removes a scheduled
  commit. Errors are `error <code>` with the command result false.

The whole command line is limited by `NM_MAX_MESSAGE_LEN` (512); a manifest takes at most 360
characters of it.

### Data

```text
<device>/ota/need    receiver → sender   JSON, QoS 1, not retained
                     {"sid": 305419896, "ranges": [[0, 2048], [2048, 2048]]}

<device>/ota/data    sender → receiver   binary, QoS 1, not retained
                     magic "NO" | ver u8 | sid u32 | offset u32 | crc32 u32 | bytes
```

Integers are little-endian. `ver` is 1; `crc32` is CRC-32/ISO-HDLC (the zlib CRC) of the
`bytes` only. A frame with another magic or version, a bad CRC, an empty body, another `sid`,
or any chunk that is not exactly the next one is dropped silently. The chunk size is
negotiated in `ready`: 2 KB through a gateway (about 10 ESP-NOW fragments), 4 KB on a direct
MQTT link.

Both carriers deliver binary payloads unchanged and neither needs a change: the MQTT client
accepts messages up to 32 KB, and ESP-NOW fragments a message over up to 255 frames of 240
bytes (about 61 KB), reassembling it in order. A chunk is `15 + chunk` bytes, plus the topic
(with older firmware ESP-NOW topics are at most 63 bytes, so the device name must stay short enough for
`<device>/ota/data`). One lost fragment loses the whole chunk, which `need` then asks for
again. Messages are published at the library's transport QoS (currently 0): the design does
not rely on delivery, only on the receiver asking again.

**Timing.** After `ready` the first `need` goes out on the next tick; each accepted chunk
frees a slot and publishes the next range. A receiver that has been quiet for 4 seconds asks
for the whole window again (also on reconnect). 2 minutes without a written chunk make the
session `paused`; a valid chunk or the same `START` resumes it; 10 minutes of pause drop it
(`stalled`).

**Flow control is the receiver's.** After `ready` it requests as many chunks as the window
allows. A chunk is written only when it is the next one in order and its CRC is correct;
each write frees a window slot and triggers the next `need`. A lost, duplicate,
out-of-order or corrupt chunk is simply requested again. There is no per-chunk
acknowledgement, so the sender never blocks.

### State

`<device>/ota/state`, retained JSON, is the authoritative session state:

```json
{
  "state": "receiving",
  "sid": 305419896,
  "received": 524288,
  "size": 1445392,
  "version": "1.2.0+14.gabc1234",
  "sender": "nm-ota@vitor-pc",
  "chunk": 2048,
  "window": 8,
  "error": null,
  "boot": { "running": "1.1.0+3.g9f00aa1", "previous": "1.0.5", "pending": null, "lastResult": "confirmed" }
}
```

A sender that restarts reads it and carries on. `state` is one of `idle`, `receiving`,
`paused`, `received`, `verifying`, `rebooting`, `probation`, `confirmed`, `rolled_back`. `sid`,
`received`, `size`, `version` and `sender` are `null` when there is no session; after a failed
session they stay, with `error` set. `chunk` and `window` appear while receiving or paused;
`commitAt` appears while a scheduled commit waits. `boot.lastResult` is `none`, `confirmed` or
`rolled_back`, and after a rollback `boot.reason` says why (`crash_loop`, `no_link`,
`self_test_failed`, `manual`, `boot_failed`). The state is published retained on every
transition, every 2 seconds at most while data flows, and again whenever the transport
connects. `confirmed` and `rolled_back` are resting states: the board accepts a new `START`.

The reboot ends the session, so on `probation` the session fields are `null` again. Until the
board confirms, the new image is `boot.pending` and `boot.running` still names the last
confirmed one; confirming moves `pending` to `running` (and the old `running` to `previous`).
A sender that waits for the new image after the commit therefore looks for its version in
`boot.pending` on probation and in `boot.running` once confirmed.

### Serial transport

The same commands are typed on the serial console. Because the console is line-based
text and shares the port with logs, the data plane becomes two line forms:

```text
host → board   OTA DATA <sid> <offset> <crc32-hex> <base64 bytes>
board → host   @ota need {"sid": 305419896, "ranges": [[0, 512], [512, 512]]}
board → host   @ota state {...}
```

**Line forms.** `sid` and `offset` are decimal; the CRC is exactly 8 hex digits (either
case) of the CRC-32 (the one in the binary frame) of the decoded bytes; the bytes are
canonical base64 with padding. Fields are separated by blanks, and the command word and
`DATA` are case-insensitive. `OTA DATA` feeds the same engine as `ota/data`, so a chunk is
accepted only when it is the next one in order, exactly as long as it should be, and for the
open `sid`; anything else is dropped without a reply. A good chunk gets no reply at all (one
line per chunk would double the traffic). A malformed line answers a plain `error <code>`
with `bad_args`, `bad_sid`, `bad_offset`, `bad_crc_field`, `bad_base64`, `bad_crc` or
`line_too_long`; a sender can treat it as a hint, since the receiver asks for the chunk
again anyway.

**Machine lines.** A line that starts with `@ota ` (`@ota need <json>`, `@ota state <json>`)
is a machine line. The JSON never contains a line break. Each is handed to the port in one
write while holding the console lock that log lines and command replies also use
(`Core/ConsoleOut`), so a log line can never land in the middle of it. The line ending is
`\n` on ESP-IDF consoles and `\r\n` on Arduino ones; a reader strips both. `need` has the
same content as the MQTT document, `state` is the `ota/state` document (not retained: there
is no broker). `OTA STATUS` returns it on demand, and a restarted sender that sends
`OTA START` again gets `ready` and a fresh `need`.

**Transport follows the session.** The engine remembers which transport accepted `START`.
`need` and `state` go to that transport only: a session started from the serial console
writes `@ota` lines and nothing to MQTT; a session started over MQTT, `console/in` or any
other source keeps using `ota/need` and `ota/state`, whether or not a serial cable is
attached. A `START` for the open session that arrives on the other transport is refused with
`busy`, because the chunk size was fixed for the first one; `OTA CANCEL` frees the board.
One exception: when the board reconnects to MQTT during a serial session it still publishes
the retained `ota/state` once, so the broker's copy does not go stale. `OTA DATA` is
accepted from any source; the `sid` is the only check.

**Chunk size and limits.** `ready` offers 512 bytes and a window of 8 on serial. A 512-byte
chunk is 684 base64 characters, so the longest `OTA DATA` line is
`9 + 10 + 1 + 10 + 1 + 8 + 1 + 684 = 724` characters. The generic command limit
(`NM_MAX_MESSAGE_LEN`, 512) would reject it, so `OTA DATA` is recognised before the
tokenizer and checked against its own limit of 768 characters (`Ota::MaxDataLine`; the
largest chunk that fits is 546 bytes). The console line buffer follows: in a build with
`NM_ENABLE_OTA_STREAM` the serial resolver holds 768 characters instead of 512, so other
commands between 513 and 768 characters now answer an error instead of being cut off
silently. The receive buffer of the serial driver (`NM_SERIAL_RX_BUFFER`) defaults to 1024
in such a build (it was 512) and is also applied to the Arduino `Serial` when the library
starts it; an application that starts `Serial` itself must call
`Serial.setRxBufferSize(1024)` before `begin()`, or the board loses lines whenever its loop
is slow.

**Speed and pacing.** At 115200 baud a 512-byte chunk is 724 characters, about 63 ms on the
wire, which bounds the rate to roughly 7 KB/s: a 1.4 MB image takes about 3.5 minutes. The
sender should write one window (8 lines, about 0.5 s) and then wait for the next
`@ota need`; it never needs to wait between lines. If the board drops a line, the
receiver's own 4-second retry fixes it. This path is for bench work and boards without a
network, and `esptool` remains the fast way to flash over USB. On a USB-CDC console the host
must keep the port open and read it: a console nobody reads can block a write for a moment
and then drop it.

**What `nm-ota --serial` has to do.** Open the port at 115200 8N1 without toggling DTR/RTS
into a reset, send commands as `<line>\n`, read lines and treat those starting with `@ota `
as machine lines (everything else is log output or a command reply such as `ready 512 8`,
`verifying` or `error <code>`). Send `OTA START` and wait for its reply before the first
`OTA DATA`. Answer each `@ota need` by sending the requested ranges as `OTA DATA` lines, in
order. After `OTA COMMIT` the board reboots and the port disappears for a few seconds
(re-open it); `@ota state` lines then report `probation` and `confirmed`.

### Capability

`/info` gains an `ota` section, filled at boot:

```json
"ota": { "available": true, "slotSize": 1900544, "running": "ota_0", "chip": "esp32" }
```

`available` is true when the partition table has two application slots and the OTA service
is built in. A board with a single `factory` slot (Holmes today) reports `false` and
answers `OTA START` with `unavailable`. `slotSize` is the size of the inactive slot, `running`
the label of the running one, `chip` the chip model from `esp_chip_info()`. A build without `NM_ENABLE_OTA_STREAM` reports only `{"available": false}`.

## Update paths

One receiver, several ways to start an update. The receiver is the stream OTA: engine, window,
manifest, signature check, chip check, probation and rollback. Every path below only decides
how an update is started and where the bytes come from, so the trust rules apply once, in the
same place, whichever path a board was built with. Each path is its own compile-time switch, so a
board carries only the paths it uses, and an enabled path starts on a command or a user action,
never by itself (no open port and no fetch loop on an idle board).

| Switch | Path | Status | Signed | Typical board |
|---|---|---|---|---|
| `NM_ENABLE_OTA_STREAM` | The receiver, driven over NMNW by `nm-ota` or the backend, through MQTT or a gateway; includes the serial transport (`OTA DATA` console lines) | implemented, bench pending | yes | every board that can be updated remotely |
| `NM_ENABLE_OTA_ARDUINO` | ArduinoOTA listener (UDP 3232), for the bench and for boards that do not have the stream OTA yet. Old name: `NM_ENABLE_OTA` | implemented | no | Wi-Fi boards during bring-up |
| `NM_ENABLE_OTA_PUSH` | A TCP listener a PC pushes to (the DashLink push of Dashboard and Dash-P4), feeding the receiver | planned; the two boards keep their private writers until then | yes | boards that need an offline path without MQTT |
| `NM_ENABLE_OTA_PULL` | The board fetches an image from a URL and feeds the receiver | planned | yes | Wi-Fi boards with internet |

`NM_ENABLE_OTA_PUSH` and `NM_ENABLE_OTA_PULL` are not defined by the library yet; they are the
names reserved for these paths. Rules for every path:

- **One verification.** A path supplies ranges and bytes. It never writes a slot itself and never
  decides whether an image is accepted.
- **Nothing runs by default.** A listener opens on a command or a user action and closes on its
  own after an idle time, the way DashLink update mode does.
- **Unsigned paths are marked.** ArduinoOTA writes an image with no signature check. Building it
  together with `NM_ENABLE_OTA_STREAM` logs a warning at boot, since it bypasses the trust
  rules; keep it for the bench.
- **Footprint.** The receiver is the only part with real size and it is optional. A board with
  one application slot (an ESP-NOW child on a factory-only table) keeps all of them off.

## Receiver state machine

```text
idle ──START ok──► receiving ──all bytes──► received ──COMMIT──► verifying ──ok──► rebooting
  ▲                  │ stalled > 2 min: paused, resumable for 10 min              │
  │                  │                                                            ▼
  └── CANCEL, timeout, flash error ◄──────────────────────────────────────── probation
                                                                              │        │
                                                                       healthy        failed
                                                                              ▼        ▼
                                                                         confirmed  rolled_back
```

- **Transfer and activation are separate.** `received` waits for `COMMIT`, which can be
  immediate or scheduled. Until then the board runs its current image normally.
- **Verifying:** the write is closed (ESP-IDF validates the image structure), then SHA-256 of
  what is really in flash, the image header's magic and chip ID, and the manifest signature
  once more. Only then is the boot record written and the new slot set to boot. The work is
  done a slice per tick, so the loop is not blocked.
- **Busy:** `OTA START` is refused while a session is open or the board is on probation.
- `START` also checks, in this order: `unavailable`, arguments, the manifest (`bad_manifest`,
  `unsupported_target`), the key and signature (`unknown_key`, `bad_signature`), `wrong_chip`,
  `too_big`, `older_version`, `dirty_image`. A failed `START` changes nothing.
  `older_version` compares `order` with the running `NM_FIRMWARE_VERSION`; a running version
  that does not start with `major.minor.patch` is treated as oldest.

### Probation

The image arrived over a working link, so the new image must bring that link back and keep
it. Both times are fixed in the library:

1. **Reconnect within 5 minutes** over the same path the image arrived on: MQTT for a
   Wi-Fi board, an authenticated gateway session for an ESP-NOW child. The path is the
   active connection when `START` was accepted and is kept in the boot record.
   **Started over serial:** if the board has a network connection up when `START` is
   accepted, that connection is the path and the rule above applies unchanged (a USB cable
   does not excuse an image that cannot reach the network). If it has none (a board without
   a network, or one that is offline), no path is required: the 5-minute window does not
   apply and probation is the healthy uptime alone, 30 minutes without a crash, watchdog
   reset or failed self-test. The boot record keeps a flag that the update was serial (the
   top bit of its path byte), so the probation and its result are reported as `@ota state`
   lines on the console.
2. **Stay up for 30 minutes** with that link (the 30 minutes start when it first comes up,
   and a drop longer than 5 minutes rolls back), without a crash, a watchdog reset or an
   application self-test failure: `NightMare::Ota::OnSelfTest(bool (*)())` lets the
   application veto, once, when the time is up.
3. Only a crash, panic or watchdog reset (`ESP_RST_PANIC`, `ESP_RST_INT_WDT`,
   `ESP_RST_TASK_WDT`, `ESP_RST_WDT`) counts as a failed boot; three of them roll back.
   A power-on reset does not count; every boot restarts both timers, because they run in RAM.
   Brownout, software restart and the reset of the update itself neither count nor roll back.
4. `OTA CONFIRM` ends probation early; `OTA ROLLBACK` rolls back now.

The boot record lives in NVS (namespace `nm_ota`, key `boot`): the running version, the
previous version, the pending version and its slot, the slot to roll back to, the path, the
crash counter and the last result. Crashes are counted when `NightMare::Ota::begin()` runs
(from `startNightMareESP()`), so an image that crashes before that point is not counted;
an application that can do that calls `begin()` first thing in `setup()`. If the
bootloader starts the old slot although an update was pending, the next boot reports
`rolled_back` with reason `boot_failed`. If the previous slot cannot be activated, the
rollback is abandoned and the board stays on probation until `OTA CONFIRM`.

Rollback is done by the library (boot counter and `esp_ota_set_boot_partition`), so it
works with the Arduino bootloader, which is built without bootloader rollback. If the
network itself is down after an update, a good image rolls back; that is accepted.

### Errors

One enum, reported in command replies and `ota/state`: `busy`, `unavailable`,
`unsupported_target`, `wrong_chip`, `older_version`, `dirty_image`,
`too_big`, `bad_manifest`, `bad_signature`, `unknown_key`, `session_mismatch`,
`hash_mismatch`, `flash_error`, `stalled`, `cancelled`, `self_test_failed`.

Three codes are added for commands that cannot be applied: `not_ready` (the command does not
fit the state, for example `COMMIT` before the image is complete, or `CONFIRM` outside
probation), `bad_args` (malformed `sid`, `sender` or flags) and `no_clock` (`COMMIT at` without
a valid clock). `self_test_failed` is reported as the rollback `reason`.

`older_version` and `dirty_image` are lifted only by sender flags in `OTA START`; the image
must still carry a valid signature.

## Trust

Inside a namespace every member is trusted to command any device. OTA needs more than that,
because one bad image takes a board over or bricks it. **The signature decides, not the
sender:** a board installs only images signed by a key it carries (`keyId` selects among a
small compiled-in list, so keys can be rotated). The broker ACLs and the namespace key
decide who can talk to a board; the signature decides what it will run.

## Gateways and relays

- A gateway forwards `ota/need` and `ota/data` like any other topic and keeps no OTA state.
- A gateway updating itself receives its session over its own MQTT connection and keeps
  forwarding during the transfer; only its reboot drops the children briefly.
- One ESP-NOW link is shared, so a sender runs one child session per gateway at a time.
  The gateway reports `ota_busy` in its state as a scheduling hint.
- A relay (R1) needs nothing extra: it forwards the same topics.

## Implementation

`NM_ENABLE_OTA_STREAM=1` (default 0) turns the service on; it needs `NM_ENABLE_NETWORK`,
`NM_ENABLE_CONSOLE` and `NM_ENABLE_SETTINGS`, builds on the Arduino and ESP-IDF frameworks, and
uses `esp_ota_*` and `esp_partition_*` only. The partition table needs two application slots.

```text
src/Ota/OtaCodec        CRC-32, base64, the ota/data frame
src/Ota/OtaSha256       SHA-256 (same code on device and host)
src/Ota/OtaManifest     canonical encoding, strict parser, trusted keys, versions
src/Ota/OtaWindow       receiver-driven window and need ranges
src/Ota/OtaProbation    boot record, boot decision, probation timers
src/Ota/OtaEngine       the state machine, against an abstract Platform
src/Ota/OtaService      the ESP side: Platform on esp_ota/NVS/topics, OTA command, /info
src/Ota/vendor          Monocypher 4.0.2 (Ed25519), BSD-2-Clause OR CC0-1.0
```

**Ed25519.** ESP-IDF's mbedTLS has no Ed25519 (it only defines the curve family constants), so
verification uses Monocypher's `crypto_ed25519_check`: one small audited C file pair, dual
BSD-2-Clause / CC0, constant-time, no allocation. Its only change is a guard that compiles it
away unless `NM_ENABLE_OTA_STREAM` is on. Verification runs on a short-lived 6 KB task so it
does not depend on the stack of the network task that delivered the command.

**Threads.** The engine is guarded by one recursive mutex. Documents it wants to publish are
queued and sent after the lock is released.

**Topics** are subscribed and routed like `console/in`: `<device>/ota/data` is subscribed on
every connect of the transport and delivered to the service by the message router, so an
ESP-NOW child receives it through its gateway exactly like any other topic.

**Tests.** `python tests/host/run.py` builds and runs `tests/host/ota_host_test.cpp` on the
PC (any C++17 compiler; `pip install ziglang` is enough on Windows) against a fake flash,
clock and network: frame codec, base64, SHA-256 and Ed25519 known answers, manifest parsing,
the window, every `START` error, the transfer, stall/pause/resume, scheduled commit, each verify
failure, and probation with fake clocks and reset reasons. `tests/vectors/ota_vectors.py`
generates `tests/host/OtaVectors.h` (`--check` verifies it). Build checks:
`tests/pio_smoke_default` env `ota_stream` (Arduino) and `tests/pio_smoke_idf` env `idf_ota`.

**Not covered by anything automated** (needs a board): the `esp_ota_*` calls, NVS, the real
bootloader fallback, ESP-NOW delivery of a 2 KB chunk, and the timing of verification on an ESP32.

## Rollout

1. **OTA-L1 (done):** the library service (commands, window, verify, chip check, probation
   and rollback, `/info` capability), host tests and known-answer vectors.
2. **OTA-T1 (done, `tools/nm-ota`):** `nm-ota` over MQTT: `keygen`, `pack` (version stamp, manifest, signature),
   `login` profiles, `list`, `info`, `flash` (`--stage`, `--at`, `--allow-downgrade`,
   `--allow-dirty`), `commit`, `cancel`, `confirm`, `rollback`, `status`, `watch`, and a
   PlatformIO upload hook (`pio run -t upload --upload-port <address>`).
3. **OTA-T2:** the serial transport, in the library and in `nm-ota` (`--serial COM22`), both done.
4. **OTA-F1:** enable on Sherlock, Watson and Dashboard; bench in namespace `turing`: a
   Wi-Fi board, an ESP-NOW child behind Holmes, a bad image that must roll back, a
   wrong-chip image that must be refused, cancel and disconnect mid-transfer.
5. **OTA-F2:** re-partition Holmes (single `factory` slot) and Mycroft (`Huge_App`) over
   USB, keeping NVS where it is.
6. **OTA-B1/B2:** the backend as a sender (image store, rollouts, progress), then the web
   pages.

## Replacing the per-project version stamp

Older projects stamp versions with `pre:src/Version/script.py`: it increments
`src/Version/version`, rewrites `include/Version.h` on every upload and leaves the repository
dirty. To move a project:

1. Commit, then tag where the old counter stands (`git tag -a v0.1.132 -m v0.1.132`).
2. Replace the old `pre:` line in `platformio.ini` with the `nm_version_stamp.py` line above, and
   delete any hard-coded `NM_FIRMWARE_VERSION`.
3. Delete `src/Version/`. Where the sources read `VERSION` from `include/Version.h`, switch them
   to `NightMare::firmwareVersion()` (`<Core/FirmwareVersion.h>`) and delete the header.
4. To push over the air, add the upload hook (`tools/nm-ota/platformio/nm_ota_upload.py`) with
   `upload_protocol = custom`.

## Decided

- **Signing key:** the private key lives on the developer's PC, outside every repository,
  and only `nm-ota` uses it. The backend stores and relays signed images and never signs.
- **Who may update:** once the backend sends updates, only a super admin may start one.
