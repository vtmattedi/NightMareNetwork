#include <NightMare/Features.h>
#if NM_ENABLE_TELEMETRY

#include "Telemetry.h"
#include "DeviceIdentity.h"
#include "FirmwareVersion.h"
#include "Scheduler.h"
#include <esp_heap_caps.h>
#include "DocumentPayload.h"
#include <Network/NmConnection.h>
#if NM_ENABLE_OTA_STREAM
#include <Ota/OtaService.h>
#endif
#include <Network/GatewayCandidate.h>
#include <Network/NmConnectionInternal.h>
#include <esp_system.h>
#include <esp_chip_info.h>
#include <esp_flash.h>
#include <esp_private/esp_clk.h>
#if NM_ENABLE_WIFI
#include <Network/WiFiIP/NmWifiService.h>
#endif
#if NM_ENABLE_WIFI_RADIO
#include <Network/WiFiRadio/NmWifiRadioService.h>
#endif
#if NM_NETWORK_TCP
#include <Network/Tcp/NmTcpConnection.h>
#endif
#if NM_NETWORK_ESPNOW
#include <Network/EspNow/NmEspNowConnection.h>
#include <Network/EspNow/EspNowClient.h>
#endif
#if NM_ENABLE_MQTT
#include <Network/MQTT/NmMqttConnection.h>
#endif

namespace
{
    const char *chipModel(esp_chip_model_t model)
    {
        switch (model)
        {
        case CHIP_ESP32: return "ESP32";
        case CHIP_ESP32S2: return "ESP32-S2";
        case CHIP_ESP32S3: return "ESP32-S3";
        case CHIP_ESP32C3: return "ESP32-C3";
        case CHIP_ESP32C6: return "ESP32-C6";
        case CHIP_ESP32H2: return "ESP32-H2";
        default: return "ESP32-family";
        }
    }
    constexpr char SystemJob[] = "nm.telemetry.system";
    constexpr char NetworkJob[] = "nm.telemetry.network";
    constexpr char HeartbeatJob[] = "nm.telemetry.heartbeat";
    bool telemetrySchedulingStarted = false;

    bool validHeartbeatPeriod(int seconds)
    {
        return seconds >= HeartbeatMinPeriodSeconds &&
               seconds <= HeartbeatMaxPeriodSeconds;
    }

    void publishHeartbeat()
    {
        if (HeartbeatEnabled.value())
            Telemetry.publishInfo(InfoType::HEARTBEAT);
    }

    bool installHeartbeatJob(int seconds)
    {
        return validHeartbeatPeriod(seconds) &&
               gScheduler.everyMonotonic(HeartbeatJob, publishHeartbeat,
                                         static_cast<uint32_t>(seconds) * 1000UL) >= 0;
    }

    bool changeHeartbeatEnabled(Config<bool> &config, const bool &requested)
    {
        if (!telemetrySchedulingStarted || requested == config.value())
            return true;
        if (requested)
            return installHeartbeatJob(HeartbeatPeriod.value());
        return gScheduler.remove(HeartbeatJob);
    }

    bool changeHeartbeatPeriod(Config<int> &config, const int &requested)
    {
        if (!validHeartbeatPeriod(requested))
            return false;
        if (!telemetrySchedulingStarted || !HeartbeatEnabled.value() ||
            requested == config.value())
            return true;

        if (!gScheduler.remove(HeartbeatJob))
            return false;
        if (installHeartbeatJob(requested))
            return true;

        installHeartbeatJob(config.value());
        return false;
    }

    // The connection topic of each publishable document; null for query-only sections.
    const char *documentTopic(InfoType type)
    {
        switch (type)
        {
        case InfoType::INFO:
            return "info";
        case InfoType::SYSTEM:
            return "telemetry/system";
        case InfoType::HEARTBEAT:
            return "telemetry/heartbeat";
        case InfoType::NETWORK:
            return "telemetry/network";
        default:
            return nullptr;
        }
    }

}

TelemetryService Telemetry;
Config<bool> HeartbeatEnabled("heartbeat:enable", true);
Config<int> HeartbeatPeriod("heartbeat:period", HeartbeatMinPeriodSeconds);

namespace
{
struct HeartbeatConfigHandlerInstaller
{
    HeartbeatConfigHandlerInstaller()
    {
        HeartbeatEnabled.onWrite = changeHeartbeatEnabled;
        HeartbeatPeriod.onWrite = changeHeartbeatPeriod;
    }
};

HeartbeatConfigHandlerInstaller heartbeatConfigHandlerInstaller;
}

InfoType getInfoType(const std::string &type)
{
    if (type.length() == 0)
        return InfoType::INFO;
    struct Entry
    {
        const char *name;
        InfoType type;
    };
    static const Entry entries[] = {
        {"INFO", InfoType::INFO},
        {"IDENTITY", InfoType::IDENTITY},
        {"HARDWARE", InfoType::HARDWARE},
        {"BUILD", InfoType::BUILD},
        {"BOOT", InfoType::BOOT},
        {"SYSTEM", InfoType::SYSTEM},
        {"HEARTBEAT", InfoType::HEARTBEAT},
        {"NETWORK", InfoType::NETWORK},
    };
    for (const Entry &entry : entries)
        if (NightMare::Text::equalsIgnoreCase(type, entry.name))
            return entry.type;
    return InfoType::INVALID;
}

bool TelemetryService::start()
{
    if (started_)
        return true;
    if (gScheduler.everyMonotonic(SystemJob, []()
                                  { Telemetry.publishInfo(InfoType::SYSTEM); }, NM_TELEMETRY_INTERVAL_MS) < 0)
        return false;
    if (gScheduler.everyMonotonic(NetworkJob, []()
                                  { Telemetry.publishInfo(InfoType::NETWORK); }, NM_NETWORK_TELEMETRY_INTERVAL_MS) < 0)
    {
        // Leave nothing half-installed, or a retry would trip over its own label.
        gScheduler.remove(SystemJob);
        return false;
    }
    if (HeartbeatEnabled.value() && !installHeartbeatJob(HeartbeatPeriod.value()))
    {
        gScheduler.remove(NetworkJob);
        gScheduler.remove(SystemJob);
        return false;
    }
    telemetrySchedulingStarted = true;
    started_ = true;
    return true;
}

void TelemetryService::appendIdentity(JsonObject dst) const
{
    dst["name"] = gDeviceIdentity.getDisplayName();
    dst["address"] = gDeviceIdentity.getDeviceName();
    dst["label"] = gDeviceIdentity.getLabel();
    dst["hardware"] = gDeviceIdentity.getHardwareSignature();
    dst["id"] = gDeviceIdentity.getDeviceId();
    dst["timezone"] = gDeviceIdentity.getTimezone();
}

void TelemetryService::appendHardware(JsonObject dst) const
{
    // No key at all for an unnamed board: readers show "no info", not a placeholder.
    if (NM_BOARD_NAME[0] != '\0')
        dst["board"] = NM_BOARD_NAME;
    esp_chip_info_t chip{};
    esp_chip_info(&chip);
    uint32_t flashBytes = 0;
    esp_flash_get_size(nullptr, &flashBytes);
    dst["chip"] = chipModel(chip.model);
    dst["cores"] = chip.cores;
    dst["revision"] = chip.revision;
    dst["flash_bytes"] = flashBytes;
    dst["heap_bytes"] = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    dst["psram_bytes"] = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
}

void TelemetryService::appendBuild(JsonObject dst) const
{
    dst["firmware_version"] = NightMare::firmwareVersion();
    dst["date"] = __DATE__;
    dst["time"] = __TIME__;
    dst["compiler"] = __VERSION__;
    dst["esp_idf_version"] = esp_get_idf_version();
    JsonObject features = dst["features"].to<JsonObject>();
    features["settings"] = NM_ENABLE_SETTINGS != 0;
    features["network"] = NM_ENABLE_NETWORK != 0;
    features["wifi"] = NM_ENABLE_WIFI != 0;
    features["mqtt"] = NM_ENABLE_MQTT != 0;
    features["espnow"] = NM_NETWORK_ESPNOW != 0;
    features["tcp"] = NM_NETWORK_TCP != 0;
    features["console"] = NM_ENABLE_CONSOLE != 0;
    features["resources"] = NM_ENABLE_RESOURCES != 0;
    features["scheduler"] = NM_ENABLE_SCHEDULER != 0;
    features["jobs"] = NM_ENABLE_JOBS != 0;
    features["telemetry"] = NM_ENABLE_TELEMETRY != 0;
    features["time_sync"] = NM_ENABLE_TIME_SYNC != 0;
    features["ota"] = NM_ENABLE_OTA_ARDUINO != 0;
    features["ota_arduino"] = NM_ENABLE_OTA_ARDUINO != 0;
    features["ota_stream"] = NM_ENABLE_OTA_STREAM != 0;
    features["http"] = NM_ENABLE_HTTP != 0;
    features["websocket"] = NM_ENABLE_WEBSOCKET != 0;
    features["lvgl"] = NM_ENABLE_LVGL != 0;
    // The update paths this build has, by name; an empty list means the firmware cannot be updated over the air.
    // "arduino": ArduinoOTA push from the PC; "stream": signed images over NightMare Network (and serial).
    JsonArray otaPaths = dst["ota_paths"].to<JsonArray>();
#if NM_ENABLE_OTA_ARDUINO
    otaPaths.add("arduino");
#endif
#if NM_ENABLE_OTA_STREAM
    otaPaths.add("stream");
#endif
}

// Capability of the OTA stream service; see docs/architecture/ota.md.
void TelemetryService::appendOta(JsonObject dst) const
{
#if NM_ENABLE_OTA_STREAM
    NightMare::Ota::describe(dst);
#else
    dst["available"] = false;
#endif
}

// Only facts that never need refreshing during the boot. Uptime, time sync and
// the like change, so they belong to /telemetry/system, not here.
void TelemetryService::appendBoot(JsonObject dst) const
{
    dst["reset_reason"] = static_cast<int>(esp_reset_reason());
}

void TelemetryService::appendSystem(JsonObject dst) const
{
    dst["uptime_ms"] = NightMare::Platform::monotonicMillis();
    dst["cpu_mhz"] = esp_clk_cpu_freq() / 1000000;
    dst["free_heap_bytes"] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    dst["min_free_heap_bytes"] = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    dst["free_psram_bytes"] = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
}

// Last-known bookkeeping once the device is gone; /status owns presence.
void TelemetryService::appendNetwork(JsonObject dst) const
{
    JsonObject transport = dst["transport"].to<JsonObject>();
    transport["preferred"] = NightMare::ConnectionTypeName(NightMare::GetPreferredConnection());
    transport["active"] = NightMare::ConnectionTypeName(NightMare::GetActiveConnection());
    transport["state"] = NightMare::ConnectionStateName(NightMare::GetConnectionState());

    JsonObject radio = dst["wifi_radio"].to<JsonObject>();
#if NM_ENABLE_WIFI_RADIO
    radio["supported"] = NightMare::WiFiRadio_supported();
    radio["enabled"] = NightMare::WiFiRadio_enabled();
    radio["state"] = NightMare::ConnectivityStateName(NightMare::WiFiRadio_state());
#else
    radio["supported"] = false;
    radio["enabled"] = false;
    radio["state"] = "STOPPED";
#endif

    JsonObject wifiIp = dst["wifi_ip"].to<JsonObject>();
#if NM_ENABLE_WIFI
    const NightMare::WiFiInfo wifi = WiFi_info();
    const bool wifiConnected = wifi.state == NightMare::WiFiState::CONNECTED;
    wifiIp["supported"] = true;
    wifiIp["enabled"] = NightMare::WiFiIP_enabled();
    wifiIp["state"] = NightMare::ConnectivityStateName(NightMare::WiFiIP_state());
    if (wifiConnected)
    {
        wifiIp["ssid"] = wifi.ssid.c_str();
        wifiIp["ip"] = wifi.ip.c_str();
        wifiIp["rssi"] = wifi.rssi;
        wifiIp["channel"] = wifi.channel;
        wifiIp["tx_power_dbm"] = wifi.txPowerDbm;
    }
#else
    wifiIp["supported"] = false;
    wifiIp["enabled"] = false;
    wifiIp["state"] = "STOPPED";
#endif

#if NM_NETWORK_TCP
    JsonObject tcp = dst["tcp"].to<JsonObject>();
    tcp["enabled"] = NightMare::Tcp_enabled();
    tcp["state"] = NightMare::ConnectivityStateName(NightMare::Tcp_state());
    tcp["gateway_id"] = NightMare::Tcp_gatewayId();
    tcp["rtt_ms"] = NightMare::Tcp_rttMs();
#endif

    JsonObject espNow = dst["esp_now"].to<JsonObject>();
#if NM_NETWORK_ESPNOW
    espNow["supported"] = true;
    espNow["enabled"] = NightMare::EspNow_enabled();
    espNow["state"] = NightMare::ConnectivityStateName(NightMare::EspNow_state());
    espNow["gateway_connected"] = NightMare::EspNow_state() == NightMare::ConnectivityState::CONNECTED;
    // The gateway this device authenticated with, not just the announced
    // candidate. Empty without a session.
    espNow["gateway_id"] = NightMare::EspNow_state() == NightMare::ConnectivityState::CONNECTED
                               ? NightMare::EspNowClient::gatewayId()
                               : std::string();
    espNow["channel"] = WiFiRadio_channel();
    espNow["rtt_ms"] = NightMare::EspNowClient::rttMs();
    espNow["session_id"] = NightMare::EspNowClient::sessionId();
#else
    espNow["supported"] = false;
    espNow["enabled"] = false;
    espNow["state"] = "STOPPED";
#endif

    JsonObject mqtt = dst["mqtt"].to<JsonObject>();
#if NM_ENABLE_MQTT
    mqtt["supported"] = true;
    mqtt["enabled"] = NightMare::Mqtt_enabled();
    mqtt["state"] = NightMare::ConnectivityStateName(NightMare::Mqtt_state());
    mqtt["profile"] = NightMare::MqttProfileName(NightMare::Mqtt_profile());
#else
    mqtt["supported"] = false;
    mqtt["enabled"] = false;
    mqtt["state"] = "STOPPED";
    mqtt["profile"] = "MQTT";
#endif

    const NightMare::GatewayCandidateStatus candidate = NightMare::GatewayCandidateGet();
    JsonObject gateway = dst["gateway_candidate"].to<JsonObject>();
    gateway["known"] = candidate.known;
    gateway["id"] = candidate.id;
#if NM_ENABLE_MQTT
    gateway["probable"] = NightMare::GatewayCandidateIsProbable(NightMare::Mqtt_profile());
#else
    gateway["probable"] = false;
#endif
    gateway["esp_now_ready"] = candidate.espNowReady;
    gateway["remote_mqtt_ready"] = candidate.remoteMqttReady;
    gateway["local_mqtt_ready"] = candidate.localMqttReady;
    gateway["ssid"] = candidate.ssid;
    gateway["bssid"] = candidate.bssid;
    gateway["channel"] = candidate.channel;
}

TelemetryResult TelemetryService::getInfo(InfoType type) const
{
    TelemetryResult result;
    if (type == InfoType::INVALID)
        return result;

    // Sizes itself as it is filled; the old fixed capacity asked for
    // 2048 + connections * 256 bytes contiguous, which on a board describing
    // eighteen pins was a 6.6KB block demanded on every connection connect.
    JsonDocument doc;
    switch (type)
    {
    case InfoType::INFO:
        appendIdentity(doc["identity"].to<JsonObject>());
        appendHardware(doc["hardware"].to<JsonObject>());
        appendBuild(doc["build"].to<JsonObject>());
        if (NightMare::softwareId()[0] != '\0')
        {
            JsonObject software = doc["software"].to<JsonObject>();
            software["id"] = NightMare::softwareId();
            if (NightMare::softwareName()[0] != '\0')
                software["name"] = NightMare::softwareName();
            software["version"] = NightMare::firmwareVersion();
        }
        {
            // Always present, so a reader can tell "no types any more" from "not said".
            JsonArray types = doc["types"].to<JsonArray>();
            NightMare::forEachNodeType([&](const std::string &type) { types.add(type); });
        }
        appendBoot(doc["boot"].to<JsonObject>());
        appendOta(doc["ota"].to<JsonObject>());
        break;
    case InfoType::IDENTITY:
        appendIdentity(doc.to<JsonObject>());
        break;
    case InfoType::HARDWARE:
        appendHardware(doc.to<JsonObject>());
        break;
    case InfoType::BUILD:
        appendBuild(doc.to<JsonObject>());
        break;
    case InfoType::BOOT:
        appendBoot(doc.to<JsonObject>());
        break;
    case InfoType::SYSTEM:
        appendSystem(doc.to<JsonObject>());
        break;
    case InfoType::NETWORK:
        appendNetwork(doc.to<JsonObject>());
        break;
    case InfoType::HEARTBEAT:
        doc["uptime_ms"] = NightMare::Platform::monotonicMillis();
        doc["heartbeat"] = heartbeatCounter_ + 1;
        break;
    case InfoType::INVALID:
        return result;
    }
    // An ArduinoJson 7 document has no fixed capacity, but it can still lose a
    // value to a failed allocation, and a non-empty payload is no evidence that
    // it did not. A partial document must never be published, retained or not.
    const PayloadResult outcome = serializeWholeDocument(doc, DocumentFormat::JSON, result.data);
    result.valid = outcome == PayloadResult::Complete;
    if (!result.valid)
        LOG_WARNING("TEL", "Not publishing the info document: %s (8bit heap free=%u largest=%u)",
                    describePayloadResult(outcome),
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return result;
}

TelemetryResult TelemetryService::getInfo(const std::string &type) const
{
    return getInfo(getInfoType(type));
}

bool TelemetryService::publishInfo(InfoType type)
{
    if (type == InfoType::HEARTBEAT && !HeartbeatEnabled.value())
        return false;
    const char *topic = documentTopic(type);
    if (topic == nullptr)
        return false;
    const TelemetryResult info = getInfo(type);
    const bool published = info.valid &&
                           NightMare::PublishText(gDeviceIdentity.topic(topic), info.data, type != InfoType::HEARTBEAT);
    if (published && type == InfoType::HEARTBEAT)
        ++heartbeatCounter_;
    return published;
}

bool TelemetryService::publishInfo(const std::string &type)
{
    return publishInfo(getInfoType(type));
}

bool TelemetryService::publishAll()
{
    // Each is attempted even if an earlier one fails.
    const bool info = publishInfo(InfoType::INFO);
    const bool system = publishInfo(InfoType::SYSTEM);
    const bool network = publishInfo(InfoType::NETWORK);
    const bool heartbeat = !HeartbeatEnabled.value() || publishInfo(InfoType::HEARTBEAT);
    return info && system && network && heartbeat;
}

#endif // NM_ENABLE_TELEMETRY
