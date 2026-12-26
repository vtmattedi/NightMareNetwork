// Hosted nodes against the spec: HOST-1..8, BRIDGE-2, SET, INV, EVT, TGT-2, TEL-2.
#include <ArduinoJson.h>
#include <Gateway/HostedNodes.h>
#include <cstdio>
#include <map>

using namespace NightMare;

static int checks = 0, failures = 0;
#define CHECK(c)                                            \
    do                                                      \
    {                                                       \
        ++checks;                                           \
        if (!(c))                                           \
        {                                                   \
            ++failures;                                     \
            printf("FAIL line %d: %s\n", __LINE__, #c);     \
        }                                                   \
    } while (0)

static std::map<std::string, std::string> kept; // what a broker would hold
static std::vector<std::string> sent, dropped;
static std::vector<std::string> sets, invokes;
static const std::string Bulb = "zb-00158d0001a2b3c4";
static const std::string Set = Bulb + "/resource/light:power/set";

static JsonDocument json(const std::string &topic)
{
    JsonDocument doc;
    CHECK(!deserializeJson(doc, kept[topic]));
    return doc;
}

static HostedNodes::Description bulb()
{
    HostedNodes::Description d;
    d.address = Bulb;
    d.transport = "ZIGBEE";
    d.name = "Hall \"lamp\"";
    d.types = {"light"};
    d.vendor = "IKEA";
    d.model = "TRADFRI";
    d.resources = {{"light:power", HostedNodes::Kind::VALUE, NetValueType::BOOLEAN, true, {}},
                   {"light:brightness", HostedNodes::Kind::VALUE, NetValueType::INTEGER, true, {}},
                   {"sensor:temperature", HostedNodes::Kind::VALUE, NetValueType::FLOAT, false, {}},
                   {"button:pressed", HostedNodes::Kind::EVENT, NetValueType::STRING, false, {}},
                   {"light:blink", HostedNodes::Kind::ACTION, NetValueType::STRING, false, {{"times", NetValueType::INTEGER, true}}}};
    return d;
}

int main()
{
    HostedNodes::Output out;
    out.host = "zigbee";
    out.publish = [](const std::string &t, const std::string &p, bool retained) {
        sent.push_back(t);
        if (retained && p.empty()) kept.erase(t);
        else if (retained) kept[t] = p;
    };
    out.forget = [](const std::string &t) { dropped.push_back(t); };
    HostedNodes::begin(out);
    HostedNodes::onSet([](const std::string &a, const std::string &r, const std::string &v) { sets.push_back(a + " " + r + "=" + v); });
    HostedNodes::onInvoke([](const std::string &a, const std::string &r, const std::string &v) { invokes.push_back(a + " " + r + "=" + v); });

    HostedNodes::Description bad = bulb();
    bad.address = "all";
    CHECK(!HostedNodes::add(bad));
    bad = bulb();
    bad.resources[0].name = "a/b";
    CHECK(!HostedNodes::add(bad));

    // Silent until something is known about the device.
    CHECK(HostedNodes::add(bulb()));
    CHECK(sent.empty());
    CHECK(HostedNodes::handleMessage(Set, "1", false));
    CHECK(sets.empty());

    // The first report brings the whole node up.
    CHECK(HostedNodes::setValue(Bulb, "light:power", "1"));
    CHECK(kept.size() == 4);
    JsonDocument status = json(Bulb + "/status");
    CHECK(status["online"] == true && status["host"] == "zigbee" && status["address"] == Bulb);
    CHECK(status["via"]["transport"] == "ZIGBEE" && status["via"]["gateway"] == "zigbee");
    CHECK(status["types"][0] == "light" && status["name"] == "Hall \"lamp\"");
    CHECK(status["software"].isNull() && status["target"].isNull());
    JsonDocument info = json(Bulb + "/info");
    CHECK(info["represents"]["vendor"] == "IKEA" && info["hardware"].isNull() && info["build"].isNull());
    CHECK(kept[Bulb + "/resource/light:power/state"] == "true");

    JsonDocument manifest;
    CHECK(!deserializeMsgPack(manifest, kept[Bulb + "/manifest/msgpack"]));
    std::string text;
    serializeJson(manifest, text);
    CHECK(text == "[3,6,[[0,\"light:power\",1,1,null,0],[0,\"light:brightness\",1,2,null,0],"
                  "[0,\"sensor:temperature\",0,3,null,0],[2,\"button:pressed\",0],"
                  "[1,\"light:blink\",[[\"times\",2,true]]]]]");

    // Only changes are published.
    sent.clear();
    HostedNodes::setValue(Bulb, "light:power", "true");
    CHECK(sent.empty());
    CHECK(!HostedNodes::setValue(Bulb, "light:brightness", "bright"));
    CHECK(HostedNodes::setValue(Bulb, "sensor:temperature", "21.50"));
    CHECK(kept[Bulb + "/resource/sensor:temperature/state"] == "21.5");

    // Requests.
    CHECK(HostedNodes::handleMessage(Set, "0", false));
    CHECK(sets.size() == 1 && sets[0] == Bulb + " light:power=false");
    CHECK(kept[Bulb + "/resource/light:power/state"] == "true"); // until the device has it
    CHECK(HostedNodes::handleMessage(Set, "0", true));           // SET-1
    CHECK(HostedNodes::handleMessage(Set, "maybe", false));      // SET-3
    CHECK(HostedNodes::handleMessage(Set, "", false));
    CHECK(HostedNodes::handleMessage(Bulb + "/resource/sensor:temperature/set", "5", false)); // SET-2
    CHECK(HostedNodes::handleMessage(Bulb + "/resource/nothing/set", "5", false));
    CHECK(sets.size() == 1);
    HostedNodes::handleMessage(Bulb + "/resource/light:blink/invoke", "{\"times\":2}", false);
    HostedNodes::handleMessage(Bulb + "/resource/light:blink/invoke", "", true); // INV-1
    HostedNodes::handleMessage(Bulb + "/resource/light:blink/invoke", std::string(2049, ' '), false); // INV-2
    HostedNodes::handleMessage(Bulb + "/resource/light:power/invoke", "", false);
    CHECK(invokes.size() == 1);
    CHECK(!HostedNodes::handleMessage("sherlock/resource/led:power/set", "1", false));
    CHECK(!HostedNodes::handleMessage(Bulb + "/resource/light:power/state", "true", true));

    // Events are not kept, and two alike are two.
    sent.clear();
    CHECK(HostedNodes::emit(Bulb, "button:pressed", "single") && HostedNodes::emit(Bulb, "button:pressed", "single"));
    CHECK(sent.size() == 2 && kept.count(Bulb + "/resource/button:pressed/event") == 0);

    // Unreachable: offline, and nothing is sent to it.
    HostedNodes::lost(Bulb);
    CHECK(json(Bulb + "/status")["online"] == false);
    HostedNodes::handleMessage(Set, "0", false);
    CHECK(sets.size() == 1);
    HostedNodes::heard(Bulb);
    CHECK(json(Bulb + "/status")["online"] == true);

    // A resource that goes away takes its state with it.
    HostedNodes::Description smaller = bulb();
    smaller.resources.erase(smaller.resources.begin() + 2);
    CHECK(HostedNodes::add(smaller));
    CHECK(kept.count(Bulb + "/resource/sensor:temperature/state") == 0);
    CHECK(kept.count(Bulb + "/resource/light:power/state") == 1);

    // Our own status changes nothing; another host's silences us (HOST-8).
    CHECK(!HostedNodes::handleMessage(Bulb + "/status", kept[Bulb + "/status"], true));
    CHECK(HostedNodes::speaksFor(Bulb + "/status"));
    CHECK(!HostedNodes::handleMessage(Bulb + "/status", "{\"online\":true,\"host\":\"zigbee-2\"}", true));
    CHECK(!HostedNodes::speaksFor(Bulb + "/status"));
    CHECK(dropped.size() == 4);
    sent.clear();
    HostedNodes::lost(Bulb);
    CHECK(!HostedNodes::handleMessage(Set, "0", false));
    CHECK(sent.empty() && sets.size() == 1);
    // The device talks to us again: ours, with everything published anew (HOST-7).
    HostedNodes::setValue(Bulb, "light:power", "0");
    CHECK(json(Bulb + "/status")["host"] == "zigbee" && kept[Bulb + "/resource/light:power/state"] == "false");
    CHECK(sent.size() >= 4);

    // Removed: nothing of it is left (HOST-5), and nothing was telemetry (TEL-2).
    for (const std::string &t : sent)
        CHECK(t.find("telemetry") == std::string::npos);
    CHECK(HostedNodes::remove(Bulb));
    CHECK(kept.empty());
    CHECK(!HostedNodes::exists(Bulb) && !HostedNodes::remove(Bulb));

    // Given away before it is removed: the other host's topics stay.
    HostedNodes::add(bulb());
    HostedNodes::handleMessage(Bulb + "/status", "{\"online\":true,\"host\":\"zigbee-2\"}", true);
    sent.clear();
    HostedNodes::remove(Bulb);
    CHECK(sent.empty());

    printf("hosted nodes: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
