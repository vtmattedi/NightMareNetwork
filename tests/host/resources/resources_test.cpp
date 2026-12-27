// What set and invoke answer, what a command target's status does to them, and HELP.
#include <Core/CommandHelp.h>
#include <Core/DeviceIdentity.h>
#include <Core/ResourcesManager.h>
#include <Core/StateStore.h>
#include <Core/Storage.h>
#include <Core/SubscriptionPlan.h>
#include <Core/TopicFilter.h>
#include <algorithm>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

// --- what the library takes from the platform ----------------------------------
static int64_t gMicros = 0;
int64_t esp_timer_get_time() { return gMicros; }

DeviceIdentity gDeviceIdentity;
const std::string &DeviceIdentity::getDeviceName()
{
    static const std::string name = "Board";
    return name;
}
const std::string &DeviceIdentity::getNamespace()
{
    static const std::string none;
    return none;
}
const std::string &DeviceIdentity::getTopicRoot()
{
    static const std::string root = "nm";
    return root;
}
void DeviceIdentity::lockAddress() {}
bool DeviceIdentity::validDeviceName(const std::string &name)
{
    return !name.empty() && name.find('/') == std::string::npos;
}

namespace NightMare
{
namespace Storage
{
bool mount() { return true; }
bool exists(const std::string &) { return false; }
bool read(const std::string &, std::string &, size_t) { return false; }
bool write(const std::string &, const std::string &, bool) { return true; }
}
}

// --- the connection -------------------------------------------------------------
struct Link : ResourcePublisher, ResourceSubscriber
{
    bool up = true;
    std::vector<std::string> published;
    std::set<std::string> filters;
    bool publish(const std::string &topic, const std::string &, bool) override
    {
        if (up)
            published.push_back(topic);
        return up;
    }
    bool subscribe(const std::string &filter) override
    {
        filters.insert(filter);
        return true;
    }
    bool unsubscribe(const std::string &filter) override
    {
        filters.erase(filter);
        return true;
    }
};

static int gChecks = 0, gFailures = 0;
#define CHECK(expression)                                       \
    do                                                          \
    {                                                           \
        ++gChecks;                                              \
        if (!(expression))                                      \
        {                                                       \
            ++gFailures;                                        \
            std::printf("FAIL line %d: %s\n", __LINE__, #expression); \
        }                                                       \
    } while (0)

// Every declared filter must still be received, whatever the plan is.
static bool allCovered(const std::vector<std::string> &declared, const std::vector<std::string> &plan)
{
    for (const std::string &want : declared)
        if (std::none_of(plan.begin(), plan.end(), [&](const std::string &have) {
                return NightMare::FilterCovers(have, want);
            }))
            return false;
    return true;
}

static void subscriptionChecks()
{
    using namespace NightMare;
    CHECK(FilterCovers("+/status", "ac/status"));
    CHECK(!FilterCovers("ac/status", "+/status"));
    CHECK(FilterCovers("a/#", "a"));
    CHECK(FilterCovers("#", "+/resource/+/state"));
    CHECK(!FilterCovers("a/+", "a/#"));

    std::vector<std::string> declared = {"+/status", "ac/status", "Board/console/in"};
    for (int owner = 0; owner < 4; ++owner)
        for (int value = 0; value < 10; ++value)
            declared.push_back("o" + std::to_string(owner) + "/resource/v" + std::to_string(value) + "/state");

    // Room enough: only what is already covered goes.
    CHECK(PlanSubscriptions(declared, 128).size() == 42);
    CHECK(PlanSubscriptions(declared, 0).size() == 42);
    // Owner by owner, and no further than needed.
    std::vector<std::string> plan = PlanSubscriptions(declared, 32);
    CHECK(plan.size() <= 32 && allCovered(declared, plan));
    CHECK(std::count(plan.begin(), plan.end(), "+/resource/+/state") == 0);
    CHECK(plan.size() == 24); // two owners merged
    // Across owners.
    plan = PlanSubscriptions(declared, 4);
    CHECK(plan.size() == 3 && allCovered(declared, plan));
    CHECK(std::count(plan.begin(), plan.end(), "+/resource/+/state") == 1);
    // Everything.
    plan = PlanSubscriptions(declared, 2);
    CHECK(plan.size() == 1 && plan[0] == "#");

    // A gateway that keeps 32: the first refusal brings the limit down, and
    // applying the changes in order never goes over it.
    SubscriptionSync sync(128);
    std::vector<std::string> gateway;
    std::vector<std::string> many = declared;
    for (int value = 0; value < 30; ++value)
        many.push_back("x/resource/v" + std::to_string(value) + "/state");
    const auto apply = [&](const std::vector<SubscriptionSync::Change> &changes, std::vector<std::string> &refused) {
        for (const auto &change : changes)
        {
            const auto it = std::find(gateway.begin(), gateway.end(), change.filter);
            if (!change.subscribe)
            {
                if (it != gateway.end())
                    gateway.erase(it);
            }
            else if (it == gateway.end())
            {
                if (gateway.size() < 32)
                    gateway.push_back(change.filter);
                else
                    refused.push_back(change.filter);
            }
        }
    };
    // Refusals come back one at a time, each followed by what it calls for.
    std::vector<std::string> refused;
    apply(sync.update(many), refused);
    CHECK(!refused.empty());
    for (size_t i = 0; i < refused.size() && i < 500; ++i)
        if (sync.refused(refused[i]))
            apply(sync.update(many), refused);
    CHECK(refused.size() < 500);
    CHECK(sync.limit() == 32 && gateway.size() <= 32 && !sync.takesEverything());
    CHECK(allCovered(many, gateway));

    // Asking for something a held filter covers sends that filter again.
    const std::string late = "late/status";
    many.push_back(late);
    const auto changes = sync.update(many, &late);
    CHECK(changes.size() == 1 && changes[0].subscribe && changes[0].filter == "+/status");
}

int main()
{
    subscriptionChecks();
    static Link link;
    static RemoteAction pump{"pump", NetDeviceIdentity("Garden")};
    static RemoteState<bool> light{"light", NetDeviceIdentity("Garden")};
    static RemoteSensor<int> level{"level", NetDeviceIdentity("Tank")};
    static RemoteAction loose{"loose"};

    CHECK(pump.invoke().code == SendCode::NotBound);

    PersistentSettings.begin();
    gResourcesManager.setSubscriber(&link);
    gResourcesManager.setPublisher(&link);
    CHECK(gResourcesManager.bindResource(&pump));
    CHECK(gResourcesManager.bindResource(&light));
    CHECK(gResourcesManager.bindResource(&level));
    CHECK(gResourcesManager.bindResource(&loose));

    // Only what can be commanded is followed.
    CHECK(link.filters.count("Garden/status") == 1);
    CHECK(link.filters.count("Tank/status") == 0);
    CHECK(gResourcesManager.needsSubscription("Garden/status"));

    // Nothing known yet, so it is sent.
    CHECK(pump.invoke().code == SendCode::Sent);
    CHECK(link.published.back() == "Garden/resource/pump/invoke");
    CHECK(loose.invoke().code == SendCode::NotBound);
    CHECK(pump.invoke(std::string(2049, 'x')).code == SendCode::BadSize);

    // Code that only wants yes or no keeps working.
    const bool plain = pump.invoke();
    CHECK(plain);
    CHECK(light.setValue(true));

    link.up = false;
    CHECK(pump.invoke().code == SendCode::NotConnected);
    CHECK(light.setValue(false).code == SendCode::NotConnected);
    link.up = true;

    // The status is read but left for the application.
    CHECK(!gResourcesManager.handleIngressMessage("Garden/status", "{\"online\":false}", true));
    const size_t sent = link.published.size();
    CHECK(pump.invoke().code == SendCode::Offline);
    CHECK(light.setValue(true).code == SendCode::Offline);
    CHECK(link.published.size() == sent);
    CHECK(!pump.invoke());

    const ActionResult console = gResourcesManager.executeCommand(" pump invoke");
    CHECK(!console.success && console.result == "Not sent: offline");

    gResourcesManager.handleIngressMessage("Garden/status", "{\"online\":true}", true);
    CHECK(pump.invoke().code == SendCode::Sent);

    // Asleep, then overdue by a whole period (SLEEP-4).
    gResourcesManager.handleIngressMessage("Garden/status",
                                           "{\"online\":true,\"asleep\":{\"ttl_s\":60}}", true);
    CHECK(pump.invoke().code == SendCode::Asleep);
    gMicros += 121 * 1000000LL;
    CHECK(pump.invoke().code == SendCode::Offline);

    // A gateway's old Last Will does not take down its new run (GW-2).
    gResourcesManager.handleIngressMessage("Garden/status",
                                           "{\"online\":true,\"generation\":\"b\"}", true);
    gResourcesManager.handleIngressMessage("Garden/status",
                                           "{\"online\":false,\"generation\":\"a\"}", true);
    CHECK(pump.invoke().code == SendCode::Sent);
    gResourcesManager.handleIngressMessage("Garden/status",
                                           "{\"online\":false,\"generation\":\"b\"}", true);
    CHECK(pump.invoke().code == SendCode::Offline);

    // A cleared status says nothing, and neither does one from before a reconnect.
    gResourcesManager.handleIngressMessage("Garden/status", "", true);
    CHECK(pump.invoke().code == SendCode::Sent);
    gResourcesManager.handleIngressMessage("Garden/status", "{\"online\":false}", true);
    gResourcesManager.subscribeAll();
    CHECK(pump.invoke().code == SendCode::Sent);

    // The status is let go with the last resource that commands its owner.
    CHECK(light.setSource("Porch", "light"));
    CHECK(link.filters.count("Garden/status") == 1);
    CHECK(link.filters.count("Porch/status") == 1);
    gResourcesManager.unbindResource(&pump);
    CHECK(link.filters.count("Garden/status") == 0);
    CHECK(light.setSource("Garden", "light"));
    CHECK(link.filters.count("Porch/status") == 0);
    CHECK(link.filters.count("Garden/status") == 1);

    // HELP lists the build's commands, then the application's.
    CHECK(addCommandHelp("PUMP ON|OFF", "Runs the pump"));
    CHECK(!addCommandHelp("PUMP ON|OFF"));
    CHECK(!addCommandHelp(""));
    const std::string help = commandHelpText();
    CHECK(help.rfind("HELP\n", 0) == 0);
    CHECK(help.find("\nPING\n") != std::string::npos);
    CHECK(help.find("\nPUMP ON|OFF - Runs the pump") != std::string::npos);

    std::printf("%d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
