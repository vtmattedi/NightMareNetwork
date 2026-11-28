---
title: Firmware over the air (OTA)
description: Design of firmware updates streamed over NightMare Network itself, for Wi-Fi boards and ESP-NOW children alike.
section: architecture
order: 60
---

# Firmware over the air (OTA)

**Status:** design, 2026-11-28. Not implemented. Replaces the ArduinoOTA wrapper in
`src/Util/OTA.cpp` as the way to update boards in the field; ArduinoOTA stays available
for the bench only.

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
| `board` | the hardware profile's assembly model, as reported in `/info` |
| `version` | display version, for example `1.2.0+14.gabc1234` |
| `order` | `[major, minor, patch, commits]`, used for the downgrade check |
| `dirty` | built from uncommitted changes |
| `lib` | the library's `git describe` |
| `size`, `sha256` | of the binary |
| `keyId`, `sig` | Ed25519 signature over the canonical manifest without `sig` |

### Versions

The version comes from `git describe --tags` of the firmware project:

- a tag `v1.2.0` with 14 commits on top gives `version` `1.2.0+14.gabc1234` and `order`
  `[1, 2, 0, 14]`;
- uncommitted changes add `.dirty` and set `dirty`;
- **without a tag** the version is `0.1.0+<commits>.g<hash>`, `order` `[0, 1, 0, <commits>]`.

The stamp is generated into the build directory. It no longer rewrites tracked files, so
the per-project `src/Version/script.py` counters and the `include/Version.h` churn go away.
`NM_FIRMWARE_VERSION` takes the generated value.

### Board check

A board accepts an image only if `chip` matches its chip and `board` matches its hardware
profile. There is no firmware or project identity: any image signed with a trusted key and
built for the same chip and board may be installed. The image header's chip ID is checked as
well, and `size` must fit the inactive slot.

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
OTA START <sid> <sender> <manifest-b64>  → "ready <chunk> <window>" | "error <code>"
OTA COMMIT <sid> [now|at <epoch>]   → "verifying" | "scheduled <epoch>" | "error <code>"
OTA CANCEL <sid>                    → "cancelled"
OTA STATUS                          → the ota/state document
OTA CONFIRM                         → accept the image on probation now
OTA ROLLBACK                        → leave probation and boot the previous image now
```

The manifest must fit the command size limit; the encoded form is about 450 bytes.

### Data

```text
<device>/ota/need    receiver → sender   JSON, QoS 1, not retained
                     {"sid": 305419896, "ranges": [[0, 2048], [2048, 2048]]}

<device>/ota/data    sender → receiver   binary, QoS 1, not retained
                     magic "NO" | ver u8 | sid u32 | offset u32 | crc32 u32 | bytes
```

Integers are little-endian. The chunk size is negotiated in `ready`: 2 KB through a
gateway (about 10 ESP-NOW fragments), larger on a direct MQTT link.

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
  "error": null,
  "boot": { "running": "1.1.0+3.g9f00aa1", "previous": "1.0.5", "pending": null, "lastResult": "confirmed" }
}
```

A sender that restarts reads it and carries on.

### Serial transport

The same commands are typed on the serial console. Because the console is line-based
text and shares the port with logs, the data plane becomes two line forms:

```text
host → board   OTA DATA <sid> <offset> <crc32-hex> <base64 bytes>
board → host   @ota need {"sid": 305419896, "ranges": [[0, 512], [512, 512]]}
board → host   @ota state {...}
```

Lines starting with `@ota ` are machine lines that `nm-ota` picks out of the log stream.
The chunk size offered in `ready` is small on serial (512 bytes, about 700 characters a
line) so a line fits the console buffer. At 115200 baud a 1.4 MB image takes about
3 minutes; this path is for bench work and boards without a network, and `esptool` remains
the fast way to flash over USB.

### Capability

`/info` gains an `ota` section, filled at boot:

```json
"ota": { "available": true, "slotSize": 1900544, "running": "ota_0", "chip": "esp32", "board": "ESP32 DevKitC" }
```

`available` is true when the partition table has two application slots and the OTA service
is built in. A board with a single `factory` slot (Holmes today) reports `false` and
answers `OTA START` with `unavailable`.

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
- **Verifying:** SHA-256 of the written image, the manifest signature, and the image
  header's chip ID. Only then is the new slot set to boot.
- **Busy:** `OTA START` is refused while a session is open or the board is on probation.

### Probation

The image arrived over a working link, so the new image must bring that link back and keep
it. Both times are fixed in the library:

1. **Reconnect within 5 minutes** over the same path the image arrived on: MQTT for a
   Wi-Fi board, an authenticated gateway session for an ESP-NOW child.
2. **Stay up for 30 minutes** with that link, without a crash, a watchdog reset or an
   application self-test failure (a hook lets the application veto).
3. Only a crash, panic or watchdog reset counts as a failed boot; three of them roll back.
   A power-on reset restarts the 30 minutes and does not count.
4. `OTA CONFIRM` ends probation early; `OTA ROLLBACK` rolls back now.

Rollback is done by the library (boot counter and `esp_ota_set_boot_partition`), so it
works with the Arduino bootloader, which is built without bootloader rollback. If the
network itself is down after an update, a good image rolls back; that is accepted.

### Errors

One enum, reported in command replies and `ota/state`: `busy`, `unavailable`,
`unsupported_target`, `wrong_chip`, `wrong_board`, `older_version`, `dirty_image`,
`too_big`, `bad_manifest`, `bad_signature`, `unknown_key`, `session_mismatch`,
`hash_mismatch`, `flash_error`, `stalled`, `cancelled`, `self_test_failed`.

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

## Rollout

1. **OTA-L1:** the library service (commands, window, verify, board check, probation and
   rollback, `/info` capability), host tests and known-answer vectors.
2. **OTA-T1:** `nm-ota` over MQTT: `keygen`, `pack` (version stamp, manifest, signature),
   `login` profiles, `list`, `info`, `flash` (`--stage`, `--at`, `--allow-downgrade`,
   `--allow-dirty`), `commit`, `cancel`, `confirm`, `rollback`, `status`, `watch`, and a
   PlatformIO upload hook (`pio run -t upload --upload-port <address>`).
3. **OTA-T2:** the serial transport, in the library and in `nm-ota` (`--serial COM22`).
4. **OTA-F1:** enable on Sherlock, Watson and Dashboard; bench in namespace `turing`: a
   Wi-Fi board, an ESP-NOW child behind Holmes, a bad image that must roll back, a
   wrong-board image that must be refused, cancel and disconnect mid-transfer.
5. **OTA-F2:** re-partition Holmes (single `factory` slot) and Mycroft (`Huge_App`) over
   USB, keeping NVS where it is.
6. **OTA-B1/B2:** the backend as a sender (image store, rollouts, progress), then the web
   pages.

## Decided

- **Signing key:** the private key lives on the developer's PC, outside every repository,
  and only `nm-ota` uses it. The backend stores and relays signed images and never signs.
- **Who may update:** once the backend sends updates, only a super admin may start one.
