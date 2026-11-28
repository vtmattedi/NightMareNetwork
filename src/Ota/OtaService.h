#pragma once
#include <NightMare/Features.h>
#if NM_ENABLE_OTA_STREAM
#include <ArduinoJson.h>
#include <Core/NightMareCommand.h>
#include <stddef.h>
#include <stdint.h>

// The OTA receiver as a platform service: firmware streamed over NightMare Network itself,
// verified, written to the inactive slot, then run on probation. Design and rules:
// docs/architecture/ota.md. The state machine is in Ota/OtaEngine; this file is the ESP-IDF
// side (esp_ota_*, NVS, topics, the OTA command) and works on both frameworks.
namespace NightMare
{
namespace Ota
{
// Application self-test, called once when probation has lasted long enough and the link is up.
// Return false to veto the image: it is rolled back. Without a handler the image is accepted.
using SelfTestHandler = bool (*)();
void OnSelfTest(SelfTestHandler handler);

// Reads the boot record and starts probation if an update is running. Safe to call more than
// once. startNightMareESP() calls it; call it yourself first thing in setup() when the
// application can crash before that point, so a bad image is still counted.
void begin();
void tick();

// Wiring used by the framework: the transport (re)connected; one ota/data payload.
void onConnected();
void onData(const uint8_t *payload, size_t length);

// One `OTA DATA <sid> <offset> <crc32-hex> <base64>` console line, the serial form of ota/data.
// A good chunk answers nothing (context.msgSource is NM_CMD_ANS_DO_NOT_RESPOND); a malformed
// line answers `error <code>`.
NightMareResults executeData(const std::string &line, NightmareContext context);

// The OTA command (START, COMMIT, CANCEL, STATUS, CONFIRM, ROLLBACK).
NightMareResults executeCommand(const NightMareMessage &message, NightmareContext context);

// The "ota" section of /info.
void describe(JsonObject dst);
}
}
#endif // NM_ENABLE_OTA_STREAM
