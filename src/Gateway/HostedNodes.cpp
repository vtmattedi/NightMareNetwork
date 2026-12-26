#include "HostedNodes.h"
#if NM_ENABLE_HOSTED_NODES

#include <ArduinoJson.h>
#include <Core/Logs.h>
#include <map>

namespace NightMare
{
namespace HostedNodes
{
namespace
{
constexpr const char *TAG = "hosted";
constexpr size_t MaxPayload = 2048;
constexpr size_t MaxManifest = 16384;
constexpr size_t MaxResources = 100;
constexpr uint8_t ManifestEncoding = 3;
constexpr uint8_t ManifestDocument = 6;

enum class Voice : uint8_t
{
    WAITING,  // nothing is known about the device since this program started
    SPEAKING, // published by us
    GIVEN,    // another host publishes it
};

struct Value
{
    std::string text;
    bool available = false;
};

struct Node
{
    Description description;
    std::map<std::string, Value> values;
    Voice voice = Voice::WAITING;
    bool online = false;
};

std::map<std::string, Node> nodes;
Output output;
SetHandler setHandler;
InvokeHandler invokeHandler;

bool validName(const std::string &name)
{
    if (name.empty() || name.size() > 64)
        return false;
    for (const char c : name)
        if (c == '/' || c == '+' || c == '#' || static_cast<uint8_t>(c) < 0x20)
            return false;
    return true;
}

template <typename T>
bool rewrite(const std::string &text, std::string &out)
{
    T value{};
    if (!NetCodec<T>::decode(text, value))
        return false;
    out = NetCodec<T>::encode(value);
    return true;
}

// The written form of a value (VAL-1), or false when it is not one.
bool canonical(NetValueType type, const std::string &text, std::string &out)
{
    if (text.empty() || text.size() > MaxPayload)
        return false;
    switch (type)
    {
    case NetValueType::BOOLEAN: return rewrite<bool>(text, out);
    case NetValueType::INTEGER: return rewrite<int64_t>(text, out);
    case NetValueType::FLOAT: return rewrite<float>(text, out);
    case NetValueType::TIME: return rewrite<TimeType>(text, out);
    case NetValueType::COLOUR: return rewrite<ColourType>(text, out);
    default: out = text; return true;
    }
}

Node *find(const std::string &address)
{
    const auto found = nodes.find(address);
    return found == nodes.end() ? nullptr : &found->second;
}

const Resource *findResource(const Node &node, const std::string &name)
{
    for (const Resource &resource : node.description.resources)
        if (resource.name == name)
            return &resource;
    return nullptr;
}

std::string topic(const Node &node, const std::string &path)
{
    return node.description.address + "/" + path;
}
std::string stateTopic(const Node &node, const std::string &resource)
{
    return topic(node, "resource/" + resource + "/state");
}

void publish(const std::string &where, const std::string &payload, bool retained = true)
{
    if (output.publish)
        output.publish(where, payload, retained);
}

void publishStatus(const Node &node)
{
    JsonDocument doc;
    doc["address"] = node.description.address;
    if (!node.description.name.empty())
        doc["name"] = node.description.name;
    doc["online"] = node.online;
    doc["host"] = output.host;
    JsonObject via = doc["via"].to<JsonObject>();
    via["transport"] = node.description.transport;
    via["gateway"] = output.host;
    JsonArray types = doc["types"].to<JsonArray>();
    for (const std::string &type : node.description.types)
        types.add(type);
    std::string text;
    serializeJson(doc, text);
    publish(topic(node, "status"), text);
}

void publishDescription(const Node &node)
{
    const Description &d = node.description;
    JsonDocument info;
    info["identity"]["address"] = d.address;
    if (!d.name.empty())
        info["identity"]["name"] = d.name;
    if (!d.vendor.empty())
        info["represents"]["vendor"] = d.vendor;
    if (!d.model.empty())
        info["represents"]["model"] = d.model;
    if (!d.firmware.empty())
        info["represents"]["firmware"] = d.firmware;
    std::string text;
    serializeJson(info, text);
    publish(topic(node, "info"), text);

    JsonDocument manifest;
    JsonArray root = manifest.to<JsonArray>();
    root.add(ManifestEncoding);
    root.add(ManifestDocument);
    JsonArray entries = root.add<JsonArray>();
    for (const Resource &resource : d.resources)
    {
        JsonArray entry = entries.add<JsonArray>();
        entry.add(static_cast<uint8_t>(resource.kind));
        entry.add(resource.name);
        if (resource.kind == Kind::VALUE)
        {
            entry.add(resource.writable ? 1 : 0);
            entry.add(static_cast<uint8_t>(resource.type));
            entry.add(nullptr); // depends_on
            entry.add(0);       // advertise_ms: on change only
        }
        else if (resource.kind == Kind::EVENT)
            entry.add(static_cast<uint8_t>(resource.type));
        else
        {
            JsonArray arguments = entry.add<JsonArray>();
            for (const Argument &argument : resource.arguments)
            {
                JsonArray one = arguments.add<JsonArray>();
                one.add(argument.name);
                one.add(static_cast<uint8_t>(argument.type));
                one.add(argument.required);
            }
        }
    }
    std::string packed;
    serializeMsgPack(manifest, packed);
    if (packed.size() > MaxManifest)
        LOG_ERROR(TAG, "The manifest of '%s' is too large", d.address.c_str());
    else
        publish(topic(node, "manifest/msgpack"), packed);
}

void publishEverything(const Node &node)
{
    publishStatus(node);
    publishDescription(node);
    for (const auto &value : node.values)
        if (value.second.available)
            publish(stateTopic(node, value.first), value.second.text);
}

void speak(Node &node, bool online)
{
    const bool started = node.voice == Voice::SPEAKING;
    const bool changed = node.online != online;
    node.voice = Voice::SPEAKING;
    node.online = online;
    if (!started)
        publishEverything(node);
    else if (changed)
        publishStatus(node);
}

// Another host has published this node's status since we did (HOST-8).
void giveUp(Node &node, const std::string &host)
{
    if (node.voice == Voice::SPEAKING && output.forget)
    {
        // Or our copy would be published again on the next connection.
        output.forget(topic(node, "status"));
        output.forget(topic(node, "info"));
        output.forget(topic(node, "manifest/msgpack"));
        for (const auto &value : node.values)
            output.forget(stateTopic(node, value.first));
    }
    if (node.voice != Voice::GIVEN)
        LOG_WARNING(TAG, "'%s' is now published by '%s'", node.description.address.c_str(), host.c_str());
    node.voice = Voice::GIVEN;
}

// "<address>/<path>"
bool split(const std::string &full, std::string &address, std::string &path)
{
    const size_t slash = full.find('/');
    if (slash == std::string::npos || slash == 0)
        return false;
    address = full.substr(0, slash);
    path = full.substr(slash + 1);
    return true;
}

void handleRequest(Node &node, const std::string &name, bool isSet, const std::string &payload, bool retained)
{
    const Resource *resource = findResource(node, name);
    if (retained || resource == nullptr || payload.size() > MaxPayload || !node.online ||
        resource->kind != (isSet ? Kind::VALUE : Kind::ACTION))
        return;
    if (!isSet)
    {
        if (invokeHandler)
            invokeHandler(node.description.address, name, payload);
        return;
    }
    std::string text;
    if (resource->writable && setHandler && canonical(resource->type, payload, text))
        setHandler(node.description.address, name, text);
}
}

void begin(const Output &newOutput)
{
    output = newOutput;
    for (auto &entry : nodes)
        if (entry.second.voice == Voice::SPEAKING)
            publishEverything(entry.second);
}

bool add(const Description &description)
{
    if (!validName(description.address) || description.address == "all" ||
        description.resources.size() > MaxResources)
        return false;
    for (const Resource &resource : description.resources)
    {
        if (!validName(resource.name))
            return false;
        for (const Argument &argument : resource.arguments)
            if (!validName(argument.name))
                return false;
    }
    Node &node = nodes[description.address];
    node.description = description;
    for (auto value = node.values.begin(); value != node.values.end();)
    {
        const Resource *resource = findResource(node, value->first);
        std::string text;
        if (resource != nullptr && resource->kind == Kind::VALUE &&
            (!value->second.available || canonical(resource->type, value->second.text, text)))
        {
            ++value;
            continue;
        }
        if (node.voice == Voice::SPEAKING)
            publish(stateTopic(node, value->first), "");
        value = node.values.erase(value);
    }
    if (node.voice == Voice::SPEAKING)
    {
        publishStatus(node);
        publishDescription(node);
    }
    return true;
}

bool remove(const std::string &address)
{
    const auto found = nodes.find(address);
    if (found == nodes.end())
        return false;
    const Node &node = found->second;
    // What another host publishes is not ours to clear.
    if (node.voice != Voice::GIVEN)
    {
        for (const Resource &resource : node.description.resources)
            if (resource.kind == Kind::VALUE)
                publish(stateTopic(node, resource.name), "");
        publish(topic(node, "manifest/msgpack"), "");
        publish(topic(node, "info"), "");
        publish(topic(node, "status"), "");
    }
    nodes.erase(found);
    return true;
}

bool exists(const std::string &address) { return find(address) != nullptr; }

void heard(const std::string &address)
{
    if (Node *node = find(address))
        speak(*node, true);
}

void lost(const std::string &address)
{
    Node *node = find(address);
    if (node != nullptr && node->voice != Voice::GIVEN)
        speak(*node, false);
}

bool setValue(const std::string &address, const std::string &name, const std::string &text)
{
    Node *node = find(address);
    const Resource *resource = node == nullptr ? nullptr : findResource(*node, name);
    std::string written;
    if (resource == nullptr || resource->kind != Kind::VALUE || !canonical(resource->type, text, written))
        return false;
    Value &value = node->values[name];
    const bool changed = !value.available || value.text != written;
    value.text = written;
    value.available = true;
    const bool speaking = node->voice == Voice::SPEAKING;
    speak(*node, true); // publishes every value when it starts
    if (speaking && changed)
        publish(stateTopic(*node, name), written);
    return true;
}

bool setUnavailable(const std::string &address, const std::string &name)
{
    Node *node = find(address);
    const Resource *resource = node == nullptr ? nullptr : findResource(*node, name);
    if (resource == nullptr || resource->kind != Kind::VALUE)
        return false;
    Value &value = node->values[name];
    if (value.available && node->voice == Voice::SPEAKING)
        publish(stateTopic(*node, name), "");
    value.available = false;
    return true;
}

bool emit(const std::string &address, const std::string &name, const std::string &text)
{
    Node *node = find(address);
    const Resource *resource = node == nullptr ? nullptr : findResource(*node, name);
    std::string written;
    if (resource == nullptr || resource->kind != Kind::EVENT || !canonical(resource->type, text, written))
        return false;
    speak(*node, true);
    publish(topic(*node, "resource/" + name + "/event"), written, false);
    return true;
}

void onSet(SetHandler handler) { setHandler = std::move(handler); }
void onInvoke(InvokeHandler handler) { invokeHandler = std::move(handler); }

bool speaksFor(const std::string &full)
{
    std::string address, path;
    const Node *node = split(full, address, path) ? find(address) : nullptr;
    return node != nullptr && node->voice == Voice::SPEAKING;
}

bool handleMessage(const std::string &full, const std::string &payload, bool retained)
{
    std::string address, path;
    Node *node = split(full, address, path) ? find(address) : nullptr;
    if (node == nullptr)
        return false;
    if (path == "status")
    {
        JsonDocument doc;
        if (payload.empty() || deserializeJson(doc, payload))
            return false;
        const std::string host = doc["host"] | "";
        if (host != output.host)
            giveUp(*node, host.empty() ? "itself" : host);
        return false;
    }
    const std::string prefix = "resource/";
    const size_t last = path.rfind('/');
    if (path.compare(0, prefix.size(), prefix) != 0 || last < prefix.size())
        return false;
    const std::string name = path.substr(prefix.size(), last - prefix.size());
    const std::string operation = path.substr(last + 1);
    if ((operation != "set" && operation != "invoke") || node->voice == Voice::GIVEN)
        return false;
    handleRequest(*node, name, operation == "set", payload, retained);
    return true;
}
}
}
#endif // NM_ENABLE_HOSTED_NODES
