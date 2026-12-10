# nm-ota

Pack, sign and flash NightMare firmware over MQTT. Sender side of the OTA stream described in
[`docs/architecture/ota.md`](../../docs/architecture/ota.md). Python 3.11+, Windows first, portable.

## Install

```powershell
uv tool install ./tools/nm-ota          # or: pipx install ./tools/nm-ota   or: pip install ./tools/nm-ota
nm-ota --help
```

Dependencies: `paho-mqtt` (MQTT client), `cryptography` (Ed25519; `esptool`, which every PlatformIO
ESP32 setup already has, depends on it too, and it ships Windows wheels), `keyring` (broker password in
Windows Credential Manager / Keychain / Secret Service).

## First use

```powershell
nm-ota keygen --key-id nm-2026        # key in %APPDATA%\nm-ota\keys, never printed; prints the NM_OTA_TRUSTED_KEYS entry
nm-ota login --ns turing --broker mqtts://broker.example:8883 --ca C:\path\nm-root-ca.pem --username nm-turing-tool-mypc
nm-ota list                           # address, label, online, chip, board, version, ota.available
```

`login` stores the profile in `profiles.json` (config dir) and the password in the OS keyring
(`--password-stdin` for scripts; `NM_OTA_PASSWORD` overrides the keyring, for CI). Several profiles:
`--ns <ns>` or `--profile <name>` selects one on every command, `--ns -` is the legacy empty
namespace (no topic prefix). The topic root defaults to `nm` (`--topic-root`).
`NM_OTA_HOME` moves the config dir.

## Commands

| Command | |
|---|---|
| `keygen [--key-id]` / `keys` | create a signing key / list them as trusted-key entries |
| `pack fw.bin [-o x.nmfw] [--project-dir --env --board --chip --key-id --lib --lib-dir --set-version]` | sign into a `.nmfw` |
| `login`, `logout`, `profiles` | broker profiles |
| `list`, `info <dev>`, `status <dev>` | what is in the namespace |
| `flash <dev> <x.nmfw\|fw.bin> [--stage] [--at T] [--allow-downgrade] [--allow-dirty] [--bench] [--sender L]` | send and activate; `--bench` allows a dirty or older image |
| `commit [--at T]`, `cancel`, `confirm`, `rollback`, `watch` `<dev>` | session and probation control |

`<dev>` is an address or a label. `--at` takes an epoch, `+10m`, or `2026-12-01T03:00` (local).
Exit codes: 0 ok, 1 error (receiver error codes are explained), 3 rolled back.

`flash` with a `firmware.bin` packs on the fly (same options as `pack`). It sends `OTA START` through
MQTTP, answers the board's `ota/need` requests with `ota/data` frames, resumes when the broker drops
(the retained `ota/state` is the truth; a paused session is restarted with the same `START`; a
restarted `nm-ota` re-attaches to its own open session), commits (`now`, `--at`, or `--stage` to stop at
`received`) and waits until the board is back on the new version on probation.

## Serial

`flash`, `status`, `commit`, `cancel`, `confirm`, `rollback` and `watch` take `--serial PORT [--baud N]`
(default 115200) instead of a device: `nm-ota flash --serial COM22 fw.nmfw`. No broker login is
needed; the board's own firmware (with `NM_CONSOLE_SERIAL`) must be on the port. The same
commands are typed on the console and the image goes as `OTA DATA <sid> <offset> <crc32-hex>
<base64>` lines of 512 bytes; the board answers with `@ota need {...}` / `@ota state {...}` lines,
which are picked out of the log stream (log lines and command replies are told apart, see
`serial_link.py`). DTR/RTS are held low so opening the port does not reset the board. The port
may vanish while the board reboots (USB-CDC); it is reopened for up to 30 s and the state is
asked with `OTA STATUS`. At 115200 baud expect about 7 KB/s. Protocol:
[Serial transport](../../docs/architecture/ota.md#serial-transport).

## PlatformIO

```ini
[env:esp32dev]
upload_protocol = custom
extra_scripts = post:path/to/nm_ota_upload.py
custom_nm_board = ESP32 DevKitC   ; optional label, not checked
custom_nm_ns = turing            ; optional
```

```powershell
pio run -t upload --upload-port kitchen
```

The script only sets `UPLOADCMD` to `nm-ota flash ... <port> "$SOURCE"`; `nm-ota` must be on PATH (or set
`NM_OTA`). Options: `custom_nm_ns`, `custom_nm_profile`, `custom_nm_board`, `custom_nm_flags`.

## Tests

```powershell
cd tools/nm-ota
uv venv; uv pip install -e ".[test]"; .venv\Scripts\python -m pytest
# or: uv run --extra test pytest
```

The tests start an in-process MQTT broker (`tests/minibroker.py`, no dependency, no network) and a fake
receiver (`tests/fake_receiver.py`) that implements the device side of the spec, and run the real CLI
against them. `tests/test_manifest.py` checks the encoder against `tests/vectors/ota_vectors.py` and
`tests/host/OtaVectors.h`. Nothing connects to a production broker.
