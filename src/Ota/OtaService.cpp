#include <NightMare/Features.h>
#if NM_ENABLE_OTA_STREAM
#include "OtaService.h"
#include <Ota/OtaCodec.h>
#include <Ota/OtaEngine.h>
#include <Core/ConsoleOut.h>
#include <Core/DeviceIdentity.h>
#include <Core/FirmwareVersion.h>
#include <Core/Logs.h>
#include <Core/PlatformClock.h>
#include <Core/Time.h>
#include <Network/NmConnection.h>
#include <Util/TaskMemory.h>

#include <esp_app_format.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <string.h>

namespace NightMare
{
namespace Ota
{
namespace
{
#ifndef NM_OTA_TRUSTED_KEYS
#define NM_OTA_TRUSTED_KEYS
#endif

struct KeyText
{
    const char *id;
    const char *hex;
};
// NM_OTA_TRUSTED_KEYS is a list of {"keyId", "<64 hex digits of the Ed25519 public key>"},
// each entry followed by a comma. Empty by default: such a board refuses every image.
const KeyText TrustedKeyTable[] = {NM_OTA_TRUSTED_KEYS{nullptr, nullptr}};

// esp_chip_id_t of the image header for the chip this firmware is built for.
#if defined(CONFIG_IDF_TARGET_ESP32)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32;
#elif defined(CONFIG_IDF_TARGET_ESP32S2)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32S2;
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32S3;
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32C3;
#elif defined(CONFIG_IDF_TARGET_ESP32C2)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32C2;
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32C6;
#elif defined(CONFIG_IDF_TARGET_ESP32H2)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32H2;
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32P4;
#elif defined(CONFIG_IDF_TARGET_ESP32S31)
constexpr uint16_t ThisChipId = ESP_CHIP_ID_ESP32S31;
#else
#error "NM_ENABLE_OTA_STREAM: unknown chip target"
#endif

constexpr uint32_t ChunkDirect = 4096;  // a board with its own MQTT connection
constexpr uint32_t ChunkEspNow = 2048;  // about 10 ESP-NOW fragments through a gateway
// A serial chunk is one console line: 512 bytes are 684 base64 characters, 724 with the
// `OTA DATA` header, inside the MaxDataLine (768) the console accepts for this command.
constexpr uint32_t ChunkSerial = 512;
constexpr const char *NvsNamespace = "nm_ota";
constexpr const char *NvsKey = "boot";
// Signature checks and image hashing need more stack than a network task has to spare.
constexpr uint32_t WorkerStack = 6144;

SelfTestHandler selfTestHandler = nullptr;

struct Outgoing
{
    bool need;
    Transport transport;
    std::string json;
};

// ---------------------------------------------------------------------------------------

class EspPlatform : public Platform
{
public:
    // Outgoing documents are queued while the service lock is held and published after it is
    // released, so a publish can never wait on a network task that is waiting on this lock.
    std::vector<Outgoing> outbox;

    void probe()
    {
        // Finding the running slot looks up a flash mapping, which on ESP-IDF 5 a PSRAM stack may not do.
        NightMare::TaskMemory::onInternalStack([this] {
            running_ = esp_ota_get_running_partition();
            next_ = esp_ota_get_next_update_partition(nullptr);
        });
        available_ = running_ != nullptr && next_ != nullptr && next_ != running_ &&
                     next_->type == ESP_PARTITION_TYPE_APP;
    }
    bool available() const { return available_; }
    const char *runningLabel() const { return running_ != nullptr ? running_->label : ""; }
    uint32_t slotBytes() const { return available_ ? next_->size : 0; }

    uint32_t nowMs() override { return NightMare::Platform::monotonicMillis(); }
    int64_t epoch() override { return NightMare::Time::valid() ? static_cast<int64_t>(NightMare::Time::now()) : 0; }
    const char *chip() override { return CONFIG_IDF_TARGET; }
    uint16_t chipId() override { return ThisChipId; }
    const char *runningVersion() override { return NightMare::firmwareVersion(); }
    const char *runningSlot() override { return runningLabel(); }
    bool slotsAvailable() override { return available_; }
    uint32_t slotSize() override { return slotBytes(); }
    const char *newSlot() override { return available_ ? next_->label : ""; }

    bool flashOpen(uint32_t) override
    {
        if (!available_)
            return false;
        if (handle_ != 0)
            esp_ota_abort(handle_);
        handle_ = 0;
        // Sequential writes: erase as the image arrives instead of the whole slot up front, which
        // would block for seconds.
        bool ok = false;
        NightMare::TaskMemory::onInternalStack(
            [&] { ok = esp_ota_begin(next_, OTA_WITH_SEQUENTIAL_WRITES, &handle_) == ESP_OK; });
        return ok;
    }
    bool flashWrite(const uint8_t *data, size_t length) override
    {
        return handle_ != 0 && esp_ota_write(handle_, data, length) == ESP_OK;
    }
    bool flashFinish() override
    {
        const esp_ota_handle_t h = handle_;
        handle_ = 0;
        bool ok = false;
        if (h != 0)
            NightMare::TaskMemory::onInternalStack([&] { ok = esp_ota_end(h) == ESP_OK; });
        return ok;
    }
    void flashAbort() override
    {
        if (handle_ != 0)
            esp_ota_abort(handle_);
        handle_ = 0;
    }
    bool flashRead(uint32_t offset, uint8_t *out, size_t length) override
    {
        return available_ && esp_partition_read(next_, offset, out, length) == ESP_OK;
    }
    bool activateNew() override { return available_ && bootFrom(next_); }
    bool activateSlot(const char *label) override
    {
        if (label == nullptr || label[0] == '\0')
            return false;
        const esp_partition_t *p =
            esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, label);
        return p != nullptr && bootFrom(p);
    }
    void markValid() override
    {
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
        NightMare::TaskMemory::onInternalStack([] { esp_ota_mark_app_valid_cancel_rollback(); });
#endif
    }

    uint8_t currentPath(Transport transport) override
    {
        const uint8_t active = static_cast<uint8_t>(NightMare::GetActiveConnection());
        if (transport == Transport::Mqtt)
            return active;
        // Started over serial: the board's own network path, when it has one up right now, must
        // come back like for any update; with none, probation is healthy uptime only.
        const bool networked =
            NightMare::GetConnectionState() == NightMare::ConnectionState::CONNECTED;
        return static_cast<uint8_t>((networked ? active : PathNone) | PathSerialFlag);
    }
    bool linkUp(uint8_t storedPath) override
    {
        const uint8_t path = storedPath & PathMask;
        if (path == PathNone)
            return true;
        if (path == static_cast<uint8_t>(NightMare::ConnectionType::AUTO))
            return NightMare::GetConnectionState() == NightMare::ConnectionState::CONNECTED;
        return NightMare::ConnectionUp(static_cast<NightMare::ConnectionType>(path));
    }
    uint32_t chunkSize(Transport transport) override
    {
        if (transport == Transport::Serial)
            return ChunkSerial;
        return NightMare::GetActiveConnection() == NightMare::ConnectionType::ESP_NOW ? ChunkEspNow
                                                                                       : ChunkDirect;
    }
    void publishNeed(Transport transport, const std::string &json) override
    {
        outbox.push_back({true, transport, json});
    }
    void publishState(Transport transport, const std::string &json) override
    {
        // Only the newest state per transport matters.
        for (size_t i = 0; i < outbox.size(); ++i)
            if (!outbox[i].need && outbox[i].transport == transport)
            {
                outbox.erase(outbox.begin() + i);
                break;
            }
        outbox.push_back({false, transport, json});
    }

    bool loadRecord(BootRecord &record) override
    {
        nvs_handle_t h;
        if (nvs_open(NvsNamespace, NVS_READONLY, &h) != ESP_OK)
            return false;
        size_t size = sizeof(record);
        const bool ok = nvs_get_blob(h, NvsKey, &record, &size) == ESP_OK && size == sizeof(record);
        nvs_close(h);
        return ok;
    }
    bool saveRecord(const BootRecord &record) override
    {
        nvs_handle_t h;
        if (nvs_open(NvsNamespace, NVS_READWRITE, &h) != ESP_OK)
            return false;
        const bool ok = nvs_set_blob(h, NvsKey, &record, sizeof(record)) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
        return ok;
    }
    bool selfTest() override { return selfTestHandler == nullptr || selfTestHandler(); }
    void reboot() override { esp_restart(); }

private:
    // These esp_ota calls map flash, which a PSRAM stack may not do (TaskMemory.h).
    static bool bootFrom(const esp_partition_t *partition)
    {
        bool ok = false;
        NightMare::TaskMemory::onInternalStack([&] { ok = esp_ota_set_boot_partition(partition) == ESP_OK; });
        return ok;
    }

    const esp_partition_t *running_ = nullptr;
    const esp_partition_t *next_ = nullptr;
    bool available_ = false;
    esp_ota_handle_t handle_ = 0;
};

// ---------------------------------------------------------------------------------------

EspPlatform platform;
Engine *engine = nullptr;
SemaphoreHandle_t lockHandle = nullptr;
bool begun = false;

ResetClass classifyReset()
{
    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON:
        return ResetClass::PowerOn;
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        return ResetClass::Crash;
    default:
        return ResetClass::Other;
    }
}

void flush()
{
    std::vector<Outgoing> out;
    xSemaphoreTakeRecursive(lockHandle, portMAX_DELAY);
    out.swap(platform.outbox);
    xSemaphoreGiveRecursive(lockHandle);
    for (const Outgoing &o : out)
    {
        if (o.transport == Transport::Serial)
        {
#if NM_CONSOLE_SERIAL
            // One string, one locked write: the line cannot be split by a log line.
            const std::string line = machineLine(o.need ? "need" : "state", o.json);
            NightMare::ConsoleOut::writeRaw(line.data(), line.size());
#endif
        }
        else if (o.need)
            NightMare::PublishText(gDeviceIdentity.topic("ota/need"), o.json, false);
        else
            NightMare::PublishText(gDeviceIdentity.topic("ota/state"), o.json, true);
    }
}

// Runs `fn` on a short-lived task with WorkerStack bytes of stack and waits for it.
struct Job
{
    void (*fn)(void *);
    void *arg;
    SemaphoreHandle_t done;
};

void jobTrampoline(void *p)
{
    Job *job = static_cast<Job *>(p);
    job->fn(job->arg);
    xSemaphoreGive(job->done);
    vTaskDelete(nullptr);
}

void onWorker(void (*fn)(void *), void *arg)
{
    Job job{fn, arg, xSemaphoreCreateBinary()};
    if (job.done == nullptr || xTaskCreate(jobTrampoline, "nm_ota", WorkerStack, &job, tskIDLE_PRIORITY + 1,
                                           nullptr) != pdPASS)
    {
        if (job.done != nullptr)
            vSemaphoreDelete(job.done);
        fn(arg); // out of memory for a task: run in place rather than not at all
        return;
    }
    xSemaphoreTake(job.done, portMAX_DELAY);
    vSemaphoreDelete(job.done);
}

struct StartCall
{
    const NightMareMessage *message;
    Transport transport;
    Reply reply;
};

void startOnWorker(void *p)
{
    StartCall *call = static_cast<StartCall *>(p);
    // args[0] is the subcommand (parseNightMareMessage2 keeps it there), so the operands start at 1.
    const std::string *a = call->message->args;
    call->reply = engine->start(a[1], a[2], a[3], a[4], call->transport);
}

void tickOnWorker(void *)
{
    engine->tick();
}
}

void OnSelfTest(SelfTestHandler handler)
{
    selfTestHandler = handler;
}

void begin()
{
    if (begun)
        return;
    begun = true;
    lockHandle = xSemaphoreCreateRecursiveMutex();
    nvs_flash_init(); // already initialised by the settings store; returns ESP_OK then
    platform.probe();
    std::vector<TrustedKey> keys;
    for (const KeyText *k = TrustedKeyTable; k->id != nullptr; ++k)
    {
        TrustedKey key;
        if (makeTrustedKey(k->id, k->hex, key))
            keys.push_back(key);
        else
            LOG_ERROR("OTA", "Trusted key \"%s\" is not valid and is ignored", k->id);
    }
    if (keys.empty())
        LOG_WARNING("OTA", "No trusted keys (NM_OTA_TRUSTED_KEYS): every image will be refused");
    engine = new Engine(platform, keys);
    engine->boot(classifyReset());
#if NM_ENABLE_OTA_ARDUINO
    LOG_WARNING("OTA", "ArduinoOTA is also on: it writes an image without the signature check, so it bypasses the trust rules above. Bench and recovery only.");
#endif
    LOG("OTA", "%s, running %s from %s", platform.available() ? "two slots" : "no second slot",
        NightMare::firmwareVersion(), platform.runningLabel());
    flush();
}

void tick()
{
    if (!begun || engine == nullptr)
        return;
    xSemaphoreTakeRecursive(lockHandle, portMAX_DELAY);
    if (engine->state() == State::Verifying)
        onWorker(tickOnWorker, nullptr);
    else
        engine->tick();
    xSemaphoreGiveRecursive(lockHandle);
    flush();
}

void onConnected()
{
    if (!begun || engine == nullptr)
        return;
    xSemaphoreTakeRecursive(lockHandle, portMAX_DELAY);
    engine->onConnected();
    xSemaphoreGiveRecursive(lockHandle);
    flush();
}

void onData(const uint8_t *payload, size_t length)
{
    if (!begun || engine == nullptr)
        return;
    xSemaphoreTakeRecursive(lockHandle, portMAX_DELAY);
    engine->onData(payload, length);
    xSemaphoreGiveRecursive(lockHandle);
    flush();
}

NightMareResults executeData(const std::string &line, NightmareContext context)
{
    NightMareResults result;
    result.context = context;
    result.result = true;
    DataLine parsed;
    const LineResult parse = parseDataLine(line, parsed);
    if (parse != LineResult::Ok)
    {
        // Only the line itself is judged here; the sender learns the rest from `@ota need`.
        result.result = false;
        result.response = std::string("error ") + lineResultName(parse);
        return result;
    }
    if (begun && engine != nullptr)
    {
        xSemaphoreTakeRecursive(lockHandle, portMAX_DELAY);
        engine->onChunk(parsed.sid, parsed.offset, parsed.bytes.data(), parsed.bytes.size());
        xSemaphoreGiveRecursive(lockHandle);
        flush();
    }
    // A good chunk gets no reply: one line per chunk would double the traffic on a slow port.
    result.context.msgSource = NM_CMD_ANS_DO_NOT_RESPOND;
    return result;
}

NightMareResults executeCommand(const NightMareMessage &message, NightmareContext context)
{
    NightMareResults result;
    result.context = context;
    Reply reply{false, "error unavailable"};
    if (begun && engine != nullptr)
    {
        xSemaphoreTakeRecursive(lockHandle, portMAX_DELAY);
        const std::string &sub = message.subcommand;
        if (sub == "START")
        {
            // The session answers on the transport its START arrived on.
            const Transport transport =
                context.msgSource == NM_CMD_SRC_SERIAL ? Transport::Serial : Transport::Mqtt;
            StartCall call{&message, transport, {false, ""}};
            onWorker(startOnWorker, &call);
            reply = call.reply;
        }
        else if (sub == "COMMIT")
            reply = engine->commit(message.args[1], message.args[2], message.args[3]);
        else if (sub == "CANCEL")
            reply = engine->cancel(message.args[1]);
        else if (sub == "STATUS")
            reply = engine->status();
        else if (sub == "CONFIRM")
            reply = engine->confirm();
        else if (sub == "ROLLBACK")
            reply = engine->rollback();
        else
            reply = {false, "Usage: OTA START <sid> <sender> <manifest-b64> [downgrade,dirty] | "
                            "COMMIT <sid> [now|at <epoch>] | CANCEL <sid> | STATUS | CONFIRM | ROLLBACK | "
                            "DATA <sid> <offset> <crc32-hex> <base64>"};
        xSemaphoreGiveRecursive(lockHandle);
        flush();
    }
    result.result = reply.ok;
    result.response = reply.text;
    return result;
}

void describe(JsonObject dst)
{
    dst["available"] = begun && platform.available();
    dst["slotSize"] = begun ? platform.slotBytes() : 0;
    dst["running"] = begun ? platform.runningLabel() : "";
    dst["chip"] = CONFIG_IDF_TARGET;
}
}
}
#endif // NM_ENABLE_OTA_STREAM
