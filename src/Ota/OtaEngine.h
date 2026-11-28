#pragma once
#include <Ota/OtaConfig.h>
#if NM_OTA_BUILD
#include <Ota/OtaManifest.h>
#include <Ota/OtaProbation.h>
#include <Ota/OtaSha256.h>
#include <Ota/OtaWindow.h>
#include <string>
#include <vector>

// The OTA receiver state machine. Everything it touches outside itself -- flash, NVS, the
// clock, the network, reboot -- goes through Platform, so the host tests run it against fakes.
// States, errors and replies: docs/architecture/ota.md.
namespace NightMare
{
namespace Ota
{
enum class State : uint8_t
{
    Idle,
    Receiving,
    Paused,
    Received,
    Verifying,
    Rebooting,
    Probation,
    Confirmed,
    RolledBack
};
const char *stateName(State state);

enum class Error : uint8_t
{
    None,
    Busy,
    Unavailable,
    UnsupportedTarget,
    WrongChip,
    WrongBoard,
    OlderVersion,
    DirtyImage,
    TooBig,
    BadManifest,
    BadSignature,
    UnknownKey,
    SessionMismatch,
    HashMismatch,
    FlashError,
    Stalled,
    Cancelled,
    SelfTestFailed,
    // Not in the original design list: a command in the wrong state, or malformed.
    NotReady,
    BadArgs,
    NoClock
};
const char *errorName(Error error);

constexpr uint32_t DefaultWindowChunks = 8;
constexpr uint32_t StallMs = 2UL * 60UL * 1000UL;        // no progress: paused
constexpr uint32_t ResumeMs = 10UL * 60UL * 1000UL;      // paused this long: session dropped
constexpr uint32_t NeedRetryMs = 4000UL;                 // quiet receiver asks again
constexpr uint32_t StatePublishMs = 2000UL;              // progress updates of ota/state
constexpr uint32_t RebootDelayMs = 1500UL;               // let the state document out first
constexpr uint32_t MaxSenderLength = 40;

// Where a session came from, and so where its `need` and `state` documents go. A session started
// over the network keeps using ota/need and ota/state; one started on the serial console writes
// `@ota need` / `@ota state` lines to that console. See "Serial transport" in the design.
enum class Transport : uint8_t
{
    Mqtt,
    Serial
};
const char *transportName(Transport transport);

// The path byte kept in the boot record: the low 7 bits are the ConnectionType the board has to
// have back during probation (PathNone: no network path was up, so none is required), and the
// top bit says the update was started over serial.
constexpr uint8_t PathSerialFlag = 0x80;
constexpr uint8_t PathNone = 0x7F;
constexpr uint8_t PathMask = 0x7F;

// What the engine needs from the device. All methods are called from the OTA service's context.
class Platform
{
public:
    virtual ~Platform() {}
    virtual uint32_t nowMs() = 0;
    // Unix seconds, or 0 while the clock is not set.
    virtual int64_t epoch() = 0;

    virtual const char *chip() = 0;    // "esp32", "esp32s3", ...
    virtual const char *board() = 0;   // the hardware profile's assembly model
    virtual uint16_t chipId() = 0;     // esp_chip_id_t as written in an image header
    virtual const char *runningVersion() = 0;
    virtual const char *runningSlot() = 0;

    virtual bool slotsAvailable() = 0; // two application slots
    virtual uint32_t slotSize() = 0;   // the inactive slot
    virtual const char *newSlot() = 0; // label of the slot being written
    virtual bool flashOpen(uint32_t size) = 0;
    virtual bool flashWrite(const uint8_t *data, size_t length) = 0; // strictly sequential
    virtual bool flashFinish() = 0;    // closes the write and validates the image structure
    virtual void flashAbort() = 0;
    virtual bool flashRead(uint32_t offset, uint8_t *out, size_t length) = 0; // the new slot
    virtual bool activateNew() = 0;                  // boot the new slot next time
    virtual bool activateSlot(const char *label) = 0; // boot this slot next time (rollback)
    virtual void markValid() = 0;                    // end of probation, for bootloader rollback

    // Path byte (see PathSerialFlag) for a session started on `transport`.
    virtual uint8_t currentPath(Transport transport) = 0;
    virtual bool linkUp(uint8_t path) = 0;           // path as returned by currentPath()
    virtual uint32_t chunkSize(Transport transport) = 0;
    virtual void publishNeed(Transport transport, const std::string &json) = 0;
    virtual void publishState(Transport transport, const std::string &json) = 0;

    virtual bool loadRecord(BootRecord &record) = 0;
    virtual bool saveRecord(const BootRecord &record) = 0;
    virtual bool selfTest() = 0;                     // application veto: false rolls back
    virtual void reboot() = 0;
};

struct Reply
{
    bool ok;
    std::string text;
};

class Engine
{
public:
    Engine(Platform &platform, std::vector<TrustedKey> keys);

    // Once per boot, first thing. `reset` is the classified reset reason.
    void boot(ResetClass reset);

    Reply start(const std::string &sid, const std::string &sender, const std::string &manifestB64,
                const std::string &flags, Transport transport = Transport::Mqtt);
    Reply commit(const std::string &sid, const std::string &when, const std::string &epoch);
    Reply cancel(const std::string &sid);
    Reply status();
    Reply confirm();
    Reply rollback();

    // One ota/data payload.
    void onData(const uint8_t *payload, size_t length);
    // One chunk that was already decoded and CRC-checked (the serial `OTA DATA` line).
    void onChunk(uint32_t sid, uint32_t offset, const uint8_t *data, size_t length);
    void tick();
    // The transport (re)connected: put the retained state back and ask again if receiving.
    void onConnected();

    State state() const { return state_; }
    Transport transport() const { return transport_; }
    Error error() const { return error_; }
    uint32_t written() const { return window_.written(); }
    std::string stateJson() const;

private:
    Reply fail(Error error);
    Reply ready();
    void closeSession(Error error);
    void setState(State state, bool publishNow = true);
    void publish(bool force);
    void sendNeed(const std::vector<Range> &ranges);
    void beginVerify();
    void stepVerify();
    void failVerify(Error error);
    void activate();
    void doRollback(RollbackReason reason);
    bool doRollbackChecked(RollbackReason reason);
    void doConfirm();
    bool busy() const;

    Platform &platform_;
    std::vector<TrustedKey> keys_;
    State state_ = State::Idle;
    Error error_ = Error::None;
    BootRecord record_;
    Probation probation_;
    bool rollbackFailed_ = false;

    // Session
    uint32_t sid_ = 0;
    std::string sender_;
    std::string manifestB64_;
    Manifest manifest_;
    std::vector<uint8_t> manifestBody_;
    bool allowDowngrade_ = false, allowDirty_ = false;
    uint8_t path_ = 0;
    Transport transport_ = Transport::Mqtt;
    Window window_;
    bool flashOpen_ = false;
    uint32_t lastProgressMs_ = 0, pausedAtMs_ = 0, lastNeedMs_ = 0, lastStateMs_ = 0;
    int64_t commitAt_ = 0;

    // Verify
    int phase_ = 0;
    uint32_t hashed_ = 0;
    Sha256 sha_;
    uint32_t rebootAtMs_ = 0;
    bool rebootArmed_ = false;
    bool stateDirty_ = false;
};
}
}
#endif
