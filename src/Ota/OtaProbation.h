#pragma once
#include <Ota/OtaConfig.h>
#if NM_OTA_BUILD

// Probation after an update: the decisions only, with no flash, NVS or clock behind them, so
// they run on the host. Rules: docs/architecture/ota.md, section "Probation".
namespace NightMare
{
namespace Ota
{
// Fixed in the library, not configurable.
constexpr uint32_t ReconnectWindowMs = 5UL * 60UL * 1000UL;
constexpr uint32_t HealthyTimeMs = 30UL * 60UL * 1000UL;
constexpr uint8_t MaxCrashBoots = 3;

enum class ResetClass : uint8_t
{
    PowerOn, // power-on: restarts the timers, never counts
    Crash,   // panic, interrupt/task/other watchdog: counts
    Other    // software restart, deep sleep, brownout, external reset...: does not count
};

enum class LastResult : uint8_t
{
    None = 0,
    Confirmed = 1,
    RolledBack = 2
};

enum class RollbackReason : uint8_t
{
    None = 0,
    CrashLoop,  // three crash resets in probation
    NoLink,     // the path did not come back, or was lost for too long
    SelfTest,   // the application's self-test failed
    Manual,     // OTA ROLLBACK
    BootFailed  // the bootloader did not start the new image
};
const char *rollbackReasonName(RollbackReason reason);

constexpr size_t VersionField = 48;
constexpr size_t SlotField = 16;

// Persisted in NVS as one blob. Plain data: no pointers, fixed size.
struct BootRecord
{
    uint32_t magic;
    char running[VersionField];  // the version that was last known to run
    char previous[VersionField]; // the version before the last confirmed update
    char pending[VersionField];  // the image on probation; empty when none
    char pendingSlot[SlotField]; // partition label of the pending image
    char previousSlot[SlotField];// partition label to roll back to
    uint8_t path;                // ConnectionType the image arrived on
    uint8_t attempts;            // crash resets seen during probation
    uint8_t lastResult;          // LastResult
    uint8_t lastReason;          // RollbackReason of the last rollback
};
constexpr uint32_t BootRecordMagic = 0x4E4D4F31; // "NMO1"

void resetRecord(BootRecord &record, const char *runningVersion);
bool onProbation(const BootRecord &record);
void setField(char *field, size_t size, const char *value);

struct BootOutcome
{
    bool probation = false;       // the running image is on probation
    bool rollbackNow = false;     // roll back before doing anything else
    RollbackReason reason = RollbackReason::None;
    bool changed = false;         // the record changed and must be saved
    bool rolledBack = false;      // the update did not take: the bootloader ran the old image
};

// Called once per boot, before the application runs on. `runningSlot` and `runningVersion`
// describe the image that actually started. It updates `record`.
BootOutcome onBoot(BootRecord &record, ResetClass reset, const char *runningSlot,
                   const char *runningVersion);

// Record changes for the three ways probation ends.
void applyConfirm(BootRecord &record);
void applyRollback(BootRecord &record, RollbackReason reason);

enum class Verdict : uint8_t
{
    None,     // keep waiting
    Healthy,  // link up long enough: ask the self-test, then confirm
    Rollback  // see reason()
};

// Timers of one boot in probation. The clock is the caller's (monotonic ms); restarting the
// device restarts all of it, which is the "power-on restarts the timer" rule.
class Probation
{
public:
    void begin(uint32_t nowMs);
    Verdict tick(uint32_t nowMs, bool linkUp);
    RollbackReason reason() const { return reason_; }

private:
    uint32_t start_ = 0;
    uint32_t linkSince_ = 0; // first moment the link was up
    uint32_t downSince_ = 0;
    bool linkSeen_ = false;
    bool down_ = false;
    RollbackReason reason_ = RollbackReason::None;
};
}
}
#endif
