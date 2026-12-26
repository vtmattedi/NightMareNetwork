#include <NightMare/Features.h>
#if NM_ENABLE_SCHEDULER
#include "Scheduler.h"

#include "NightMareCommand.h"
#include "StateStore.h"
#include "Time.h"
#include <ArduinoJson.h>
#include "Storage.h"
#include <Util/TaskMemory.h>
#include <freertos/semphr.h>

namespace
{
    constexpr const char *JobsFile = "/jobs.json";
    constexpr uint32_t MaxInterval = 0x7fffffffUL;
    constexpr uint32_t StorageRetryMs = 5000;
    constexpr uint32_t SchedulerPollMs = 100;
    constexpr size_t MaxLabelLength = 64;

    SemaphoreHandle_t jobMutex()
    {
        static SemaphoreHandle_t mutex = xSemaphoreCreateRecursiveMutex();
        return mutex;
    }

    class JobGuard
    {
    public:
        JobGuard() : mutex_(jobMutex()) { lock(); }
        ~JobGuard() { unlock(); }

        void lock()
        {
            if (mutex_ != nullptr && !locked_)
                locked_ = xSemaphoreTakeRecursive(mutex_, portMAX_DELAY) == pdTRUE;
        }

        void unlock()
        {
            if (locked_)
            {
                xSemaphoreGiveRecursive(mutex_);
                locked_ = false;
            }
        }

    private:
        SemaphoreHandle_t mutex_;
        bool locked_ = false;
    };

    bool wallTimeReady()
    {
        return NightMare::Time::valid();
    }

    const char *scopeName(SchedulerJobScope scope)
    {
        return scope == SchedulerJobScope::USER ? "user" : "managed";
    }

    bool parseScope(const std::string &text, SchedulerJobScope &scope)
    {
        if (text == "user")
            scope = SchedulerJobScope::USER;
        else if (text == "managed")
            scope = SchedulerJobScope::MANAGED;
        else
            return false;
        return true;
    }
}

Scheduler gScheduler;

void Scheduler::ensureInitialized()
{
    if (initialized_)
    {
        if (!storageReady_ && static_cast<int32_t>(NightMare::Platform::monotonicMillis() - nextStorageRetry_) >= 0)
        {
            storageReady_ = PersistentSettings.begin();
            nextStorageRetry_ = NightMare::Platform::monotonicMillis() + StorageRetryMs;
            if (storageReady_)
                load();
        }
        return;
    }
    initialized_ = true;
    storageReady_ = PersistentSettings.begin();
    nextStorageRetry_ = NightMare::Platform::monotonicMillis() + StorageRetryMs;
    if (storageReady_)
        load();
}

bool Scheduler::begin(SchedulerRunMode mode)
{
    JobGuard guard;
    ensureInitialized();
    if (modeFixed_)
    {
        if (mode != mode_)
        {
            LOG_ERROR("Scheduler", "Already running in %s mode; refusing to switch",
                      mode_ == SchedulerRunMode::TASK ? "TASK" : "MANUAL");
            return false;
        }
        return mode_ == SchedulerRunMode::MANUAL || startTask();
    }
    // Only a mode that actually started is fixed, so a failed task creation
    // can be retried or replaced by MANUAL.
    if (mode == SchedulerRunMode::TASK && !startTask())
        return false;
    mode_ = mode;
    modeFixed_ = true;
    return true;
}

bool Scheduler::startTask(uint8_t priority, uint32_t stackSize)
{
    if (schedulerTask_ != nullptr)
        return true;
    if (jobMutex() == nullptr || stackSize == 0 || priority >= configMAX_PRIORITIES)
        return false;

    TaskHandle_t handle = nullptr;
    if (NightMare::TaskMemory::create(task, "JobScheduler", stackSize, this, priority, &handle) != pdPASS)
        return false;
    schedulerTask_ = handle;
    return true;
}

void Scheduler::task(void *context)
{
    Scheduler *manager = static_cast<Scheduler *>(context);
    const TickType_t interval = pdMS_TO_TICKS(SchedulerPollMs) > 0
                                    ? pdMS_TO_TICKS(SchedulerPollMs)
                                    : 1;
    for (;;)
    {
        manager->tick();
        vTaskDelay(interval);
    }
}

bool Scheduler::persists(const Job &job)
{
    // Only what can be executed from text after a reboot.
    return job.active && job.clock == SchedulerClock::Wall && job.callback == nullptr;
}

int32_t Scheduler::add(SchedulerJobScope scope, const std::string &label, const std::string &command,
                       SchedulerClock clock, uint32_t due, uint32_t interval,
                       SchedulerCallback callback)
{
    JobGuard guard;
    ensureInitialized();
    const bool hasCommand = command.length() != 0;
    const bool hasCallback = callback != nullptr;
    if (hasCommand == hasCallback)
        return -1; // Exactly one execution target.
    if (label.length() == 0 || label.length() > MaxLabelLength ||
        command.length() > NM_MAX_MESSAGE_LEN)
        return -1;
    const bool persisted = clock == SchedulerClock::Wall && hasCommand;
    if (persisted && !storageReady_)
        return -1;
    if (nextId_ == 0 || nextId_ > INT32_MAX)
        return -1;

    // Unique within the scope only, so a user job can never block a framework one.
    for (const Job &job : jobs_)
        if (job.active && job.scope == scope && job.label == label)
            return -1;

    for (Job &job : jobs_)
    {
        if (job.active)
            continue;
        job.active = true;
        job.id = nextId_++;
        job.scope = scope;
        job.label = label;
        job.command = command;
        job.callback = callback;
        job.clock = clock;
        job.due = due;
        job.interval = interval;
        if (persisted && !save())
        {
            job = Job{};
            --nextId_;
            return -1;
        }
        return static_cast<int32_t>(job.id);
    }
    return -1;
}

int32_t Scheduler::scheduleAtWall(SchedulerJobScope scope, const std::string &label,
                                  const std::string &command, SchedulerCallback callback,
                                  uint32_t epochSeconds)
{
    if (epochSeconds == 0)
        return -1;
    return add(scope, label, command, SchedulerClock::Wall, epochSeconds, 0, callback);
}

int32_t Scheduler::scheduleAfter(SchedulerJobScope scope, const std::string &label,
                                 const std::string &command, SchedulerCallback callback,
                                 uint32_t delayMs)
{
    JobGuard guard;
    if (delayMs > MaxInterval)
        return -1;
    return add(scope, label, command, SchedulerClock::Monotonic, NightMare::Platform::monotonicMillis() + delayMs, 0, callback);
}

int32_t Scheduler::scheduleEveryWall(SchedulerJobScope scope, const std::string &label,
                                     const std::string &command, SchedulerCallback callback,
                                     uint32_t intervalSeconds)
{
    JobGuard guard;
    if (intervalSeconds == 0 || intervalSeconds > MaxInterval)
        return -1;
    ensureInitialized();
    // A zero due time starts the interval when the wall clock first becomes valid.
    const uint32_t due = wallTimeReady() ? NightMare::Time::now() + intervalSeconds : 0;
    return add(scope, label, command, SchedulerClock::Wall, due, intervalSeconds, callback);
}

int32_t Scheduler::scheduleEveryMonotonic(SchedulerJobScope scope, const std::string &label,
                                          const std::string &command, SchedulerCallback callback,
                                          uint32_t intervalMs)
{
    JobGuard guard;
    if (intervalMs == 0 || intervalMs > MaxInterval)
        return -1;
    return add(scope, label, command, SchedulerClock::Monotonic, NightMare::Platform::monotonicMillis() + intervalMs,
               intervalMs, callback);
}

int32_t Scheduler::atWall(const std::string &label, const std::string &command, uint32_t epochSeconds,
                          SchedulerJobScope scope)
{
    return scheduleAtWall(scope, label, command, nullptr, epochSeconds);
}

int32_t Scheduler::atWall(const std::string &label, SchedulerCallback callback, uint32_t epochSeconds)
{
    return scheduleAtWall(SchedulerJobScope::MANAGED, label, std::string(), callback, epochSeconds);
}

int32_t Scheduler::after(const std::string &label, const std::string &command, uint32_t delayMs,
                         SchedulerJobScope scope)
{
    return scheduleAfter(scope, label, command, nullptr, delayMs);
}

int32_t Scheduler::after(const std::string &label, SchedulerCallback callback, uint32_t delayMs)
{
    return scheduleAfter(SchedulerJobScope::MANAGED, label, std::string(), callback, delayMs);
}

int32_t Scheduler::everyWall(const std::string &label, const std::string &command, uint32_t intervalSeconds,
                             SchedulerJobScope scope)
{
    return scheduleEveryWall(scope, label, command, nullptr, intervalSeconds);
}

int32_t Scheduler::everyWall(const std::string &label, SchedulerCallback callback, uint32_t intervalSeconds)
{
    return scheduleEveryWall(SchedulerJobScope::MANAGED, label, std::string(), callback,
                             intervalSeconds);
}

int32_t Scheduler::everyMonotonic(const std::string &label, const std::string &command, uint32_t intervalMs,
                                  SchedulerJobScope scope)
{
    return scheduleEveryMonotonic(scope, label, command, nullptr, intervalMs);
}

int32_t Scheduler::everyMonotonic(const std::string &label, SchedulerCallback callback, uint32_t intervalMs)
{
    return scheduleEveryMonotonic(SchedulerJobScope::MANAGED, label, std::string(), callback,
                                  intervalMs);
}

int32_t Scheduler::timer(const std::string &label, SchedulerCallback callback, uint32_t intervalMs)
{
    return everyMonotonic(label, callback, intervalMs);
}

int32_t Scheduler::setTimeout(SchedulerCallback callback, uint32_t delayMs)
{
    JobGuard guard;
    return after(std::string("Timeout_") + std::to_string(nextTimeoutId_++), callback, delayMs);
}

bool Scheduler::removeJob(Job &job)
{
    const bool persisted = persists(job);
    const Job previous = job;
    job = Job{};
    if (persisted && !save())
    {
        job = previous;
        return false;
    }
    return true;
}

bool Scheduler::remove(const std::string &label, SchedulerJobScope scope)
{
    JobGuard guard;
    ensureInitialized();
    for (Job &job : jobs_)
        if (job.active && job.scope == scope && job.label == label)
            return removeJob(job);
    return false;
}

bool Scheduler::remove(uint32_t id, SchedulerJobScope scope)
{
    JobGuard guard;
    ensureInitialized();
    for (Job &job : jobs_)
        if (job.active && job.scope == scope && job.id == id)
            return removeJob(job);
    return false;
}

bool Scheduler::clear(SchedulerJobScope scope)
{
    JobGuard guard;
    ensureInitialized();
    // The file is rewritten without this scope first and memory follows only
    // if that worked, so a failure leaves both exactly as they were. Nothing
    // persisted in this scope means there is nothing to write.
    bool persistedInScope = false;
    for (const Job &job : jobs_)
        persistedInScope |= persists(job) && job.scope == scope;
    if (persistedInScope && !writeJobs(&scope))
        return false;
    for (Job &job : jobs_)
        if (job.active && job.scope == scope)
            job = Job{};
    return true;
}

std::string Scheduler::list(SchedulerJobScope scope)
{
    JobGuard guard;
    ensureInitialized();

    JsonDocument doc;
    JsonArray array = doc["jobs"].to<JsonArray>();
    uint8_t count = 0;
    for (const Job &job : jobs_)
    {
        if (!job.active || job.scope != scope)
            continue;
        ++count;
        JsonObject item = array.add<JsonObject>();
        item["id"] = job.id;
        item["label"] = job.label;
        item["clock"] = job.clock == SchedulerClock::Wall ? "wall" : "monotonic";
        item["due"] = job.due;
        item["interval"] = job.interval;
        item["repeat"] = job.interval != 0;
        // A callback's address means nothing to a reader, so only its kind is shown.
        if (job.callback != nullptr)
            item["target"] = "callback";
        else
        {
            item["target"] = "command";
            item["command"] = job.command;
        }
    }
    doc["count"] = count;
    const bool wallReady = wallTimeReady();
    doc["wallReady"] = wallReady;
    doc["wallNow"] = wallReady ? NightMare::Time::now() : 0;
    doc["monotonicMs"] = NightMare::Platform::monotonicMillis();
    // No overflow check: an ArduinoJson 7 document has no capacity, and this one
    // is bounded by MaxJobs either way.
    std::string output;
    serializeJson(doc, output);
    return output;
}

void Scheduler::tick()
{
    JobGuard guard;
    if (dispatching_)
        return;
    ensureInitialized();

    dispatching_ = true;
    const uint32_t monotonicNow = NightMare::Platform::monotonicMillis();
    const bool wallReady = wallTimeReady();
    const uint32_t wallNow = wallReady ? NightMare::Time::now() : 0;
    const uint32_t lastExistingId = nextId_ - 1;
    for (Job &job : jobs_)
    {
        if (!job.active || job.id > lastExistingId)
            continue;

        if (job.clock == SchedulerClock::Wall)
        {
            if (!wallReady)
                continue;
            if (job.due == 0 && job.interval != 0)
            {
                job.due = wallNow + job.interval;
                continue;
            }
            if (wallNow < job.due)
                continue;
        }
        else if (static_cast<int32_t>(monotonicNow - job.due) < 0)
        {
            continue;
        }

        const bool persistRemoval = persists(job) && job.interval == 0;
        const Job previous = job;
        if (job.interval == 0)
            job = Job{};
        else if (job.clock == SchedulerClock::Wall)
            job.due = wallNow + job.interval;
        else
            job.due = monotonicNow + job.interval;

        if (persistRemoval && !save())
        {
            job = previous;
            continue;
        }

        // The live slot may already be empty (a one-shot), and the job may
        // remove or replace itself while unlocked, so only the copy is used.
        guard.unlock();
        if (previous.callback != nullptr)
            previous.callback();
        else
            handleNightMareCommand(previous.command,
                                   NightmareContext(NM_CMD_SRC_JOB, std::to_string(previous.id)));
        guard.lock();
    }
    dispatching_ = false;
}

bool Scheduler::save()
{
    return writeJobs(nullptr);
}

bool Scheduler::writeJobs(const SchedulerJobScope *omit)
{
    if (!storageReady_)
        return false;

    JsonDocument doc;
    JsonArray array = doc["jobs"].to<JsonArray>();
    for (const Job &job : jobs_)
    {
        if (!persists(job) || (omit != nullptr && job.scope == *omit))
            continue;
        JsonObject item = array.add<JsonObject>();
        item["id"] = job.id;
        item["scope"] = scopeName(job.scope);
        item["label"] = job.label;
        item["command"] = job.command;
        item["due"] = job.due;
        item["interval"] = job.interval;
    }
    // Bounded by MaxJobs, and an ArduinoJson 7 document cannot overflow.
    std::string encoded;
    const size_t written = serializeJson(doc, encoded);
    return written != 0 && NightMare::Storage::write(JobsFile, encoded);
}

bool Scheduler::load()
{
    // No file simply means no persisted jobs.
    if (!NightMare::Storage::exists(JobsFile))
        return true;
    std::string file;
    if (!NightMare::Storage::read(JobsFile, file, SIZE_MAX))
        return false;
    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, file);
    if (error)
        return false;

    for (JsonObject item : doc["jobs"].as<JsonArray>())
    {
        // An entry without a valid scope is not read: there is no older format to honour.
        SchedulerJobScope scope;
        if (!parseScope(item["scope"].as<std::string>(), scope))
            continue;
        std::string label = item["label"].as<std::string>();
        std::string command = item["command"].as<std::string>();
        uint32_t due = item["due"] | 0UL;
        uint32_t interval = item["interval"] | 0UL;
        uint32_t id = item["id"] | 0UL;
        if (label.length() == 0 || label.length() > MaxLabelLength ||
            command.length() == 0 || command.length() > NM_MAX_MESSAGE_LEN ||
            (due == 0 && interval == 0))
            continue;
        bool duplicateLabel = false;
        bool duplicateId = false;
        for (const Job &job : jobs_)
        {
            duplicateLabel |= job.active && job.scope == scope && job.label == label;
            duplicateId |= job.active && job.id == id;
        }
        if (duplicateLabel)
            continue;
        if (id == 0 || id > INT32_MAX || duplicateId)
            id = nextId_;
        if (id == 0 || id > INT32_MAX)
            continue;
        for (Job &job : jobs_)
        {
            if (job.active)
                continue;
            job.active = true;
            job.id = id;
            job.scope = scope;
            job.label = label;
            job.command = command;
            job.clock = SchedulerClock::Wall;
            job.due = due;
            job.interval = interval;
            if (nextId_ <= id)
                nextId_ = id + 1;
            break;
        }
    }
    return true;
}
#endif // NM_ENABLE_SCHEDULER
