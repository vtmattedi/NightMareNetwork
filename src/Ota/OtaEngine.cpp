#include <Ota/OtaEngine.h>
#if NM_OTA_BUILD
#include <Ota/OtaCodec.h>
#include <stdlib.h>
#include <string.h>

namespace NightMare
{
namespace Ota
{
const char *transportName(Transport transport)
{
    return transport == Transport::Serial ? "serial" : "mqtt";
}

const char *stateName(State state)
{
    switch (state)
    {
    case State::Idle: return "idle";
    case State::Receiving: return "receiving";
    case State::Paused: return "paused";
    case State::Received: return "received";
    case State::Verifying: return "verifying";
    case State::Rebooting: return "rebooting";
    case State::Probation: return "probation";
    case State::Confirmed: return "confirmed";
    case State::RolledBack: return "rolled_back";
    }
    return "idle";
}

const char *errorName(Error error)
{
    switch (error)
    {
    case Error::None: return "none";
    case Error::Busy: return "busy";
    case Error::Unavailable: return "unavailable";
    case Error::UnsupportedTarget: return "unsupported_target";
    case Error::WrongChip: return "wrong_chip";
    case Error::OlderVersion: return "older_version";
    case Error::DirtyImage: return "dirty_image";
    case Error::TooBig: return "too_big";
    case Error::BadManifest: return "bad_manifest";
    case Error::BadSignature: return "bad_signature";
    case Error::UnknownKey: return "unknown_key";
    case Error::SessionMismatch: return "session_mismatch";
    case Error::HashMismatch: return "hash_mismatch";
    case Error::FlashError: return "flash_error";
    case Error::Stalled: return "stalled";
    case Error::Cancelled: return "cancelled";
    case Error::SelfTestFailed: return "self_test_failed";
    case Error::NotReady: return "not_ready";
    case Error::BadArgs: return "bad_args";
    case Error::NoClock: return "no_clock";
    }
    return "none";
}

namespace
{
bool parseU32(const std::string &text, uint32_t &out)
{
    if (text.empty() || text.size() > 10)
        return false;
    uint64_t v = 0;
    for (char c : text)
    {
        if (c < '0' || c > '9')
            return false;
        v = v * 10 + static_cast<uint32_t>(c - '0');
    }
    if (v > 0xFFFFFFFFull)
        return false;
    out = static_cast<uint32_t>(v);
    return true;
}

bool parseI64(const std::string &text, int64_t &out)
{
    if (text.empty() || text.size() > 18)
        return false;
    int64_t v = 0;
    for (char c : text)
    {
        if (c < '0' || c > '9')
            return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

bool validSender(const std::string &s)
{
    if (s.empty() || s.size() > MaxSenderLength)
        return false;
    for (char c : s)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '@' || c == ':' || c == '.' || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

bool parseFlags(const std::string &text, bool &downgrade, bool &dirty)
{
    downgrade = dirty = false;
    if (text.empty() || text == "-")
        return true;
    size_t at = 0;
    while (at <= text.size())
    {
        size_t comma = text.find(',', at);
        if (comma == std::string::npos)
            comma = text.size();
        const std::string token = text.substr(at, comma - at);
        if (token == "downgrade")
            downgrade = true;
        else if (token == "dirty")
            dirty = true;
        else
            return false;
        at = comma + 1;
    }
    return true;
}

void jsonString(std::string &out, const std::string &s)
{
    out += '"';
    for (char c : s)
    {
        if (c == '"' || c == '\\')
            out += '\\';
        if (static_cast<uint8_t>(c) < 0x20)
            continue;
        out += c;
    }
    out += '"';
}

void jsonField(std::string &out, const char *name, const std::string &value, bool nullIfEmpty)
{
    out += '"';
    out += name;
    out += "\":";
    if (nullIfEmpty && value.empty())
        out += "null";
    else
        jsonString(out, value);
}

const char *lastResultName(uint8_t result)
{
    switch (static_cast<LastResult>(result))
    {
    case LastResult::Confirmed: return "confirmed";
    case LastResult::RolledBack: return "rolled_back";
    case LastResult::None: break;
    }
    return "none";
}
}

Engine::Engine(Platform &platform, std::vector<TrustedKey> keys)
    : platform_(platform), keys_(std::move(keys))
{
    resetRecord(record_, platform_.runningVersion());
}

bool Engine::busy() const
{
    switch (state_)
    {
    case State::Receiving:
    case State::Paused:
    case State::Received:
    case State::Verifying:
    case State::Rebooting:
    case State::Probation:
        return true;
    default:
        return false;
    }
}

Reply Engine::fail(Error error)
{
    return {false, std::string("error ") + errorName(error)};
}

void Engine::setState(State state, bool publishNow)
{
    state_ = state;
    stateDirty_ = true;
    if (publishNow)
        publish(true);
}

void Engine::publish(bool force)
{
    const uint32_t now = platform_.nowMs();
    if (!stateDirty_ && !force)
        return;
    if (!force && now - lastStateMs_ < StatePublishMs)
        return;
    platform_.publishState(transport_, stateJson());
    lastStateMs_ = now;
    stateDirty_ = false;
}

std::string Engine::stateJson() const
{
    std::string j = "{\"state\":\"";
    j += stateName(state_);
    j += "\",\"sid\":";
    j += sid_ != 0 ? std::to_string(sid_) : "null";
    j += ",\"received\":";
    j += sid_ != 0 ? std::to_string(window_.written()) : "null";
    j += ",\"size\":";
    j += sid_ != 0 ? std::to_string(manifest_.size) : "null";
    j += ',';
    jsonField(j, "version", sid_ != 0 ? manifest_.version : std::string(), true);
    j += ',';
    jsonField(j, "sender", sid_ != 0 ? sender_ : std::string(), true);
    if (state_ == State::Receiving || state_ == State::Paused)
    {
        j += ",\"chunk\":" + std::to_string(window_.chunk());
        j += ",\"window\":" + std::to_string(window_.window());
    }
    if (commitAt_ != 0)
        j += ",\"commitAt\":" + std::to_string(commitAt_);
    j += ",\"error\":";
    if (error_ == Error::None)
        j += "null";
    else
        jsonString(j, errorName(error_));
    j += ",\"boot\":{";
    jsonField(j, "running", record_.running, true);
    j += ',';
    jsonField(j, "previous", record_.previous, true);
    j += ',';
    jsonField(j, "pending", record_.pending, true);
    j += ",\"lastResult\":\"";
    j += lastResultName(record_.lastResult);
    j += '"';
    if (record_.lastResult == static_cast<uint8_t>(LastResult::RolledBack) &&
        record_.lastReason != 0)
    {
        j += ",\"reason\":\"";
        j += rollbackReasonName(static_cast<RollbackReason>(record_.lastReason));
        j += '"';
    }
    j += "}}";
    return j;
}

void Engine::boot(ResetClass reset)
{
    if (!platform_.loadRecord(record_))
        resetRecord(record_, platform_.runningVersion());
    const BootOutcome outcome =
        onBoot(record_, reset, platform_.runningSlot(), platform_.runningVersion());
    if (outcome.changed)
        platform_.saveRecord(record_);
    // An update that was started over serial reports its probation (or rollback) over serial too.
    transport_ = (outcome.probation || outcome.rollbackNow || outcome.rolledBack) &&
                         (record_.path & PathSerialFlag) != 0
                     ? Transport::Serial
                     : Transport::Mqtt;
    if (outcome.rolledBack)
    {
        // The new image never ran; say so, once, in the state document.
        error_ = Error::None;
        state_ = State::RolledBack;
    }
    else if (outcome.rollbackNow)
    {
        state_ = State::Probation; // doRollback moves it on
        probation_.begin(platform_.nowMs());
        doRollback(outcome.reason);
    }
    else if (outcome.probation)
    {
        state_ = State::Probation;
        probation_.begin(platform_.nowMs());
    }
    stateDirty_ = true;
}

void Engine::onConnected()
{
    // The retained document on the broker has to stay true even when the session itself talks
    // over serial; a network session publishes it as always.
    if (transport_ == Transport::Serial)
        platform_.publishState(Transport::Mqtt, stateJson());
    else
        publish(true);
    if (state_ == State::Receiving)
        lastNeedMs_ = platform_.nowMs() - NeedRetryMs; // ask again on the next tick
}

Reply Engine::start(const std::string &sidText, const std::string &sender,
                    const std::string &manifestB64, const std::string &flags, Transport transport)
{
    if (!platform_.slotsAvailable())
        return fail(Error::Unavailable);
    uint32_t sid = 0;
    bool downgrade = false, dirty = false;
    if (!parseU32(sidText, sid) || sid == 0 || !validSender(sender) ||
        !parseFlags(flags, downgrade, dirty))
        return fail(Error::BadArgs);

    // The same session asking again (a restarted sender): carry on where it was.
    if ((state_ == State::Receiving || state_ == State::Paused) && sid == sid_ &&
        manifestB64 == manifestB64_)
    {
        // The chunk size was fixed for the transport that opened the session (512 on serial);
        // another transport would have to renegotiate it. Cancel and start again instead.
        if (transport != transport_)
            return fail(Error::Busy);
        sender_ = sender;
        if (state_ == State::Paused)
            setState(State::Receiving, false);
        lastProgressMs_ = platform_.nowMs();
        lastNeedMs_ = lastProgressMs_ - NeedRetryMs;
        stateDirty_ = true;
        return ready();
    }
    if (busy())
        return fail(Error::Busy);

    std::vector<uint8_t> raw;
    Manifest m;
    std::vector<uint8_t> body;
    if (!base64Decode(manifestB64, raw) || !parseManifest(raw.data(), raw.size(), m, &body))
        return fail(Error::BadManifest);
    if (m.target != TargetApp)
        return fail(Error::UnsupportedTarget);
    switch (verifyManifestSignature(m, body, keys_))
    {
    case SignatureResult::Ok: break;
    case SignatureResult::UnknownKey: return fail(Error::UnknownKey);
    case SignatureResult::BadSignature: return fail(Error::BadSignature);
    }
    // An image targets a chip model only (docs: "Chip check"). The manifest's board field is a
    // label from the sender and is never compared: any board with this chip may run the image.
    if (m.chip != platform_.chip())
        return fail(Error::WrongChip);
    if (m.size == 0 || m.size > platform_.slotSize())
        return fail(Error::TooBig);
    uint16_t rMajor = 0, rMinor = 0, rPatch = 0;
    uint32_t rCommits = 0;
    parseVersionOrder(platform_.runningVersion(), rMajor, rMinor, rPatch, rCommits); // else 0.0.0+0
    if (!downgrade &&
        compareOrder(m.major, m.minor, m.patch, m.commits, rMajor, rMinor, rPatch, rCommits) < 0)
        return fail(Error::OlderVersion);
    if (m.dirty && !dirty)
        return fail(Error::DirtyImage);

    if (!platform_.flashOpen(m.size))
        return fail(Error::FlashError);

    flashOpen_ = true;
    sid_ = sid;
    sender_ = sender;
    manifestB64_ = manifestB64;
    manifest_ = m;
    manifestBody_ = body;
    allowDowngrade_ = downgrade;
    allowDirty_ = dirty;
    transport_ = transport;
    path_ = platform_.currentPath(transport);
    error_ = Error::None;
    commitAt_ = 0;
    uint32_t chunk = platform_.chunkSize(transport);
    if (chunk < 256)
        chunk = 256;
    if (chunk > 32768)
        chunk = 32768;
    window_.begin(m.size, chunk, DefaultWindowChunks);
    lastProgressMs_ = platform_.nowMs();
    lastNeedMs_ = lastProgressMs_ - NeedRetryMs; // first need goes out on the next tick
    setState(State::Receiving);
    return ready();
}

Reply Engine::ready()
{
    return {true, "ready " + std::to_string(window_.chunk()) + " " + std::to_string(window_.window())};
}

void Engine::sendNeed(const std::vector<Range> &ranges)
{
    if (ranges.empty())
        return;
    std::string j = "{\"sid\":" + std::to_string(sid_) + ",\"ranges\":[";
    for (size_t i = 0; i < ranges.size(); ++i)
    {
        if (i != 0)
            j += ',';
        j += '[' + std::to_string(ranges[i].offset) + ',' + std::to_string(ranges[i].length) + ']';
    }
    j += "]}";
    platform_.publishNeed(transport_, j);
    lastNeedMs_ = platform_.nowMs();
}

void Engine::onData(const uint8_t *payload, size_t length)
{
    if (state_ != State::Receiving && state_ != State::Paused)
        return;
    DataFrame frame;
    if (parseDataFrame(payload, length, frame) != FrameResult::Ok)
        return;
    onChunk(frame.sid, frame.offset, frame.data, frame.length);
}

void Engine::onChunk(uint32_t sid, uint32_t offset, const uint8_t *data, size_t length)
{
    if (state_ != State::Receiving && state_ != State::Paused)
        return;
    if (sid != sid_ || data == nullptr)
        return;
    // Only the next chunk, exactly as long as it should be. A duplicate, an early one or a
    // chunk of another size is dropped; the receiver asks again when it stays quiet.
    if (!window_.accepts(offset, static_cast<uint32_t>(length)))
        return;
    if (!platform_.flashWrite(data, length))
    {
        closeSession(Error::FlashError);
        return;
    }
    std::vector<Range> more;
    window_.advance(static_cast<uint32_t>(length), more);
    lastProgressMs_ = platform_.nowMs();
    if (state_ == State::Paused)
        state_ = State::Receiving;
    stateDirty_ = true;
    if (window_.complete())
    {
        setState(State::Received);
        return;
    }
    sendNeed(more);
    publish(false);
}

void Engine::closeSession(Error error)
{
    if (flashOpen_)
    {
        platform_.flashAbort();
        flashOpen_ = false;
    }
    commitAt_ = 0;
    error_ = error;
    setState(State::Idle);
}

Reply Engine::commit(const std::string &sidText, const std::string &when, const std::string &epochText)
{
    uint32_t sid = 0;
    if (!parseU32(sidText, sid))
        return fail(Error::BadArgs);
    if (sid != sid_ || sid_ == 0)
        return fail(Error::SessionMismatch);
    if (state_ != State::Received)
        return fail(Error::NotReady);
    int64_t at = 0;
    if (!when.empty() && when != "now")
    {
        if (when != "at" || !parseI64(epochText, at) || at <= 0)
            return fail(Error::BadArgs);
        const int64_t now = platform_.epoch();
        if (now <= 0)
            return fail(Error::NoClock);
        if (at <= now)
            at = 0; // already past: now
    }
    if (at == 0)
    {
        beginVerify();
        return {true, "verifying"};
    }
    commitAt_ = at;
    stateDirty_ = true;
    publish(true);
    return {true, "scheduled " + std::to_string(at)};
}

Reply Engine::cancel(const std::string &sidText)
{
    uint32_t sid = 0;
    if (!parseU32(sidText, sid))
        return fail(Error::BadArgs);
    if (sid != sid_ || sid_ == 0)
        return fail(Error::SessionMismatch);
    if (state_ != State::Receiving && state_ != State::Paused && state_ != State::Received &&
        state_ != State::Verifying)
        return fail(Error::NotReady);
    closeSession(Error::Cancelled);
    return {true, "cancelled"};
}

Reply Engine::status()
{
    return {true, stateJson()};
}

Reply Engine::confirm()
{
    if (state_ != State::Probation)
        return fail(Error::NotReady);
    doConfirm();
    return {true, "confirmed"};
}

Reply Engine::rollback()
{
    if (state_ != State::Probation)
        return fail(Error::NotReady);
    if (!doRollbackChecked(RollbackReason::Manual))
        return fail(Error::FlashError);
    return {true, "rolling_back"};
}

void Engine::doConfirm()
{
    applyConfirm(record_);
    platform_.saveRecord(record_);
    platform_.markValid();
    error_ = Error::None;
    sid_ = 0;
    setState(State::Confirmed);
}

bool Engine::doRollbackChecked(RollbackReason reason)
{
    if (!platform_.activateSlot(record_.previousSlot))
    {
        rollbackFailed_ = true;
        error_ = Error::FlashError;
        setState(State::Probation);
        return false;
    }
    applyRollback(record_, reason);
    platform_.saveRecord(record_);
    error_ = Error::None;
    sid_ = 0;
    setState(State::RolledBack);
    rebootArmed_ = true;
    rebootAtMs_ = platform_.nowMs() + RebootDelayMs;
    return true;
}

void Engine::doRollback(RollbackReason reason)
{
    doRollbackChecked(reason);
}

void Engine::beginVerify()
{
    commitAt_ = 0;
    phase_ = 0;
    hashed_ = 0;
    sha_.reset();
    setState(State::Verifying);
}

void Engine::failVerify(Error error)
{
    closeSession(error);
}

void Engine::stepVerify()
{
    switch (phase_)
    {
    case 0: // close the write; the image structure is checked here
        flashOpen_ = false;
        if (!platform_.flashFinish())
        {
            platform_.flashAbort();
            failVerify(Error::FlashError);
            return;
        }
        phase_ = 1;
        return;
    case 1: // SHA-256 of what is really in flash, a slice per tick
    {
        uint8_t buf[1024];
        for (int i = 0; i < 8 && hashed_ < manifest_.size; ++i)
        {
            uint32_t n = manifest_.size - hashed_;
            if (n > sizeof(buf))
                n = sizeof(buf);
            if (!platform_.flashRead(hashed_, buf, n))
            {
                failVerify(Error::FlashError);
                return;
            }
            sha_.update(buf, n);
            hashed_ += n;
        }
        if (hashed_ < manifest_.size)
            return;
        uint8_t digest[32];
        sha_.final(digest);
        if (memcmp(digest, manifest_.sha256, 32) != 0)
        {
            failVerify(Error::HashMismatch);
            return;
        }
        phase_ = 2;
        return;
    }
    case 2: // the image header names the chip it was built for
    {
        uint8_t header[16];
        if (!platform_.flashRead(0, header, sizeof(header)) || header[0] != 0xE9)
        {
            failVerify(Error::FlashError);
            return;
        }
        if (getU16(header + 12) != platform_.chipId())
        {
            failVerify(Error::WrongChip);
            return;
        }
        phase_ = 3;
        return;
    }
    case 3: // the signature once more, over the manifest that was kept
    {
        switch (verifyManifestSignature(manifest_, manifestBody_, keys_))
        {
        case SignatureResult::Ok: break;
        case SignatureResult::UnknownKey: failVerify(Error::UnknownKey); return;
        case SignatureResult::BadSignature: failVerify(Error::BadSignature); return;
        }
        phase_ = 4;
        return;
    }
    default:
        activate();
        return;
    }
}

void Engine::activate()
{
    const BootRecord backup = record_;
    setField(record_.running, sizeof(record_.running), platform_.runningVersion());
    setField(record_.pending, sizeof(record_.pending), manifest_.version.c_str());
    setField(record_.pendingSlot, sizeof(record_.pendingSlot), platform_.newSlot());
    setField(record_.previousSlot, sizeof(record_.previousSlot), platform_.runningSlot());
    record_.path = path_;
    record_.attempts = 0;
    if (!platform_.saveRecord(record_))
    {
        record_ = backup;
        closeSession(Error::FlashError);
        return;
    }
    if (!platform_.activateNew())
    {
        record_ = backup;
        platform_.saveRecord(record_);
        closeSession(Error::FlashError);
        return;
    }
    setState(State::Rebooting);
    rebootArmed_ = true;
    rebootAtMs_ = platform_.nowMs() + RebootDelayMs;
}

void Engine::tick()
{
    const uint32_t now = platform_.nowMs();
    if (rebootArmed_)
    {
        if (static_cast<int32_t>(now - rebootAtMs_) >= 0)
        {
            rebootArmed_ = false;
            platform_.reboot();
        }
        return;
    }
    switch (state_)
    {
    case State::Receiving:
        if (now - lastProgressMs_ >= StallMs)
        {
            pausedAtMs_ = now;
            setState(State::Paused);
        }
        else if (now - lastNeedMs_ >= NeedRetryMs)
        {
            std::vector<Range> ranges;
            window_.retry(ranges);
            sendNeed(ranges);
        }
        break;
    case State::Paused:
        if (now - pausedAtMs_ >= ResumeMs)
            closeSession(Error::Stalled);
        break;
    case State::Received:
        if (commitAt_ != 0)
        {
            const int64_t e = platform_.epoch();
            if (e > 0 && e >= commitAt_)
                beginVerify();
        }
        break;
    case State::Verifying:
        stepVerify();
        break;
    case State::Probation:
    {
        const Verdict verdict = probation_.tick(now, platform_.linkUp(record_.path));
        if (rollbackFailed_ || verdict == Verdict::None)
            break;
        if (verdict == Verdict::Healthy)
        {
            if (platform_.selfTest())
                doConfirm();
            else
                doRollback(RollbackReason::SelfTest);
        }
        else
            doRollback(probation_.reason());
        break;
    }
    default:
        break;
    }
    publish(false);
}
}
}
#endif // NM_OTA_BUILD
