#include <Ota/OtaProbation.h>
#if NM_OTA_BUILD
#include <string.h>

namespace NightMare
{
namespace Ota
{
const char *rollbackReasonName(RollbackReason reason)
{
    switch (reason)
    {
    case RollbackReason::CrashLoop: return "crash_loop";
    case RollbackReason::NoLink: return "no_link";
    case RollbackReason::SelfTest: return "self_test_failed";
    case RollbackReason::Manual: return "manual";
    case RollbackReason::BootFailed: return "boot_failed";
    case RollbackReason::None: break;
    }
    return "";
}

void setField(char *field, size_t size, const char *value)
{
    memset(field, 0, size);
    if (value != nullptr)
        strncpy(field, value, size - 1);
}

void resetRecord(BootRecord &record, const char *runningVersion)
{
    memset(&record, 0, sizeof(record));
    record.magic = BootRecordMagic;
    setField(record.running, sizeof(record.running), runningVersion);
}

bool onProbation(const BootRecord &record)
{
    return record.pending[0] != '\0';
}

BootOutcome onBoot(BootRecord &record, ResetClass reset, const char *runningSlot,
                   const char *runningVersion)
{
    BootOutcome out;
    if (record.magic != BootRecordMagic)
    {
        resetRecord(record, runningVersion);
        out.changed = true;
    }
    if (!onProbation(record))
    {
        // Something else installed the running image (USB, the bench ArduinoOTA): follow it.
        if (strncmp(record.running, runningVersion, sizeof(record.running) - 1) != 0)
        {
            setField(record.running, sizeof(record.running), runningVersion);
            out.changed = true;
        }
        return out;
    }

    // A pending image that is not the one that started: the bootloader fell back (or the
    // switch never happened). Either way the update did not take.
    if (strncmp(record.pendingSlot, runningSlot, sizeof(record.pendingSlot) - 1) != 0)
    {
        applyRollback(record, RollbackReason::BootFailed);
        setField(record.running, sizeof(record.running), runningVersion);
        out.changed = true;
        out.rolledBack = true;
        out.reason = RollbackReason::BootFailed;
        return out;
    }

    out.probation = true;
    if (reset == ResetClass::Crash)
    {
        if (record.attempts < 255)
            ++record.attempts;
        out.changed = true;
        if (record.attempts >= MaxCrashBoots)
        {
            out.rollbackNow = true;
            out.reason = RollbackReason::CrashLoop;
        }
    }
    return out;
}

void applyConfirm(BootRecord &record)
{
    setField(record.previous, sizeof(record.previous), record.running);
    setField(record.running, sizeof(record.running), record.pending);
    memset(record.pending, 0, sizeof(record.pending));
    memset(record.pendingSlot, 0, sizeof(record.pendingSlot));
    record.attempts = 0;
    record.lastResult = static_cast<uint8_t>(LastResult::Confirmed);
    record.lastReason = static_cast<uint8_t>(RollbackReason::None);
}

void applyRollback(BootRecord &record, RollbackReason reason)
{
    memset(record.pending, 0, sizeof(record.pending));
    memset(record.pendingSlot, 0, sizeof(record.pendingSlot));
    record.attempts = 0;
    record.lastResult = static_cast<uint8_t>(LastResult::RolledBack);
    record.lastReason = static_cast<uint8_t>(reason);
}

void Probation::begin(uint32_t nowMs)
{
    start_ = nowMs;
    linkSince_ = 0;
    downSince_ = 0;
    linkSeen_ = false;
    down_ = false;
    reason_ = RollbackReason::None;
}

Verdict Probation::tick(uint32_t nowMs, bool linkUp)
{
    if (!linkSeen_)
    {
        if (linkUp)
        {
            linkSeen_ = true;
            linkSince_ = nowMs;
        }
        else if (nowMs - start_ >= ReconnectWindowMs)
        {
            reason_ = RollbackReason::NoLink;
            return Verdict::Rollback;
        }
        return Verdict::None;
    }
    if (!linkUp)
    {
        if (!down_)
        {
            down_ = true;
            downSince_ = nowMs;
        }
        else if (nowMs - downSince_ >= ReconnectWindowMs)
        {
            reason_ = RollbackReason::NoLink;
            return Verdict::Rollback;
        }
        return Verdict::None;
    }
    down_ = false;
    if (nowMs - linkSince_ >= HealthyTimeMs)
        return Verdict::Healthy;
    return Verdict::None;
}
}
}
#endif
