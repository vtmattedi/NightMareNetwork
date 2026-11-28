#pragma once
#include <NightMare/Features.h>

#if NM_ENABLE_TELEMETRY
#include <Core/Text.h>
#include <Core/PlatformClock.h>
#include <ArduinoJson.h>
#include <Core/Config.h>
#include <Core/DocumentPayload.h>
#include <NightMare/HardwareProfile.h>

constexpr int HeartbeatMinPeriodSeconds = 15;
constexpr int HeartbeatMaxPeriodSeconds = 24 * 60 * 60;

// The sections that can be asked for. Hardware configuration has its own retained
// document and HW command, so it is deliberately not an INFO section.
enum class InfoType : uint8_t
{
    INVALID,
    INFO,
    IDENTITY,
    HARDWARE,
    BUILD,
    BOOT,
    SYSTEM,
    NETWORK,
    HEARTBEAT,
};

/// @brief Maps a section name to its type, ignoring case: INFO, IDENTITY,
/// HARDWARE, BUILD, BOOT, SYSTEM, NETWORK, HEARTBEAT. Empty means INFO;
/// anything else is INVALID.
InfoType getInfoType(const std::string &type);

struct TelemetryResult
{
    bool valid = false;
    std::string data;
};

// Device-wide information, split by how often it changes. Four retained documents
// and one transient heartbeat stream:
//   <device>/info               identity, hardware, build, boot: fixed per boot
//   <device>/hardware/msgpack   canonical retained hardware configuration
//   <device>/hardware/json      optional readable sibling
//   <device>/telemetry/system   runtime health, every NM_TELEMETRY_INTERVAL_MS
//   <device>/telemetry/network  network bookkeeping, every NM_NETWORK_TELEMETRY_INTERVAL_MS
//   <device>/telemetry/heartbeat non-retained, controlled by heartbeat Configs
// Static INFO and hardware documents are requested on every new connection
// and published cooperatively. Sensors, actuators and application state belong
// to NetResources, which carry their own freshness; nothing here duplicates them.
class TelemetryService
{
public:
    /// @brief Installs the periodic system, network, and enabled heartbeat publications as
    /// Scheduler callbacks. All or nothing, so it can simply be retried.
    bool start();

    /// @brief Any section, as JSON. valid is false for INVALID or on overflow.
    TelemetryResult getInfo(InfoType type = InfoType::INFO) const;
    TelemetryResult getInfo(const std::string &type) const;

    /// @brief Publishes INFO, SYSTEM, NETWORK, or HEARTBEAT. The heartbeat is
    /// non-retained; the other documents are retained. A subsection of INFO
    /// has no topic of its own, so it returns false.
    bool publishInfo(InfoType type = InfoType::INFO);
    bool publishInfo(const std::string &type);

    /// @brief Builds the validated hardware configuration JSON document.
    TelemetryResult getHardware() const;

    /// @brief Builds the canonical positional MessagePack hardware document.
    TelemetryResult getHardwareMessagePack() const;

    /// @brief Expands the current positional hardware encoding to its named
    /// logical JSON shape. Rejects unknown versions and malformed layouts.
    static bool decodeHardware(const std::string &encoded, JsonDocument &into);

    /// @brief Publishes the retained hardware configuration document.
    bool publishHardware();

    /// @brief /info, canonical hardware, system, network, and heartbeat when enabled.
    /// True only if every enabled publication went out.
    bool publishAll();

private:
    // Each section is written straight into its destination, so the aggregate
    // and the individual queries share one implementation and nothing is ever
    // serialized only to be parsed back.
    void appendIdentity(JsonObject dst) const;
    void appendHardware(JsonObject dst) const;
    void appendBuild(JsonObject dst) const;
    void appendBoot(JsonObject dst) const;
    void appendOta(JsonObject dst) const;
    void appendSystem(JsonObject dst) const;
    void appendNetwork(JsonObject dst) const;
    void buildNamedHardware(JsonDocument &doc) const;
    void buildPositionalHardware(JsonDocument &doc) const;

    bool started_ = false;
    uint32_t heartbeatCounter_ = 0;
};

extern TelemetryService Telemetry;
extern Config<bool> HeartbeatEnabled;
extern Config<int> HeartbeatPeriod;
#endif // NM_ENABLE_TELEMETRY
