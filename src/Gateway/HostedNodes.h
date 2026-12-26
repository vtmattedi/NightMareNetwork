#pragma once
#include <NightMare/Features.h>
#if NM_ENABLE_HOSTED_NODES
#include <Core/NetCodec.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Nodes this program publishes for devices that cannot speak for themselves: a
// Zigbee bulb, a BLE sensor (spec HOST-1..8, BRIDGE-2, TGT-2, TEL-2).
//
// Everything here runs in the gateway tick, like Resources. A node is silent
// until heard() or lost() says something is known about the real device, so a
// restart neither claims a device that has moved to another host nor shows a
// sleepy sensor as offline before it had a chance to report.
namespace NightMare
{
namespace HostedNodes
{
enum class Kind : uint8_t
{
    VALUE = 0,
    ACTION = 1,
    EVENT = 2,
};

struct Argument
{
    std::string name;
    NetValueType type = NetValueType::STRING;
    bool required = false;
};

struct Resource
{
    std::string name; // "light:power"
    Kind kind = Kind::VALUE;
    NetValueType type = NetValueType::BOOLEAN; // of a value or an event
    bool writable = false;                     // values only
    std::vector<Argument> arguments;           // actions only
};

struct Description
{
    std::string address;   // <protocol>-<hardware id>: "zb-00158d0001a2b3c4"
    std::string transport; // "ZIGBEE"; goes in via.transport
    std::string name;      // label for people, may be empty
    std::vector<std::string> types;
    // The real device, for info.represents. All optional.
    std::string vendor;
    std::string model;
    std::string firmware;
    std::vector<Resource> resources;
};

// Adds a node, or replaces its description. Retained state of resources it no
// longer has is cleared. False when a name is not valid.
bool add(const Description &description);
// The device is gone for good: its retained topics are cleared.
bool remove(const std::string &address);
bool exists(const std::string &address);

// Something arrived from the device, so it is reachable and it is ours.
void heard(const std::string &address);
// The device cannot be reached.
void lost(const std::string &address);

// A new value, as text. Published only when it changed. Implies heard().
bool setValue(const std::string &address, const std::string &resource, const std::string &text);
bool setUnavailable(const std::string &address, const std::string &resource);
bool emit(const std::string &address, const std::string &resource, const std::string &text);

// A valid request for a reachable node, the value in its written form. Send it
// to the device; publish the new state with setValue() once the device has it.
using SetHandler = std::function<void(const std::string &address, const std::string &resource, const std::string &text)>;
using InvokeHandler = std::function<void(const std::string &address, const std::string &action, const std::string &payload)>;
void onSet(SetHandler handler);
void onInvoke(InvokeHandler handler);

// --- For the gateway -------------------------------------------------------------

// Every message that reaches the gateway. True when it was a request to a node
// hosted here, which then goes no further.
bool handleMessage(const std::string &topic, const std::string &payload, bool retained);
// True while this program speaks for the node the topic belongs to.
bool speaksFor(const std::string &topic);

struct Output
{
    std::function<void(const std::string &topic, const std::string &payload, bool retained)> publish;
    // Drops the kept copy without telling anyone.
    std::function<void(const std::string &topic)> forget;
    std::string host; // this node's address
};
void begin(const Output &output);
}
}
#endif // NM_ENABLE_HOSTED_NODES
