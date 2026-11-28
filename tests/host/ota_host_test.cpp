// Host unit tests of the OTA service: codec, manifest, signature, window, probation and the
// receiver state machine against a fake device. Build and run with tests/host/run.py.
#include <Ota/OtaCodec.h>
#include <Ota/OtaEngine.h>
#include <Ota/OtaManifest.h>
#include <Ota/OtaProbation.h>
#include <Ota/OtaSha256.h>
#include <Ota/OtaWindow.h>

#include "OtaVectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

using namespace NightMare::Ota;

static int g_failures = 0;
static int g_checks = 0;
static const char *g_test = "";

#define CHECK(cond)                                                                       \
    do                                                                                    \
    {                                                                                     \
        ++g_checks;                                                                       \
        if (!(cond))                                                                      \
        {                                                                                 \
            ++g_failures;                                                                 \
            printf("FAIL [%s] %s:%d  %s\n", g_test, __FILE__, __LINE__, #cond);           \
        }                                                                                 \
    } while (0)
#define CHECK_EQ_STR(a, b)                                                                \
    do                                                                                    \
    {                                                                                     \
        ++g_checks;                                                                       \
        const std::string _a = (a), _b = (b);                                             \
        if (_a != _b)                                                                     \
        {                                                                                 \
            ++g_failures;                                                                 \
            printf("FAIL [%s] %s:%d  \"%s\" != \"%s\"\n", g_test, __FILE__, __LINE__,     \
                   _a.c_str(), _b.c_str());                                               \
        }                                                                                 \
    } while (0)

static std::vector<uint8_t> hex(const char *text)
{
    std::vector<uint8_t> out(strlen(text) / 2);
    if (!out.empty())
        hexDecode(text, out.data(), out.size());
    return out;
}

static std::string hexOf(const uint8_t *p, size_t n)
{
    static const char d[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i)
    {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

// The same fake image tests/vectors/ota_vectors.py makes.
static std::vector<uint8_t> makeImage(size_t size = IMAGE_SIZE, uint16_t chipId = 0)
{
    std::vector<uint8_t> b(size);
    for (size_t i = 0; i < size; ++i)
        b[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);
    b[0] = 0xE9;
    b[12] = static_cast<uint8_t>(chipId & 0xFF);
    b[13] = static_cast<uint8_t>(chipId >> 8);
    return b;
}

static std::vector<TrustedKey> testKeys()
{
    TrustedKey k;
    makeTrustedKey("nm-test", TEST_PK, k);
    return {k};
}

// ---------------------------------------------------------------------------------------
// Fake device

struct Fake : Platform
{
    uint32_t now = 100000;
    int64_t clock = 1800000000; // 0 = not set
    std::string chipName = "esp32", boardName = "ESP32 DevKitC", version = "1.1.0+3.g9f00aa1";
    std::string runSlot = "ota_0", nextSlot = "ota_1";
    uint16_t chipIdValue = 0;
    bool slots = true;
    uint32_t slotBytes = 1900544;
    uint32_t chunk = 1024;
    uint8_t path = 1;
    bool link = true;
    bool selfTestResult = true;

    std::vector<uint8_t> flash;
    uint32_t written = 0;
    bool opened = false, finishOk = true, writeOk = true, activateOk = true, slotOk = true;
    int aborts = 0, finishes = 0;
    std::string activatedSlot, activatedNew;
    int reboots = 0, validMarks = 0;
    std::vector<std::string> needs, states;
    bool haveRecord = false;
    BootRecord stored;
    int saves = 0;

    uint32_t nowMs() override { return now; }
    int64_t epoch() override { return clock; }
    const char *chip() override { return chipName.c_str(); }
    const char *board() override { return boardName.c_str(); }
    uint16_t chipId() override { return chipIdValue; }
    const char *runningVersion() override { return version.c_str(); }
    const char *runningSlot() override { return runSlot.c_str(); }
    bool slotsAvailable() override { return slots; }
    uint32_t slotSize() override { return slotBytes; }
    const char *newSlot() override { return nextSlot.c_str(); }
    bool flashOpen(uint32_t size) override
    {
        flash.assign(size, 0xFF);
        written = 0;
        opened = true;
        return true;
    }
    bool flashWrite(const uint8_t *d, size_t n) override
    {
        if (!writeOk || written + n > flash.size())
            return false;
        memcpy(flash.data() + written, d, n);
        written += static_cast<uint32_t>(n);
        return true;
    }
    bool flashFinish() override
    {
        ++finishes;
        opened = false;
        return finishOk;
    }
    void flashAbort() override
    {
        ++aborts;
        opened = false;
    }
    bool flashRead(uint32_t o, uint8_t *out, size_t n) override
    {
        if (o + n > flash.size())
            return false;
        memcpy(out, flash.data() + o, n);
        return true;
    }
    bool activateNew() override
    {
        activatedNew = nextSlot;
        return activateOk;
    }
    bool activateSlot(const char *label) override
    {
        if (!slotOk)
            return false;
        activatedSlot = label;
        return true;
    }
    void markValid() override { ++validMarks; }
    uint8_t currentPath() override { return path; }
    bool linkUp(uint8_t) override { return link; }
    uint32_t chunkSize() override { return chunk; }
    void publishNeed(const std::string &j) override { needs.push_back(j); }
    void publishState(const std::string &j) override { states.push_back(j); }
    bool loadRecord(BootRecord &r) override
    {
        if (!haveRecord)
            return false;
        r = stored;
        return true;
    }
    bool saveRecord(const BootRecord &r) override
    {
        stored = r;
        haveRecord = true;
        ++saves;
        return true;
    }
    bool selfTest() override { return selfTestResult; }
    void reboot() override { ++reboots; }
};

static std::vector<Range> parseRanges(const std::string &json)
{
    std::vector<Range> out;
    size_t at = json.find("\"ranges\":[");
    if (at == std::string::npos)
        return out;
    const char *p = json.c_str() + at + 10;
    while (*p == '[')
    {
        unsigned o = 0, l = 0;
        int used = 0;
        if (sscanf(p, "[%u,%u]%n", &o, &l, &used) != 2)
            break;
        out.push_back({o, l});
        p += used;
        if (*p == ',')
            ++p;
    }
    return out;
}

static void tickFor(Engine &e, Fake &f, uint32_t ms, uint32_t step = 1000)
{
    for (uint32_t t = 0; t < ms; t += step)
    {
        f.now += step;
        e.tick();
    }
}

static void sendChunk(Engine &e, uint32_t sid, const std::vector<uint8_t> &image, Range r)
{
    std::vector<uint8_t> frame(FrameHeaderSize + r.length);
    const size_t n = encodeDataFrame(sid, r.offset, image.data() + r.offset, r.length, frame.data(),
                                     frame.size());
    e.onData(frame.data(), n);
}

// Plays the sender: answers every `need` until the engine stops asking or `maxRounds` is spent.
static void feed(Engine &e, Fake &f, uint32_t sid, const std::vector<uint8_t> &image,
                 int maxRounds = 100)
{
    size_t seen = 0;
    for (int round = 0; round < maxRounds; ++round)
    {
        e.tick();
        if (seen >= f.needs.size())
            break;
        const std::vector<Range> ranges = parseRanges(f.needs[seen++]);
        for (const Range &r : ranges)
            sendChunk(e, sid, image, r);
    }
}

static Reply startGood(Engine &e, uint32_t sid = 7, const char *manifest = MANIFEST_GOOD,
                       const char *flags = "")
{
    return e.start(std::to_string(sid), "nm-ota@test-pc", manifest, flags);
}

// Brings an engine up to `received` with the good image.
static void receiveAll(Engine &e, Fake &f, uint32_t sid = 7)
{
    CHECK(startGood(e, sid).ok);
    feed(e, f, sid, makeImage());
}

// ---------------------------------------------------------------------------------------

static void testCodec()
{
    g_test = "codec";
    CHECK(crc32(reinterpret_cast<const uint8_t *>("123456789"), 9) == CRC32_123456789);
    const uint8_t a[] = {1, 2, 3, 4, 5, 6, 7};
    CHECK(crc32(a + 3, 4, crc32(a, 3)) == crc32(a, 7)); // continuation

    for (size_t n = 0; n < 12; ++n)
    {
        std::vector<uint8_t> in(n), out;
        for (size_t i = 0; i < n; ++i)
            in[i] = static_cast<uint8_t>(i * 31 + 5);
        if (n == 0)
            continue;
        CHECK(base64Decode(base64Encode(in.data(), n), out) && out == in);
    }
    std::vector<uint8_t> out;
    CHECK(!base64Decode("", out));
    CHECK(!base64Decode("QUJD=", out));  // length
    CHECK(!base64Decode("QU=D", out));   // padding inside
    CHECK(!base64Decode("QUJ*", out));   // alphabet
    CHECK(!base64Decode("QR==", out));   // non-canonical trailing bits
    CHECK(base64Decode("QQ==", out) && out.size() == 1 && out[0] == 'A');

    uint8_t h[4];
    CHECK(hexDecode("00ff10Ab", h, 4) && h[1] == 0xFF && h[3] == 0xAB);
    CHECK(!hexDecode("00ff10", h, 4) && !hexDecode("00ff10gg", h, 4));

    // Frame: known answer, then corruption.
    const std::vector<uint8_t> frame = hex(FRAME_HEX);
    DataFrame f;
    CHECK(parseDataFrame(frame.data(), frame.size(), f) == FrameResult::Ok);
    CHECK(f.sid == FRAME_SID && f.offset == FRAME_OFFSET && f.length == 5 &&
          memcmp(f.data, "hello", 5) == 0);
    uint8_t enc[64];
    const size_t n = encodeDataFrame(FRAME_SID, FRAME_OFFSET, reinterpret_cast<const uint8_t *>("hello"),
                                     5, enc, sizeof(enc));
    CHECK(n == frame.size() && memcmp(enc, frame.data(), n) == 0);
    CHECK(encodeDataFrame(1, 0, enc, 60, enc, 20) == 0); // too small
    std::vector<uint8_t> bad = frame;
    bad[bad.size() - 1] ^= 1;
    CHECK(parseDataFrame(bad.data(), bad.size(), f) == FrameResult::BadCrc);
    bad = frame;
    bad[0] = 'X';
    CHECK(parseDataFrame(bad.data(), bad.size(), f) == FrameResult::BadMagic);
    bad = frame;
    bad[2] = 2;
    CHECK(parseDataFrame(bad.data(), bad.size(), f) == FrameResult::BadVersion);
    CHECK(parseDataFrame(frame.data(), 14, f) == FrameResult::TooShort);
    CHECK(parseDataFrame(frame.data(), 15, f) == FrameResult::Empty);
}

static void testSha256()
{
    g_test = "sha256";
    uint8_t d[32];
    Sha256 s;
    s.final(d);
    CHECK_EQ_STR(hexOf(d, 32), SHA256_EMPTY);
    s.update(reinterpret_cast<const uint8_t *>("abc"), 3);
    s.final(d);
    CHECK_EQ_STR(hexOf(d, 32), SHA256_ABC);
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    s.update(reinterpret_cast<const uint8_t *>(m), strlen(m));
    s.final(d);
    CHECK_EQ_STR(hexOf(d, 32), SHA256_448);
    std::vector<uint8_t> a(1000, 'a');
    for (int i = 0; i < 1000; ++i)
        s.update(a.data(), a.size());
    s.final(d);
    CHECK_EQ_STR(hexOf(d, 32), SHA256_MILLION_A);
    // Odd-sized updates give the same digest as one big one.
    const std::vector<uint8_t> img = makeImage();
    s.update(img.data(), img.size());
    s.final(d);
    const std::string whole = hexOf(d, 32);
    for (size_t at = 0; at < img.size();)
    {
        const size_t n = (at % 97) + 1 < img.size() - at ? (at % 97) + 1 : img.size() - at;
        s.update(img.data() + at, n);
        at += n;
    }
    s.final(d);
    CHECK_EQ_STR(hexOf(d, 32), whole);
    CHECK_EQ_STR(whole, IMAGE_SHA256);
}

static void testEd25519()
{
    g_test = "ed25519";
    const std::vector<uint8_t> pk = hex(RFC1_PK), sig = hex(RFC1_SIG);
    CHECK(ed25519Verify(sig.data(), pk.data(), nullptr, 0)); // RFC 8032 test 1
    std::vector<uint8_t> bad = sig;
    bad[10] ^= 1;
    CHECK(!ed25519Verify(bad.data(), pk.data(), nullptr, 0));
    bad = sig;
    bad[40] ^= 0x80;
    CHECK(!ed25519Verify(bad.data(), pk.data(), nullptr, 0));
    const uint8_t one = 0;
    CHECK(!ed25519Verify(sig.data(), pk.data(), &one, 1));
    const std::vector<uint8_t> other = hex(OTHER_PK);
    CHECK(!ed25519Verify(sig.data(), other.data(), nullptr, 0));

    // The manifest signature the Python script produced.
    const std::vector<uint8_t> msg = hex(MANIFEST_GOOD_SIGNED_MESSAGE), msig = hex(MANIFEST_GOOD_SIG),
                               tpk = hex(TEST_PK);
    CHECK(ed25519Verify(msig.data(), tpk.data(), msg.data(), msg.size()));
    std::vector<uint8_t> tampered = msg;
    tampered[30] ^= 1;
    CHECK(!ed25519Verify(msig.data(), tpk.data(), tampered.data(), tampered.size()));
}

static bool parseB64Manifest(const char *b64, Manifest &m, std::vector<uint8_t> *body = nullptr,
                             std::vector<uint8_t> *raw = nullptr)
{
    std::vector<uint8_t> r;
    if (!base64Decode(b64, r))
        return false;
    if (raw != nullptr)
        *raw = r;
    return parseManifest(r.data(), r.size(), m, body);
}

static void testManifest()
{
    g_test = "manifest";
    Manifest m;
    std::vector<uint8_t> body, raw;
    CHECK(parseB64Manifest(MANIFEST_GOOD, m, &body, &raw));
    CHECK(m.target == TargetApp && !m.dirty && m.size == IMAGE_SIZE);
    CHECK_EQ_STR(m.chip, "esp32");
    CHECK_EQ_STR(m.board, "ESP32 DevKitC");
    CHECK_EQ_STR(m.version, "1.2.0+14.gabc1234");
    CHECK_EQ_STR(m.keyId, "nm-test");
    CHECK(m.major == 1 && m.minor == 2 && m.patch == 0 && m.commits == 14);
    CHECK_EQ_STR(hexOf(m.sha256, 32), IMAGE_SHA256);
    // The signed bytes are exactly the encoding, and re-encoding gives the input back.
    CHECK_EQ_STR(hexOf(body.data(), body.size()), MANIFEST_GOOD_BODY);
    CHECK(encodeManifestBody(m) == body);
    CHECK(encodeManifest(m) == raw);
    CHECK_EQ_STR(hexOf(manifestSignedMessage(body).data(), body.size() + 19), MANIFEST_GOOD_SIGNED_MESSAGE);
    CHECK(raw.size() <= MaxManifestSize);

    // Strictness.
    Manifest x;
    CHECK(!parseManifest(raw.data(), 64, x));
    CHECK(!parseManifest(raw.data(), raw.size() - 1, x));
    std::vector<uint8_t> t = raw;
    t.insert(t.end() - 64, 0); // an unexplained byte before the signature
    CHECK(!parseManifest(t.data(), t.size(), x));
    t = raw;
    t[0] = 2; // format
    CHECK(!parseManifest(t.data(), t.size(), x));
    t = raw;
    t[2] = 2; // unknown flag
    CHECK(!parseManifest(t.data(), t.size(), x));
    t = raw;
    t[3 + 4 + 32 + 10 + 1] = 0x07; // control character inside the chip string
    CHECK(!parseManifest(t.data(), t.size(), x));
    CHECK(!parseManifest(nullptr, 0, x));

    // Signatures.
    const std::vector<TrustedKey> keys = testKeys();
    CHECK(verifyManifestSignature(m, body, keys) == SignatureResult::Ok);
    Manifest bad = m;
    bad.size += 1;
    CHECK(verifyManifestSignature(bad, encodeManifestBody(bad), keys) == SignatureResult::BadSignature);
    bad = m;
    bad.sig[0] ^= 1;
    CHECK(verifyManifestSignature(bad, body, keys) == SignatureResult::BadSignature);
    CHECK(verifyManifestSignature(m, body, {}) == SignatureResult::UnknownKey);
    Manifest unk;
    CHECK(parseB64Manifest(MANIFEST_UNKNOWN_KEY, unk, &body));
    CHECK(verifyManifestSignature(unk, body, keys) == SignatureResult::UnknownKey);
    // A key list entry with the right id but another key does not verify.
    TrustedKey wrong;
    makeTrustedKey("nm-test", OTHER_PK, wrong);
    CHECK(verifyManifestSignature(m, encodeManifestBody(m), {wrong}) == SignatureResult::BadSignature);
    // Rotation: both keys trusted, each manifest finds its own.
    TrustedKey other;
    makeTrustedKey("nm-other", OTHER_PK, other);
    Manifest om;
    std::vector<uint8_t> obody;
    CHECK(parseB64Manifest(MANIFEST_OTHER_KEY, om, &obody));
    CHECK(verifyManifestSignature(om, obody, {keys[0], other}) == SignatureResult::Ok);
    CHECK(verifyManifestSignature(m, encodeManifestBody(m), {keys[0], other}) == SignatureResult::Ok);

    TrustedKey k;
    CHECK(!makeTrustedKey("", TEST_PK, k) && !makeTrustedKey("a b", TEST_PK, k) &&
          !makeTrustedKey("k", "abcd", k) && !makeTrustedKey("12345678901234567", TEST_PK, k));
}

static void testVersions()
{
    g_test = "versions";
    uint16_t a, b, c;
    uint32_t n;
    CHECK(parseVersionOrder("1.2.0+14.gabc1234", a, b, c, n) && a == 1 && b == 2 && c == 0 && n == 14);
    CHECK(parseVersionOrder("1.2.0+14.gabc1234.dirty", a, b, c, n) && n == 14);
    CHECK(parseVersionOrder("0.1.0+3.g9f00aa1", a, b, c, n) && a == 0 && b == 1 && n == 3);
    CHECK(parseVersionOrder("2.0.1", a, b, c, n) && n == 0 && a == 2 && c == 1);
    CHECK(!parseVersionOrder("unspecified", a, b, c, n));
    CHECK(!parseVersionOrder("1.2", a, b, c, n));
    CHECK(!parseVersionOrder("70000.1.1", a, b, c, n));
    CHECK(!parseVersionOrder(nullptr, a, b, c, n));
    CHECK(compareOrder(1, 2, 0, 14, 1, 2, 0, 14) == 0);
    CHECK(compareOrder(1, 2, 0, 14, 1, 2, 0, 15) < 0);
    CHECK(compareOrder(1, 3, 0, 0, 1, 2, 9, 99) > 0);
    CHECK(compareOrder(0, 9, 0, 1, 1, 0, 0, 0) < 0);
    CHECK(compareOrder(2, 0, 0, 0, 1, 99, 99, 99) > 0);
}

static void testWindow()
{
    g_test = "window";
    Window w;
    w.begin(5000, 1024, 3);
    std::vector<Range> r;
    w.initial(r);
    CHECK(r.size() == 3 && r[0].offset == 0 && r[0].length == 1024 && r[2].offset == 2048);
    CHECK(w.accepts(0, 1024));
    CHECK(!w.accepts(1024, 1024));  // early
    CHECK(!w.accepts(0, 1000));     // wrong size
    CHECK(!w.accepts(0, 0));
    r.clear();
    w.advance(1024, r); // one slot freed: the fourth chunk
    CHECK(r.size() == 1 && r[0].offset == 3072 && r[0].length == 1024);
    CHECK(!w.accepts(0, 1024));     // duplicate
    CHECK(w.accepts(1024, 1024));
    r.clear();
    w.advance(1024, r);
    CHECK(r.size() == 1 && r[0].offset == 4096 && r[0].length == 904); // the short last chunk
    r.clear();
    w.advance(1024, r);
    CHECK(r.empty());
    CHECK(!w.complete() && w.written() == 3072);
    r.clear();
    w.retry(r);                     // the whole run again from the first missing byte
    CHECK(r.size() == 2 && r[0].offset == 3072 && r[1].offset == 4096 && r[1].length == 904);
    CHECK(w.accepts(3072, 1024));
    w.advance(1024, r);
    CHECK(w.accepts(4096, 904));
    w.advance(904, r);
    CHECK(w.complete() && w.written() == 5000);
    CHECK(!w.accepts(5000, 1));

    // Window larger than the image: everything is asked for at once.
    w.begin(2500, 1000, 8);
    r.clear();
    w.initial(r);
    CHECK(r.size() == 3 && r[2].length == 500);
}

static void testProbationPure()
{
    g_test = "probation";
    BootRecord rec;
    resetRecord(rec, "1.0.0");
    CHECK(!onProbation(rec));
    BootOutcome o = onBoot(rec, ResetClass::PowerOn, "ota_0", "1.0.0");
    CHECK(!o.probation && !o.changed);
    o = onBoot(rec, ResetClass::PowerOn, "ota_0", "1.0.1"); // flashed by USB
    CHECK(!o.probation && o.changed && strcmp(rec.running, "1.0.1") == 0);

    // Pending image running from the right slot.
    setField(rec.pending, sizeof(rec.pending), "2.0.0");
    setField(rec.pendingSlot, sizeof(rec.pendingSlot), "ota_1");
    setField(rec.previousSlot, sizeof(rec.previousSlot), "ota_0");
    o = onBoot(rec, ResetClass::Other, "ota_1", "2.0.0"); // the reboot of the update itself
    CHECK(o.probation && !o.rollbackNow && rec.attempts == 0);
    o = onBoot(rec, ResetClass::PowerOn, "ota_1", "2.0.0");
    CHECK(o.probation && rec.attempts == 0);
    o = onBoot(rec, ResetClass::Crash, "ota_1", "2.0.0");
    CHECK(o.probation && !o.rollbackNow && rec.attempts == 1);
    o = onBoot(rec, ResetClass::Other, "ota_1", "2.0.0"); // software restart does not count
    CHECK(rec.attempts == 1);
    o = onBoot(rec, ResetClass::Crash, "ota_1", "2.0.0");
    CHECK(rec.attempts == 2 && !o.rollbackNow);
    o = onBoot(rec, ResetClass::Crash, "ota_1", "2.0.0");
    CHECK(rec.attempts == 3 && o.rollbackNow && o.reason == RollbackReason::CrashLoop);

    // The bootloader ran the old slot although a new one is pending.
    BootRecord r2 = rec;
    r2.attempts = 0;
    o = onBoot(r2, ResetClass::Other, "ota_0", "1.0.1");
    CHECK(o.rolledBack && !o.probation && !onProbation(r2) &&
          r2.lastResult == static_cast<uint8_t>(LastResult::RolledBack) &&
          r2.lastReason == static_cast<uint8_t>(RollbackReason::BootFailed));

    // A record that does not belong to this layout is replaced.
    BootRecord junk;
    memset(&junk, 0x5A, sizeof(junk));
    o = onBoot(junk, ResetClass::PowerOn, "ota_0", "9.9.9");
    CHECK(o.changed && !o.probation && strcmp(junk.running, "9.9.9") == 0);

    BootRecord c = rec;
    applyConfirm(c);
    CHECK(!onProbation(c) && strcmp(c.running, "2.0.0") == 0 && strcmp(c.previous, "1.0.1") == 0 &&
          c.lastResult == static_cast<uint8_t>(LastResult::Confirmed) && c.attempts == 0);
    BootRecord rb = rec;
    applyRollback(rb, RollbackReason::Manual);
    CHECK(!onProbation(rb) && strcmp(rb.running, "1.0.1") == 0 &&
          rb.lastResult == static_cast<uint8_t>(LastResult::RolledBack));

    // Timers.
    Probation p;
    p.begin(1000);
    CHECK(p.tick(1000 + ReconnectWindowMs - 1, false) == Verdict::None);
    CHECK(p.tick(1000 + ReconnectWindowMs, false) == Verdict::Rollback &&
          p.reason() == RollbackReason::NoLink);

    p.begin(1000);
    CHECK(p.tick(50000, true) == Verdict::None);                       // link up at 49 s
    CHECK(p.tick(50000 + HealthyTimeMs - 1, true) == Verdict::None);
    CHECK(p.tick(50000 + HealthyTimeMs, true) == Verdict::Healthy);    // 30 min with the link

    p.begin(0);
    p.tick(1000, true);
    CHECK(p.tick(60000, false) == Verdict::None);                      // a short drop is fine
    CHECK(p.tick(100000, true) == Verdict::None);
    CHECK(p.tick(200000, false) == Verdict::None);
    CHECK(p.tick(200000 + ReconnectWindowMs, false) == Verdict::Rollback);  // lost too long
    CHECK(p.reason() == RollbackReason::NoLink);

    p.begin(0);
    p.tick(10, true);
    CHECK(p.tick(HealthyTimeMs + 10, false) == Verdict::None); // link is down at the mark: wait
    CHECK(p.tick(HealthyTimeMs + 20, true) == Verdict::Healthy);

    // Clock wrap does not matter.
    p.begin(0xFFFFFF00u);
    CHECK(p.tick(0xFFFFFF10u, true) == Verdict::None);
    CHECK(p.tick(0xFFFFFF10u + HealthyTimeMs, true) == Verdict::Healthy);
}

// ---------------------------------------------------------------------------------------
// Engine

static void testStartErrors()
{
    g_test = "start";
    struct Case
    {
        const char *manifest;
        const char *flags;
        const char *expect; // "ready" or the error
    };
    const Case cases[] = {
        {MANIFEST_GOOD, "", "ready"},
        {MANIFEST_WRONG_CHIP, "", "error wrong_chip"},
        {MANIFEST_WRONG_BOARD, "", "error wrong_board"},
        {MANIFEST_OLDER, "", "error older_version"},
        {MANIFEST_OLDER, "downgrade", "ready"},
        {MANIFEST_OLDER, "dirty", "error older_version"}, // the other flag does not lift it
        {MANIFEST_DIRTY, "", "error dirty_image"},
        {MANIFEST_DIRTY, "dirty", "ready"},
        {MANIFEST_DIRTY, "downgrade,dirty", "ready"},
        {MANIFEST_TOO_BIG, "", "error too_big"},
        {MANIFEST_BAD_TARGET, "", "error unsupported_target"},
        {MANIFEST_UNKNOWN_KEY, "", "error unknown_key"},
        {MANIFEST_OTHER_KEY, "", "error unknown_key"},
        {MANIFEST_NEWER, "", "ready"},
        {"!!!!", "", "error bad_manifest"},
        {"QUJD", "", "error bad_manifest"},
        {MANIFEST_GOOD, "nonsense", "error bad_args"},
    };
    for (const Case &c : cases)
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        const Reply r = e.start("42", "nm-ota@test", c.manifest, c.flags);
        const std::string got = r.text.compare(0, 5, "ready") == 0 ? "ready" : r.text;
        CHECK_EQ_STR(got, c.expect);
        CHECK(r.ok == (std::string(c.expect) == "ready"));
        if (!r.ok)
            CHECK(e.state() == State::Idle && !f.opened);
    }
    // A tampered manifest.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        std::vector<uint8_t> raw;
        base64Decode(MANIFEST_GOOD, raw);
        raw[5] ^= 1; // size
        CHECK_EQ_STR(e.start("1", "s", base64Encode(raw.data(), raw.size()), "").text, "error bad_signature");
        raw[5] ^= 1;
        raw[raw.size() - 1] ^= 1; // signature
        CHECK_EQ_STR(e.start("1", "s", base64Encode(raw.data(), raw.size()), "").text, "error bad_signature");
    }
    // Bad arguments.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK_EQ_STR(e.start("0", "s", MANIFEST_GOOD, "").text, "error bad_args");
        CHECK_EQ_STR(e.start("abc", "s", MANIFEST_GOOD, "").text, "error bad_args");
        CHECK_EQ_STR(e.start("99999999999", "s", MANIFEST_GOOD, "").text, "error bad_args");
        CHECK_EQ_STR(e.start("1", "bad sender!", MANIFEST_GOOD, "").text, "error bad_args");
        CHECK_EQ_STR(e.start("1", "", MANIFEST_GOOD, "").text, "error bad_args");
        CHECK_EQ_STR(e.start("1", std::string(41, 'a'), MANIFEST_GOOD, "").text, "error bad_args");
    }
    // No second slot.
    {
        Fake f;
        f.slots = false;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK_EQ_STR(startGood(e).text, "error unavailable");
    }
    // An unparsable running version never blocks (no order to compare).
    {
        Fake f;
        f.version = "unspecified";
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK(startGood(e, 1, MANIFEST_OLDER).ok);
    }
    // No trusted keys compiled in: everything is refused.
    {
        Fake f;
        Engine e(f, {});
        e.boot(ResetClass::PowerOn);
        CHECK_EQ_STR(startGood(e).text, "error unknown_key");
    }
    // Slot too small.
    {
        Fake f;
        f.slotBytes = IMAGE_SIZE - 1;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK_EQ_STR(startGood(e).text, "error too_big");
    }
}

static void testReceiveAndCommit()
{
    g_test = "receive";
    Fake f;
    Engine e(f, testKeys());
    e.boot(ResetClass::PowerOn);
    const Reply r = startGood(e, 7);
    CHECK_EQ_STR(r.text, "ready 1024 8");
    CHECK(e.state() == State::Receiving && f.opened);
    CHECK(f.states.size() >= 1 && f.states.back().find("\"state\":\"receiving\"") != std::string::npos);

    const std::vector<uint8_t> image = makeImage();
    e.tick();
    CHECK(f.needs.size() == 1);
    std::vector<Range> first = parseRanges(f.needs[0]);
    CHECK(first.size() == 5 && first[0].offset == 0 && first[4].length == IMAGE_SIZE - 4096);

    // Out of order, duplicate, corrupt, wrong session, wrong size are all ignored.
    sendChunk(e, 7, image, first[2]);
    CHECK(e.written() == 0);
    std::vector<uint8_t> frame(FrameHeaderSize + 1024);
    size_t n = encodeDataFrame(7, 0, image.data(), 1024, frame.data(), frame.size());
    frame[n - 1] ^= 1;
    e.onData(frame.data(), n);
    CHECK(e.written() == 0);
    sendChunk(e, 8, image, first[0]);
    CHECK(e.written() == 0);
    sendChunk(e, 7, image, {0, 1000});
    CHECK(e.written() == 0);
    e.onData(frame.data(), 5);
    CHECK(e.written() == 0);

    sendChunk(e, 7, image, first[0]);
    CHECK(e.written() == 1024);
    sendChunk(e, 7, image, first[0]); // duplicate
    CHECK(e.written() == 1024);
    // Window is wider than the image, so no new range was requested by the first write.
    CHECK(f.needs.size() == 1);

    // Commit before the image is complete.
    CHECK_EQ_STR(e.commit("7", "now", "").text, "error not_ready");

    for (size_t i = 1; i < first.size(); ++i)
        sendChunk(e, 7, image, first[i]);
    CHECK(e.state() == State::Received && e.written() == IMAGE_SIZE);
    CHECK(f.flash == image);
    CHECK(f.states.back().find("\"state\":\"received\"") != std::string::npos);

    CHECK_EQ_STR(e.commit("9", "now", "").text, "error session_mismatch");
    CHECK_EQ_STR(e.commit("7", "at", "").text, "error bad_args");
    CHECK_EQ_STR(e.commit("7", "soon", "").text, "error bad_args");

    CHECK_EQ_STR(e.commit("7", "now", "").text, "verifying");
    CHECK(e.state() == State::Verifying);
    CHECK_EQ_STR(e.commit("7", "now", "").text, "error not_ready");
    for (int i = 0; i < 20 && e.state() == State::Verifying; ++i)
        tickFor(e, f, 10, 10);
    CHECK(e.state() == State::Rebooting);
    CHECK(f.activatedNew == "ota_1" && f.finishes == 1);
    CHECK(f.stored.pending[0] != 0 && strcmp(f.stored.pending, "1.2.0+14.gabc1234") == 0);
    CHECK(strcmp(f.stored.pendingSlot, "ota_1") == 0 && strcmp(f.stored.previousSlot, "ota_0") == 0);
    CHECK(strcmp(f.stored.running, "1.1.0+3.g9f00aa1") == 0 && f.stored.path == 1);
    CHECK(f.reboots == 0);
    // New sessions are refused while rebooting.
    CHECK_EQ_STR(startGood(e, 8).text, "error busy");
    tickFor(e, f, RebootDelayMs + 1000);
    CHECK(f.reboots == 1);
}

static void bootNewImage(Fake &f, ResetClass reset, Engine *&out)
{
    // What the device looks like after the update: same NVS, new image on the other slot.
    f.version = "1.2.0+14.gabc1234";
    f.runSlot = "ota_1";
    f.nextSlot = "ota_0";
    f.now = 5000; // a fresh boot: the clock restarts
    out = new Engine(f, testKeys());
    out->boot(reset);
}

static void updateToNew(Fake &f)
{
    Engine e(f, testKeys());
    e.boot(ResetClass::PowerOn);
    receiveAll(e, f);
    CHECK(e.commit("7", "now", "").ok);
    for (int i = 0; i < 20 && e.state() == State::Verifying; ++i)
        tickFor(e, f, 10, 10);
    CHECK(e.state() == State::Rebooting);
}

static void testProbationFlow()
{
    g_test = "probation-flow";
    // Healthy: link within 5 min, 30 min up, self-test passes, confirmed.
    {
        Fake f;
        updateToNew(f);
        Engine *e;
        bootNewImage(f, ResetClass::Other, e);
        CHECK(e->state() == State::Probation);
        CHECK(e->stateJson().find("\"pending\":\"1.2.0+14.gabc1234\"") != std::string::npos);
        // Busy while on probation.
        CHECK_EQ_STR(startGood(*e, 9).text, "error busy");
        tickFor(*e, f, 29UL * 60 * 1000);
        CHECK(e->state() == State::Probation);
        tickFor(*e, f, 2UL * 60 * 1000);
        CHECK(e->state() == State::Confirmed);
        CHECK(f.validMarks == 1 && f.activatedSlot.empty());
        CHECK(strcmp(f.stored.running, "1.2.0+14.gabc1234") == 0 &&
              strcmp(f.stored.previous, "1.1.0+3.g9f00aa1") == 0 && f.stored.pending[0] == 0);
        CHECK(e->stateJson().find("\"lastResult\":\"confirmed\"") != std::string::npos);
        // A confirmed board accepts the next update.
        CHECK(startGood(*e, 10, MANIFEST_NEWER).ok);
        delete e;
    }
    // The link never comes back: rollback to the previous slot after 5 minutes.
    {
        Fake f;
        updateToNew(f);
        Engine *e;
        bootNewImage(f, ResetClass::Other, e);
        f.link = false;
        tickFor(*e, f, 4UL * 60 * 1000);
        CHECK(e->state() == State::Probation && f.activatedSlot.empty());
        tickFor(*e, f, 90 * 1000);
        CHECK(e->state() == State::RolledBack && f.activatedSlot == "ota_0");
        CHECK(f.stored.pending[0] == 0 &&
              f.stored.lastResult == static_cast<uint8_t>(LastResult::RolledBack) &&
              f.stored.lastReason == static_cast<uint8_t>(RollbackReason::NoLink));
        CHECK(e->stateJson().find("\"reason\":\"no_link\"") != std::string::npos);
        tickFor(*e, f, 3000);
        CHECK(f.reboots == 1); // restarted into the previous slot, once
        delete e;
    }
    // The application's self-test vetoes.
    {
        Fake f;
        updateToNew(f);
        Engine *e;
        bootNewImage(f, ResetClass::Other, e);
        f.selfTestResult = false;
        tickFor(*e, f, 31UL * 60 * 1000);
        CHECK(e->state() == State::RolledBack && f.activatedSlot == "ota_0" && f.validMarks == 0);
        CHECK(f.stored.lastReason == static_cast<uint8_t>(RollbackReason::SelfTest));
        delete e;
    }
    // Three crash boots roll back; a power-on and a software restart in between do not count.
    {
        Fake f;
        updateToNew(f);
        Engine *e;
        bootNewImage(f, ResetClass::Other, e);
        delete e;
        bootNewImage(f, ResetClass::Crash, e);
        CHECK(e->state() == State::Probation && f.stored.attempts == 1);
        delete e;
        bootNewImage(f, ResetClass::PowerOn, e);
        CHECK(e->state() == State::Probation && f.stored.attempts == 1);
        delete e;
        bootNewImage(f, ResetClass::Crash, e);
        CHECK(e->state() == State::Probation && f.stored.attempts == 2);
        delete e;
        bootNewImage(f, ResetClass::Other, e);
        CHECK(f.stored.attempts == 2 && f.activatedSlot.empty());
        delete e;
        bootNewImage(f, ResetClass::Crash, e);
        CHECK(e->state() == State::RolledBack && f.activatedSlot == "ota_0");
        CHECK(f.stored.lastReason == static_cast<uint8_t>(RollbackReason::CrashLoop));
        CHECK(f.stored.pending[0] == 0);
        tickFor(*e, f, 3000);
        CHECK(f.reboots >= 1);
        delete e;
    }
    // OTA CONFIRM and OTA ROLLBACK end probation early.
    {
        Fake f;
        updateToNew(f);
        Engine *e;
        bootNewImage(f, ResetClass::Other, e);
        CHECK_EQ_STR(e->confirm().text, "confirmed");
        CHECK(e->state() == State::Confirmed && f.validMarks == 1);
        CHECK_EQ_STR(e->confirm().text, "error not_ready");
        CHECK_EQ_STR(e->rollback().text, "error not_ready");
        delete e;
    }
    {
        Fake f;
        updateToNew(f);
        Engine *e;
        bootNewImage(f, ResetClass::Other, e);
        CHECK_EQ_STR(e->rollback().text, "rolling_back");
        CHECK(e->state() == State::RolledBack && f.activatedSlot == "ota_0");
        CHECK(f.stored.lastReason == static_cast<uint8_t>(RollbackReason::Manual));
        delete e;
    }
    // Rollback impossible (previous slot cannot be activated): stays on probation, reports it.
    {
        Fake f;
        updateToNew(f);
        Engine *e;
        bootNewImage(f, ResetClass::Other, e);
        f.slotOk = false;
        CHECK_EQ_STR(e->rollback().text, "error flash_error");
        CHECK(e->state() == State::Probation);
        f.link = false;
        tickFor(*e, f, 10UL * 60 * 1000); // would roll back on its own; does not retry forever
        CHECK(e->state() == State::Probation);
        delete e;
    }
    // The bootloader started the old image although an update was pending.
    {
        Fake f;
        updateToNew(f);
        f.version = "1.1.0+3.g9f00aa1";
        f.runSlot = "ota_0";
        Engine e(f, testKeys());
        e.boot(ResetClass::Other);
        CHECK(e.state() == State::RolledBack);
        CHECK(f.stored.pending[0] == 0 &&
              f.stored.lastReason == static_cast<uint8_t>(RollbackReason::BootFailed));
        CHECK(startGood(e, 3, MANIFEST_NEWER).ok); // free for a new attempt
    }
    // The link drops after being up, and stays down.
    {
        Fake f;
        updateToNew(f);
        Engine *e;
        bootNewImage(f, ResetClass::Other, e);
        tickFor(*e, f, 10UL * 60 * 1000);
        f.link = false;
        tickFor(*e, f, 4UL * 60 * 1000);
        CHECK(e->state() == State::Probation);
        f.link = true;
        tickFor(*e, f, 1000);
        f.link = false;
        tickFor(*e, f, 6UL * 60 * 1000);
        CHECK(e->state() == State::RolledBack);
        delete e;
    }
}

static void testVerifyFailures()
{
    g_test = "verify";
    struct Case
    {
        const char *manifest;
        std::vector<uint8_t> image;
        const char *error;
        bool finishOk;
    };
    const Case cases[] = {
        {MANIFEST_BAD_HASH, makeImage(), "hash_mismatch", true},
        {MANIFEST_IMAGE_S3, makeImage(IMAGE_SIZE, 9), "wrong_chip", true},
        {MANIFEST_GOOD, makeImage(), "flash_error", false},
    };
    for (size_t i = 0; i < 3; ++i)
    {
        const Case &c = cases[i];
        Fake f;
        f.finishOk = c.finishOk;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK(startGood(e, 7, c.manifest).ok);
        feed(e, f, 7, c.image);
        CHECK(e.state() == State::Received);
        CHECK(e.commit("7", "now", "").ok);
        for (int k = 0; k < 20 && e.state() == State::Verifying; ++k)
            tickFor(e, f, 10, 10);
        CHECK(e.state() == State::Idle);
        CHECK_EQ_STR(errorName(e.error()), c.error);
        CHECK(f.activatedNew.empty() && (!f.haveRecord || f.stored.pending[0] == 0));
        CHECK(f.reboots == 0);
        CHECK(e.stateJson().find(std::string("\"error\":\"") + c.error + "\"") != std::string::npos);
        // The board is free again.
        CHECK(startGood(e, 8).ok);
    }
    // Flash write error during the transfer.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK(startGood(e).ok);
        e.tick();
        f.writeOk = false;
        sendChunk(e, 7, makeImage(), {0, 1024});
        CHECK(e.state() == State::Idle && e.error() == Error::FlashError && f.aborts == 1);
    }
    // A corrupted image is caught by the hash before anything else.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        std::vector<uint8_t> img = makeImage();
        img[0] = 0x00;
        // Same size, different hash: sign nothing new; use the bad-hash path instead of header.
        CHECK(startGood(e, 7, MANIFEST_BAD_HASH).ok);
        feed(e, f, 7, img);
        CHECK(e.commit("7", "now", "").ok);
        for (int k = 0; k < 20 && e.state() == State::Verifying; ++k)
            tickFor(e, f, 10, 10);
        CHECK(e.error() == Error::HashMismatch);
    }
    // Activation fails: nothing is left pending.
    {
        Fake f;
        f.activateOk = false;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        receiveAll(e, f);
        CHECK(e.commit("7", "now", "").ok);
        for (int k = 0; k < 20 && e.state() == State::Verifying; ++k)
            tickFor(e, f, 10, 10);
        CHECK(e.state() == State::Idle && e.error() == Error::FlashError);
        CHECK(f.stored.pending[0] == 0);
    }
}

static void testStallResumeCancel()
{
    g_test = "stall";
    // Quiet receiver asks again.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK(startGood(e).ok);
        e.tick();
        CHECK(f.needs.size() == 1);
        tickFor(e, f, NeedRetryMs + 1000);
        CHECK(f.needs.size() == 2 && f.needs[1] == f.needs[0]);
    }
    // 2 minutes without progress: paused; data resumes it; 10 minutes: dropped.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        const std::vector<uint8_t> image = makeImage();
        CHECK(startGood(e).ok);
        e.tick();
        sendChunk(e, 7, image, {0, 1024});
        tickFor(e, f, StallMs - 5000);
        CHECK(e.state() == State::Receiving);
        tickFor(e, f, 10000);
        CHECK(e.state() == State::Paused);
        CHECK(f.states.back().find("\"state\":\"paused\"") != std::string::npos);
        CHECK_EQ_STR(startGood(e, 8).text, "error busy");
        sendChunk(e, 7, image, {1024, 1024});
        CHECK(e.state() == State::Receiving && e.written() == 2048);
        tickFor(e, f, StallMs + 1000);
        CHECK(e.state() == State::Paused);
        tickFor(e, f, ResumeMs - 5000);
        CHECK(e.state() == State::Paused);
        tickFor(e, f, 10000);
        CHECK(e.state() == State::Idle && e.error() == Error::Stalled && !f.opened && f.aborts == 1);
    }
    // START again with the same session resumes a paused one.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK(startGood(e).ok);
        tickFor(e, f, StallMs + 1000);
        CHECK(e.state() == State::Paused);
        const size_t needs = f.needs.size();
        CHECK(startGood(e).ok && e.state() == State::Receiving);
        e.tick();
        CHECK(f.needs.size() > needs);
        CHECK_EQ_STR(startGood(e, 99).text, "error busy"); // another session is refused
    }
    // Reconnect asks again at once and republishes the state.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK(startGood(e).ok);
        e.tick();
        const size_t needs = f.needs.size(), states = f.states.size();
        f.now += 100;
        e.onConnected();
        e.tick();
        CHECK(f.states.size() == states + 1 && f.needs.size() == needs + 1);
    }
    // Cancel.
    {
        Fake f;
        Engine e(f, testKeys());
        e.boot(ResetClass::PowerOn);
        CHECK_EQ_STR(e.cancel("7").text, "error session_mismatch");
        CHECK(startGood(e).ok);
        CHECK_EQ_STR(e.cancel("8").text, "error session_mismatch");
        CHECK_EQ_STR(e.cancel("7").text, "cancelled");
        CHECK(e.state() == State::Idle && e.error() == Error::Cancelled && !f.opened);
        CHECK(startGood(e, 8).ok);
        // Cancel also drops a complete image.
        feed(e, f, 8, makeImage());
        CHECK(e.state() == State::Received);
        CHECK_EQ_STR(e.cancel("8").text, "cancelled");
        CHECK(e.state() == State::Idle);
    }
}

static void testScheduledCommit()
{
    g_test = "scheduled";
    Fake f;
    Engine e(f, testKeys());
    e.boot(ResetClass::PowerOn);
    receiveAll(e, f);
    const int64_t at = f.clock + 3600;
    CHECK_EQ_STR(e.commit("7", "at", std::to_string(at)).text, "scheduled " + std::to_string(at));
    CHECK(e.state() == State::Received);
    CHECK(e.stateJson().find("\"commitAt\":" + std::to_string(at)) != std::string::npos);
    tickFor(e, f, 60000);
    CHECK(e.state() == State::Received);
    f.clock = at - 1;
    tickFor(e, f, 2000);
    CHECK(e.state() == State::Received);
    f.clock = at;
    tickFor(e, f, 2000);
    CHECK(e.state() == State::Verifying || e.state() == State::Rebooting);

    // No clock: a scheduled commit is refused, an immediate one is fine.
    Fake g;
    g.clock = 0;
    Engine e2(g, testKeys());
    e2.boot(ResetClass::PowerOn);
    receiveAll(e2, g);
    CHECK_EQ_STR(e2.commit("7", "at", "1900000000").text, "error no_clock");
    // A time already past means now.
    Fake h;
    Engine e3(h, testKeys());
    e3.boot(ResetClass::PowerOn);
    receiveAll(e3, h);
    CHECK_EQ_STR(e3.commit("7", "at", "1000").text, "verifying");
    // A cancel removes the schedule.
    Fake k;
    Engine e4(k, testKeys());
    e4.boot(ResetClass::PowerOn);
    receiveAll(e4, k);
    e4.commit("7", "at", std::to_string(k.clock + 100));
    CHECK_EQ_STR(e4.cancel("7").text, "cancelled");
    CHECK(e4.stateJson().find("commitAt") == std::string::npos);
}

static void testStatus()
{
    g_test = "status";
    Fake f;
    Engine e(f, testKeys());
    e.boot(ResetClass::PowerOn);
    const std::string idle = e.status().text;
    CHECK_EQ_STR(idle,
                 "{\"state\":\"idle\",\"sid\":null,\"received\":null,\"size\":null,\"version\":null,"
                 "\"sender\":null,\"error\":null,\"boot\":{\"running\":\"1.1.0+3.g9f00aa1\","
                 "\"previous\":null,\"pending\":null,\"lastResult\":\"none\"}}");
    CHECK(startGood(e).ok);
    const std::string s = e.status().text;
    CHECK(s.find("\"state\":\"receiving\"") != std::string::npos);
    CHECK(s.find("\"sid\":7") != std::string::npos && s.find("\"size\":5000") != std::string::npos);
    CHECK(s.find("\"sender\":\"nm-ota@test-pc\"") != std::string::npos);
    CHECK(s.find("\"version\":\"1.2.0+14.gabc1234\"") != std::string::npos);
    CHECK(s.find("\"chunk\":1024") != std::string::npos);
    // Progress publishes are throttled; transitions are not.
    const std::vector<uint8_t> image = makeImage();
    e.tick();
    const size_t before = f.states.size();
    sendChunk(e, 7, image, {0, 1024});
    sendChunk(e, 7, image, {1024, 1024});
    CHECK(f.states.size() == before);
    tickFor(e, f, StatePublishMs + 100);
    CHECK(f.states.size() == before + 1);
    CHECK(f.states.back().find("\"received\":2048") != std::string::npos);
}

int main()
{
    testCodec();
    testSha256();
    testEd25519();
    testManifest();
    testVersions();
    testWindow();
    testProbationPure();
    testStartErrors();
    testReceiveAndCommit();
    testProbationFlow();
    testVerifyFailures();
    testStallResumeCancel();
    testScheduledCommit();
    testStatus();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
