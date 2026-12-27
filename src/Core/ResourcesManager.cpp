#include <NightMare/Features.h>
#if NM_ENABLE_RESOURCES
#include "ResourcesManager.h"
#include "DeviceIdentity.h"
#include "DocumentPayload.h"
#include "Storage.h"
#include "Time.h"
#if NM_ENABLE_SETTINGS
#include "StateStore.h"
#endif

#include <ArduinoJson.h>
#if NM_PLATFORM_ESP32
#include <esp_heap_caps.h>
#endif

namespace
{
    constexpr size_t MaxSegmentLength = 64;
    constexpr size_t MaxValueLength = NetResourceMaxPayloadLength;
    constexpr size_t MaxManifestLength = NetResourceMaxManifestLength;
    constexpr size_t MaxRemoteResourcesLength =
        ResourcesManager::MaxResources * (MaxSegmentLength * 6 + 16) + 2;
    constexpr const char *RemoteResourcesFile = "/remoteresources.json";
    constexpr const char *ResourceSettingsFile = "/resourcesettings.json";
    constexpr size_t MaxResourceSettingsLength =
        ResourcesManager::MaxResources * (MaxSegmentLength + 80) + 2;
    /// Every device's manifest, for a handler that wants the whole network.
    constexpr const char *AllManifestsFilter = "+/manifest/json";
    /// The same, in the compact encoding. Taken only when an encoded handler is set.
    constexpr const char *AllEncodedManifestsFilter = "+/manifest/msgpack";

    bool beginRemoteResourceStorage()
    {
#if NM_ENABLE_SETTINGS
        return PersistentSettings.begin();
#else
        return NightMare::Storage::mount();
#endif
    }

    bool readRemoteSourceDocument(JsonDocument &doc, bool &exists)
    {
        exists = NightMare::Storage::exists(RemoteResourcesFile);
        if (!exists)
        {
            doc.to<JsonObject>();
            return true;
        }
        std::string file;
        if (!NightMare::Storage::read(RemoteResourcesFile, file, MaxRemoteResourcesLength))
            return false;
        const DeserializationError error = deserializeJson(doc, file);
        return !error && doc.is<JsonObject>();
    }

    bool writeRemoteSourceDocument(const JsonDocument &doc)
    {
        const size_t expected = measureJson(doc);
        if (expected > MaxRemoteResourcesLength)
            return false;
        std::string encoded;
        return serializeJson(doc, encoded) == expected &&
               NightMare::Storage::write(RemoteResourcesFile, encoded);
    }

    bool readResourceSettingsDocument(JsonDocument &doc, bool &exists)
    {
        exists = NightMare::Storage::exists(ResourceSettingsFile);
        if (!exists)
        {
            doc.to<JsonObject>();
            return true;
        }
        std::string file;
        if (!NightMare::Storage::read(ResourceSettingsFile, file, MaxResourceSettingsLength))
            return false;
        const DeserializationError error = deserializeJson(doc, file);
        return !error && doc.is<JsonObject>();
    }

    bool writeResourceSettingsDocument(const JsonDocument &doc)
    {
        const size_t expected = measureJson(doc);
        if (expected > MaxResourceSettingsLength)
            return false;
        std::string encoded;
        return serializeJson(doc, encoded) == expected &&
               NightMare::Storage::write(ResourceSettingsFile, encoded, true);
    }

/// @brief The encoding `>manifest` uses when given no argument. Written as a
/// bare word in NightMareConfig.h -- `#define NM_DEFAULT_MANIFEST_FORMAT msgpack`
/// -- so the setting reads the way the command does.
#define NM_MANIFEST_FORMAT_STR2(x) #x
#define NM_MANIFEST_FORMAT_STR(x) NM_MANIFEST_FORMAT_STR2(x)

    /// @brief "json", "msgpack", or "mpack", case-insensitively. Empty selects the default.
    bool parseDocumentFormat(const std::string &text, DocumentFormat &format)
    {
        std::string wanted = text;
        NightMare::Text::trim(wanted);
        if (wanted.length() == 0)
            wanted = NM_MANIFEST_FORMAT_STR(NM_DEFAULT_MANIFEST_FORMAT);
        NightMare::Text::toLower(wanted);

        if (wanted == "json")
        {
            format = DocumentFormat::JSON;
            return true;
        }
        if (wanted == "mpack" || wanted == "msgpack")
        {
            format = DocumentFormat::MSGPACK;
            return true;
        }
        return false;
    }

    bool commandSpace(char c)
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
    }

    size_t skipCommandSpace(const std::string &text, size_t position)
    {
        while (position < text.length() && commandSpace(text[position]))
            ++position;
        return position;
    }

    std::string commandToken(const std::string &text, size_t &position)
    {
        position = skipCommandSpace(text, position);
        const size_t start = position;
        while (position < text.length() && !commandSpace(text[position]))
            ++position;
        return NightMare::Text::slice(text, start, position);
    }

    const char *kindName(NetResourceType kind)
    {
        switch (kind)
        {
        case NetResourceType::VALUE:
            return "value";
        case NetResourceType::EVENT:
            return "event";
        case NetResourceType::ACTION:
        default:
            return "action";
        }
    }

    const char *accessName(AccessPolicy access)
    {
        return access == AccessPolicy::READ_WRITE ? "read_write" : "read";
    }

    const char *valueTypeName(NetValueType type)
    {
        switch (type)
        {
        case NetValueType::BOOLEAN:
            return "boolean";
        case NetValueType::INTEGER:
            return "integer";
        case NetValueType::FLOAT:
            return "float";
        case NetValueType::TIME:
            return "time";
        case NetValueType::COLOUR:
            return "colour";
        case NetValueType::STRUCT:
            return "struct";
        case NetValueType::STRING:
        default:
            return "string";
        }
    }

#if NM_ENABLE_ACTION_PAYLOAD_ASSERTION
    bool argumentTypeMatches(NetValueType type, JsonVariantConst value)
    {
        switch (type)
        {
        case NetValueType::BOOLEAN:
            return value.is<bool>();
        case NetValueType::INTEGER:
            return value.is<long long>();
        case NetValueType::FLOAT:
            return value.is<double>() || value.is<long long>();
        case NetValueType::STRING:
            return value.is<const char *>();
        case NetValueType::TIME:
            return value.is<const char *>();
        case NetValueType::COLOUR:
            return value.is<unsigned long long>() || value.is<const char *>();
        case NetValueType::STRUCT:
            return value.is<JsonObjectConst>() || value.is<JsonArrayConst>();
        }
        return false;
    }

    // Checks what the schema knows and nothing more. A tolerant reader: unknown
    // fields pass, so a newer caller can send fields an older implementation does
    // not declare yet, and an optional argument may be absent. An empty payload is
    // an object with no fields. JSON is the canonical machine payload; positional
    // human syntax belongs to the command layer and never arrives here.
    bool assertActionPayload(const NetActionResource &action, const std::string &payload, std::string &error)
    {
        JsonDocument doc;
        JsonObjectConst fields;
        if (payload.length() != 0)
        {
            if (deserializeJson(doc, payload) || !doc.is<JsonObject>())
            {
                error = "payload is not a JSON object";
                return false;
            }
            fields = doc.as<JsonObjectConst>();
        }
        for (size_t i = 0; i < action.argumentCount(); ++i)
        {
            const ActionArgMetadata &arg = action.argument(i);
            JsonVariantConst value = fields[arg.name];
            if (value.isNull())
            {
                if (!arg.required)
                    continue;
                error = std::string("missing argument '") + arg.name + "'";
                return false;
            }
            if (!argumentTypeMatches(arg.type, value))
            {
                error = std::string("argument '") + arg.name + "' is not " + valueTypeName(arg.type);
                return false;
            }
        }
        return true;
    }
#endif
}

InternalCommands parseInternalCommand(const std::string &command)
{
    std::string normalized = command;
    NightMare::Text::toUpper(normalized);
    if (normalized == "LIST")
        return InternalCommands::LIST;
    if (normalized == "MANIFEST")
        return InternalCommands::MANIFEST;
    if (normalized == "DROP")
        return InternalCommands::DROP;
    if (normalized == "RAW")
        return InternalCommands::RAW;
    return InternalCommands::NONE;
}

ParsedCommand parseCommand(const std::string &expression)
{
    ParsedCommand result;
    if (expression.length() == 0)
        return result;

    // The character immediately after `>` is part of the grammar: a manager
    // action starts immediately, while resource addressing starts with space.
    result.internalSyntax = !commandSpace(expression[0]);
    size_t position = 0;
    const std::string first = commandToken(expression, position);

    if (result.internalSyntax)
    {
        result.internalAction = first;
        result.internalCommand = parseInternalCommand(first);
        if (result.internalCommand == InternalCommands::RAW)
        {
            result.target = commandToken(expression, position);
            if (position < expression.length())
                result.payload = NightMare::Text::slice(expression, position + 1);
        }
        else if (position < expression.length())
        {
            // Keep manager arguments opaque so each manager action owns its
            // own argument grammar.
            result.payload = NightMare::Text::slice(expression, position + 1);
        }
        return result;
    }

    result.target = first;
    const size_t verbStart = skipCommandSpace(expression, position);
    if (verbStart >= expression.length())
        return result;
    position = verbStart;
    result.verb = commandToken(expression, position);
    if (position < expression.length())
        result.payload = NightMare::Text::slice(expression, position + 1);
    return result;
}

ResourcesManager gResourcesManager;

bool ResourcesManager::validSegment(const std::string &segment)
{
    if (segment.length() == 0 || segment.length() > MaxSegmentLength)
        return false;
    for (size_t i = 0; i < segment.length(); ++i)
    {
        const char c = segment[i];
        if (c == '/' || c == '+' || c == '#' || static_cast<uint8_t>(c) < 0x20)
            return false;
    }
    return true;
}

bool ResourcesManager::validActionSchema(const NetActionResource &action)
{
    for (size_t i = 0; i < action.argumentCount(); ++i)
    {
        const ActionArgMetadata &arg = action.argument(i);
        if (arg.name == nullptr || !validSegment(std::string(arg.name)))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (strcmp(action.argument(j).name, arg.name) == 0)
                return false;
    }
    return true;
}

void ResourcesManager::setPublisher(ResourcePublisher *publisher)
{
    publisher_ = publisher;
    if (publisher_ != nullptr)
        announceAll();
}

void ResourcesManager::setSubscriber(ResourceSubscriber *subscriber)
{
    subscriber_ = subscriber;
}

bool ResourcesManager::sourceConfigured(const NetResource &resource)
{
    return resource.isOwned() ||
           (resource.ownerDevice_.deviceName.length() != 0 &&
            resource.sourceResourceName_.length() != 0);
}

bool ResourcesManager::hasResolvedSource(const NetResource &resource)
{
    return DeviceIdentity::validDeviceName(resolveResourceOwner(resource)) &&
           validSegment(resource.isOwned() ? resource.name_ : resource.sourceResourceName_);
}

bool ResourcesManager::remoteOwnerInUse(const std::string &deviceName, const NetResource *exclude) const
{
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource *resource = resources_[i];
        if (resource == exclude || resource->isOwned())
            continue;
        if (hasResolvedSource(*resource) && resource->ownerDevice_.deviceName == deviceName)
            return true;
    }
    return false;
}

bool ResourcesManager::commands(const NetResource &resource)
{
    if (resource.isOwned())
        return false;
    if (resource.kind_ == NetResourceType::ACTION)
        return true;
    return resource.kind_ == NetResourceType::VALUE &&
           static_cast<const NetValueResource &>(resource).access_ == AccessPolicy::READ_WRITE;
}

bool ResourcesManager::ownerCommanded(const std::string &deviceName, const NetResource *exclude) const
{
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource *resource = resources_[i];
        if (resource != exclude && commands(*resource) && hasResolvedSource(*resource) &&
            resource->ownerDevice_.deviceName == deviceName)
            return true;
    }
    return false;
}

void ResourcesManager::unfollowOwner(const std::string &deviceName)
{
    if (subscriber_ != nullptr)
        subscriber_->unsubscribe(resolveResourceStatusTopic(deviceName));
    for (size_t i = 0; i < ownerStatuses_.size(); ++i)
        if (ownerStatuses_[i].owner == deviceName)
        {
            ownerStatuses_.erase(ownerStatuses_.begin() + i);
            return;
        }
}

void ResourcesManager::applyOwnerStatus(const std::string &deviceName, const std::string &message)
{
    size_t index = 0;
    while (index < ownerStatuses_.size() && ownerStatuses_[index].owner != deviceName)
        ++index;

    // A cleared status says nothing, so it is the same as never having one.
    if (message.length() == 0)
    {
        if (index < ownerStatuses_.size())
            ownerStatuses_.erase(ownerStatuses_.begin() + index);
        return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, message) || !doc["online"].is<bool>())
        return;

    OwnerStatus status;
    status.owner = deviceName;
    status.generation = doc["generation"] | "";
    status.online = doc["online"].as<bool>();
    status.asleep = status.online && doc["asleep"].is<JsonObject>();
    status.sleepSince = doc["asleep"]["since"] | 0u;
    status.sleepTtlS = doc["asleep"]["ttl_s"] | 0u;
    status.receivedMs = static_cast<uint32_t>(NightMare::Platform::monotonicMillis());

    if (index == ownerStatuses_.size())
    {
        ownerStatuses_.push_back(status);
        return;
    }
    // GW-2: the Last Will of a gateway's earlier run can arrive after it is back.
    const OwnerStatus &known = ownerStatuses_[index];
    if (!status.online && known.online && !known.generation.empty() &&
        !status.generation.empty() && known.generation != status.generation)
        return;
    ownerStatuses_[index] = status;
}

SendCode ResourcesManager::ownerState(const std::string &deviceName) const
{
    for (const OwnerStatus &status : ownerStatuses_)
    {
        if (status.owner != deviceName)
            continue;
        if (!status.online)
            return SendCode::Offline;
        if (!status.asleep)
            break;
        // SLEEP-4: overdue by a whole period, it is taken as offline.
        if (status.sleepTtlS != 0)
        {
            uint64_t sleptS =
                (static_cast<uint32_t>(NightMare::Platform::monotonicMillis()) - status.receivedMs) / 1000u;
            if (status.sleepSince != 0 && NightMare::Time::valid())
            {
                const uint64_t now = static_cast<uint64_t>(NightMare::Time::now());
                sleptS = now > status.sleepSince ? now - status.sleepSince : 0;
            }
            if (sleptS >= 2ull * status.sleepTtlS)
                return SendCode::Offline;
        }
        return SendCode::Asleep;
    }
    return SendCode::Sent;
}

std::string ResourcesManager::ingressTopicFor(const NetResource &resource, const std::string &deviceName,
                                         const std::string &resourceName) const
{
    if (!DeviceIdentity::validDeviceName(deviceName) || !validSegment(resourceName))
        return std::string();

    if (resource.kind_ == NetResourceType::VALUE)
    {
        // Remote values listen to their owner. Managed values only listen when
        // somebody else is allowed to write them.
        if (!resource.isOwned())
            return resolveResourceTopic(deviceName, resourceName, ResourceTopicOperation::STATE);
        const NetValueResource &value = static_cast<const NetValueResource &>(resource);
        if (value.access_ == AccessPolicy::READ_WRITE)
            return resolveResourceTopic(deviceName, resourceName, ResourceTopicOperation::SET);
        return std::string();
    }

    // Events are transient occurrences. A Remote one listens to its owner; the
    // implementing device only publishes, so it has no ingress at all.
    if (resource.kind_ == NetResourceType::EVENT)
        return resource.isOwned()
                   ? std::string()
                   : resolveResourceTopic(deviceName, resourceName, ResourceTopicOperation::EVENT);

    // Only the implementing device listens for invocations.
    if (resource.isOwned())
        return resolveResourceTopic(deviceName, resourceName, ResourceTopicOperation::INVOKE);
    return std::string();
}

std::string ResourcesManager::ingressTopicFor(const NetResource &resource) const
{
    return ingressTopicFor(resource, resolveResourceOwner(resource),
                           resource.isOwned() ? resource.name_ : resource.sourceResourceName_);
}

void ResourcesManager::setManifestHandler(ManifestHandler handler)
{
    const bool had = manifestHandler_ != nullptr;
    // Stored first. See the note on the declaration: the subscription below is
    // only queued when it returns, and a retained manifest can arrive before
    // anyone would have installed a handler afterwards.
    manifestHandler_ = handler;
    if (subscriber_ == nullptr || had == (handler != nullptr))
        return;
    if (handler != nullptr)
        subscriber_->subscribe(AllManifestsFilter);
    else
        subscriber_->unsubscribe(AllManifestsFilter);
}

void ResourcesManager::setEncodedManifestHandler(EncodedManifestHandler handler)
{
    const bool had = encodedManifestHandler_ != nullptr;
    // Stored before subscribing, as above.
    encodedManifestHandler_ = handler;
    if (subscriber_ == nullptr || had == (handler != nullptr))
        return;
    if (handler != nullptr)
        subscriber_->subscribe(AllEncodedManifestsFilter);
    else
        subscriber_->unsubscribe(AllEncodedManifestsFilter);
}

bool ResourcesManager::decodeManifest(const std::string &encoded, JsonDocument &into)
{
    JsonDocument packed;
    if (deserializeMsgPack(packed, encoded.c_str(), encoded.length()) || !packed.is<JsonArray>())
        return false;

    JsonArrayConst root = packed.as<JsonArrayConst>();
    // Position 0 is the encoding version and always will be; anything else is a
    // dialect this build does not speak. Refusing beats guessing -- the JSON
    // manifest is published beside it, so the caller has somewhere to go.
    if (root.size() < 3 || root[0].as<uint8_t>() != ManifestEncodingVersion)
        return false;

    into.clear();
    into["version"] = root[1].as<int>();
    JsonArray items = into["resources"].to<JsonArray>();
    for (JsonVariantConst element : root[2].as<JsonArrayConst>())
    {
        JsonArrayConst entry = element.as<JsonArrayConst>();
        if (entry.size() < 2)
            continue;
        const uint8_t kind = entry[0].as<uint8_t>();
        JsonObject item = items.add<JsonObject>();
        item["name"] = entry[1].as<const char *>();
        item["kind"] = kindName(static_cast<NetResourceType>(kind));

        if (kind == static_cast<uint8_t>(NetResourceType::VALUE))
        {
            if (entry.size() < 4)
                continue;
            item["access"] = accessName(static_cast<AccessPolicy>(entry[2].as<uint8_t>()));
            item["type"] = valueTypeName(static_cast<NetValueType>(entry[3].as<uint8_t>()));
            // Absent from an older manifest, and from a value that mirrors
            // nothing.
            if (entry.size() > 4 && entry[4].is<const char *>())
                item["depends_on"] = entry[4].as<const char *>();
            if (entry.size() > 5 && entry[5].is<int32_t>())
            {
                item["advertise_ms"] = entry[5].as<int32_t>();
            }
            if (entry.size() > 6 && entry[6].is<JsonArrayConst>())
            {
                JsonArrayConst packedHardware = entry[6].as<JsonArrayConst>();
                if (packedHardware.size() >= 2 && packedHardware[0].is<int32_t>() &&
                    packedHardware[1].is<uint8_t>())
                {
                    JsonObject hardware = item["hardware"].to<JsonObject>();
                    hardware["poll_ms"] = packedHardware[0].as<int32_t>();
                    hardware["flags"] = packedHardware[1].as<uint8_t>();
                    if (packedHardware.size() > 2 && packedHardware[2].is<bool>())
                        hardware["connected"] = packedHardware[2].as<bool>();
                    if (packedHardware.size() > 3 && packedHardware[3].is<const char *>())
                        hardware["note"] = packedHardware[3].as<const char *>();
                }
            }
            continue;
        }

        if (kind == static_cast<uint8_t>(NetResourceType::EVENT))
        {
            // name, kind and type, and nothing else: an event has no state.
            if (entry.size() >= 3)
                item["type"] = valueTypeName(static_cast<NetValueType>(entry[2].as<uint8_t>()));
            continue;
        }

        JsonArray args = item["arguments"].to<JsonArray>();
        if (entry.size() < 3)
            continue;
        for (JsonVariantConst argumentElement : entry[2].as<JsonArrayConst>())
        {
            JsonArrayConst argument = argumentElement.as<JsonArrayConst>();
            if (argument.size() < 3)
                continue;
            JsonObject out = args.add<JsonObject>();
            out["name"] = argument[0].as<const char *>();
            out["type"] = valueTypeName(static_cast<NetValueType>(argument[1].as<uint8_t>()));
            out["required"] = argument[2].as<bool>();
        }
    }
    return true;
}

bool ResourcesManager::decodeConsumeManifest(const std::string &encoded, JsonDocument &into)
{
    JsonDocument packed;
    if (deserializeMsgPack(packed, encoded.c_str(), encoded.length()) ||
        !packed.is<JsonArray>())
        return false;

    JsonArrayConst root = packed.as<JsonArrayConst>();
    if (root.size() < 3 || !root[0].is<uint8_t>() ||
        root[0].as<uint8_t>() != ConsumeManifestEncodingVersion ||
        !root[1].is<uint8_t>() ||
        !root[2].is<JsonArrayConst>())
        return false;

    JsonDocument decoded;
    decoded["version"] = root[1].as<int>();
    JsonArray remotes = decoded["remotes"].to<JsonArray>();
    for (JsonVariantConst element : root[2].as<JsonArrayConst>())
    {
        JsonArrayConst entry = element.as<JsonArrayConst>();
        if (entry.size() < 5 || !entry[0].is<uint8_t>() ||
            !entry[1].is<const char *>() || !entry[2].is<bool>() ||
            !entry[3].is<const char *>() || !entry[4].is<const char *>())
            return false;
        const uint8_t kind = entry[0].as<uint8_t>();
        JsonObject item = remotes.add<JsonObject>();
        item["name"] = entry[1].as<const char *>();
        item["bound"] = entry[2].as<bool>();
        item["device"] = entry[3].as<const char *>();
        item["resource"] = entry[4].as<const char *>();
        if (kind == static_cast<uint8_t>(NetResourceType::VALUE))
        {
            if (entry.size() < 7 || !entry[5].is<uint8_t>() || !entry[6].is<uint8_t>())
                return false;
            item["kind"] = "value";
            item["access"] = accessName(static_cast<AccessPolicy>(entry[5].as<uint8_t>()));
            item["type"] = valueTypeName(static_cast<NetValueType>(entry[6].as<uint8_t>()));
        }
        else if (kind == static_cast<uint8_t>(NetResourceType::ACTION))
        {
            if (entry.size() < 6 || !entry[5].is<JsonArrayConst>())
                return false;
            item["kind"] = "action";
            JsonArray args = item["arguments"].to<JsonArray>();
            for (JsonVariantConst argumentElement : entry[5].as<JsonArrayConst>())
            {
                JsonArrayConst argument = argumentElement.as<JsonArrayConst>();
                if (argument.size() < 3 || !argument[0].is<const char *>() ||
                    !argument[1].is<uint8_t>() || !argument[2].is<bool>())
                    return false;
                JsonObject out = args.add<JsonObject>();
                out["name"] = argument[0].as<const char *>();
                out["type"] = valueTypeName(
                    static_cast<NetValueType>(argument[1].as<uint8_t>()));
                out["required"] = argument[2].as<bool>();
            }
        }
        else if (kind == static_cast<uint8_t>(NetResourceType::EVENT))
        {
            if (entry.size() < 6 || !entry[5].is<uint8_t>())
                return false;
            item["kind"] = "event";
            item["type"] = valueTypeName(static_cast<NetValueType>(entry[5].as<uint8_t>()));
        }
        else
            return false;
    }

    if (decoded.overflowed())
        return false;
    into.clear();
    into.set(decoded);
    return !into.overflowed();
}

void ResourcesManager::subscribeResource(const NetResource &resource, bool includeManifest)
{
    if (subscriber_ == nullptr)
        return;
    // The compact owner manifest supplies advertisement periods for Remote
    // freshness aging and, optionally, compatibility diagnostics. Subscribe
    // once per owner; a global handler has its own wildcard subscription.
    if (includeManifest && !resource.isOwned() &&
        hasResolvedSource(resource))
        subscriber_->subscribe(resolveResourceManifestTopic(resource.ownerDevice_.deviceName,
                                                            DocumentFormat::MSGPACK));
    if (commands(resource) && hasResolvedSource(resource))
        subscriber_->subscribe(resolveResourceStatusTopic(resource.ownerDevice_.deviceName));
    const std::string ingress = ingressTopicFor(resource);
    if (ingress.length() != 0)
        subscriber_->subscribe(ingress);
}

void ResourcesManager::unsubscribeResource(const NetResource &resource, bool removeManifest)
{
    if (subscriber_ == nullptr)
        return;
    const std::string ingress = ingressTopicFor(resource);
    if (ingress.length() != 0)
        subscriber_->unsubscribe(ingress);
    if (removeManifest && !resource.isOwned() &&
        hasResolvedSource(resource))
        subscriber_->unsubscribe(resolveResourceManifestTopic(resource.ownerDevice_.deviceName,
                                                              DocumentFormat::MSGPACK));
    if (commands(resource) && hasResolvedSource(resource) &&
        !ownerCommanded(resource.ownerDevice_.deviceName, &resource))
        unfollowOwner(resource.ownerDevice_.deviceName);
}

void ResourcesManager::subscribeAll()
{
    // The retained statuses come again with the subscriptions. One cleared while
    // the link was down would not, so nothing from before is kept.
    ownerStatuses_.clear();

    // Reinstalled on every reconnect alongside the per-resource ones: the
    // handler outlives the connection that was carrying manifests to it.
    if (manifestHandler_ != nullptr && subscriber_ != nullptr)
        subscriber_->subscribe(AllManifestsFilter);
    if (encodedManifestHandler_ != nullptr && subscriber_ != nullptr)
        subscriber_->subscribe(AllEncodedManifestsFilter);

    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        // One manifest subscription per remote device: claim it for the first
        // resource that names that owner.
        bool includeManifest = !resource.isOwned() && hasResolvedSource(resource);
        for (int j = 0; includeManifest && j < i; ++j)
            if (!resources_[j]->isOwned() && hasResolvedSource(*resources_[j]) &&
                resources_[j]->ownerDevice_.deviceName == resource.ownerDevice_.deviceName)
                includeManifest = false;
        subscribeResource(resource, includeManifest);
    }
}

bool ResourcesManager::needsSubscription(const std::string &topicFilter) const
{
    if (topicFilter.length() == 0)
        return false;
    // Claimed so a project asking to drop this filter cannot take the handler's
    // manifests away with it.
    if (manifestHandler_ != nullptr && topicFilter == AllManifestsFilter)
        return true;
    if (encodedManifestHandler_ != nullptr && topicFilter == AllEncodedManifestsFilter)
        return true;
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        if (ingressTopicFor(resource) == topicFilter)
            return true;
        if (!resource.isOwned() && hasResolvedSource(resource) &&
            resolveResourceManifestTopic(resource.ownerDevice_.deviceName,
                                         DocumentFormat::MSGPACK) == topicFilter)
            return true;
        if (commands(resource) && hasResolvedSource(resource) &&
            resolveResourceStatusTopic(resource.ownerDevice_.deviceName) == topicFilter)
            return true;
    }
    return false;
}

NetResource *ResourcesManager::findResource(const std::string &deviceName, const std::string &name) const
{
    for (int i = 0; i < resourceCount_; ++i)
    {
        NetResource *resource = resources_[i];
        const std::string &addressName = resource->isOwned() ? resource->name_
                                                       : resource->sourceResourceName_;
        if (resolveResourceOwner(*resource) == deviceName && addressName == name)
            return resource;
    }
    return nullptr;
}

NetResource *ResourcesManager::findResourceByName(const std::string &name, bool &ambiguous) const
{
    ambiguous = false;
    NetResource *match = nullptr;
    for (int i = 0; i < resourceCount_; ++i)
    {
        NetResource *resource = resources_[i];
        if (resource->name_ != name)
            continue;
        if (match != nullptr)
        {
            ambiguous = true;
            return nullptr;
        }
        match = resource;
    }
    return match;
}

NetResource *ResourcesManager::findCommandResource(const std::string &address, bool &ambiguous) const
{
    ambiguous = false;
    const int slash = NightMare::Text::indexOf(address, '/');
    if (slash < 0)
        return findResourceByName(address, ambiguous);
    if (slash == 0 || slash == static_cast<int>(address.length()) - 1 ||
        NightMare::Text::indexOf(address, '/', slash + 1) >= 0)
        return nullptr;

    const std::string owner = NightMare::Text::slice(address, 0, slash);
    const std::string name = NightMare::Text::slice(address, slash + 1);
    if (!DeviceIdentity::validDeviceName(owner) || !validSegment(name))
        return nullptr;
    return findResource(owner, name);
}

// Unlike findResource(), this cannot be fooled by `self` appearing first.
bool ResourcesManager::addressTakenByOther(const std::string &deviceName, const std::string &name,
                                           const NetResource *self) const
{
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource *resource = resources_[i];
        const std::string &addressName = resource->isOwned() ? resource->name_
                                                       : resource->sourceResourceName_;
        if (resource != self && resolveResourceOwner(*resource) == deviceName &&
            addressName == name)
            return true;
    }
    return false;
}

bool ResourcesManager::parseSourceAddress(const std::string &encoded, std::string &owner,
                                          std::string &resourceName)
{
    std::string source = encoded;
    NightMare::Text::trim(source);
    const int slash = NightMare::Text::indexOf(source, '/');
    if (slash <= 0 || slash == static_cast<int>(source.length()) - 1 ||
        NightMare::Text::indexOf(source, '/', slash + 1) >= 0)
        return false;
    owner = NightMare::Text::slice(source, 0, slash);
    resourceName = NightMare::Text::slice(source, slash + 1);
    NightMare::Text::trim(owner);
    NightMare::Text::trim(resourceName);
    return DeviceIdentity::validDeviceName(owner) && validSegment(resourceName);
}

bool ResourcesManager::persistRemoteSource(const NetResource &resource) const
{
    if (!beginRemoteResourceStorage())
        return false;

    JsonDocument doc;
    bool exists = false;
    if (!readRemoteSourceDocument(doc, exists))
    {
        doc.clear();
        doc.to<JsonObject>();
    }
    JsonObject bindings = doc.as<JsonObject>();
    if (sourceConfigured(resource) && hasResolvedSource(resource))
    {
        std::string source = resource.ownerDevice_.deviceName;
        source += '/';
        source += resource.sourceResourceName_;
        bindings[resource.name_] = source;
    }
    else
        bindings.remove(resource.name_);
    return writeRemoteSourceDocument(doc);
}

bool ResourcesManager::removePersistedRemoteSource(const std::string &localName) const
{
    if (!beginRemoteResourceStorage())
        return false;
    JsonDocument doc;
    bool exists = false;
    if (!readRemoteSourceDocument(doc, exists))
        return false;
    JsonObject bindings = doc.as<JsonObject>();
    if (!exists || !bindings.containsKey(localName))
        return true;
    bindings.remove(localName);
    return writeRemoteSourceDocument(doc);
}

bool ResourcesManager::saveRemoteSources() const
{
    if (!beginRemoteResourceStorage())
        return false;
    JsonDocument doc;
    JsonObject bindings = doc.to<JsonObject>();
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        if (resource.isOwned() || !hasResolvedSource(resource))
            continue;
        std::string source = resource.ownerDevice_.deviceName;
        source += '/';
        source += resource.sourceResourceName_;
        bindings[resource.name_] = source;
    }
    return writeRemoteSourceDocument(doc);
}

bool ResourcesManager::loadRemoteSources()
{
    if (!beginRemoteResourceStorage())
        return false;

    JsonDocument stored;
    bool exists = false;
    bool changed = false;
    if (!readRemoteSourceDocument(stored, exists))
    {
        stored.clear();
        stored.to<JsonObject>();
        changed = true;
    }

    JsonObjectConst bindings = stored.as<JsonObjectConst>();
    for (JsonPairConst binding : bindings)
    {
        bool ambiguous = false;
        NetResource *resource = findResourceByName(binding.key().c_str(), ambiguous);
        std::string owner;
        std::string resourceName;
        if (ambiguous || resource == nullptr || resource->isOwned() ||
            !binding.value().is<const char *>() ||
            !parseSourceAddress(binding.value().as<std::string>(), owner, resourceName) ||
            !configureRemoteSource(*resource, owner, resourceName, false))
            changed = true;
    }

    size_t expectedCount = 0;
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        if (resource.isOwned() || !hasResolvedSource(resource))
            continue;
        ++expectedCount;
        std::string expected = resource.ownerDevice_.deviceName;
        expected += '/';
        expected += resource.sourceResourceName_;
        JsonVariantConst storedValue = bindings[resource.name_];
        if (!storedValue.is<const char *>() || storedValue.as<std::string>() != expected)
            changed = true;
    }
    if (!exists || bindings.size() != expectedCount)
        changed = true;

    return !changed || saveRemoteSources();
}

bool ResourcesManager::persistAdvertisementPolicy(const NetValueResource &resource,
                                                  int32_t periodMs) const
{
    if (!beginRemoteResourceStorage())
        return false;
    JsonDocument doc;
    bool exists = false;
    if (!readResourceSettingsDocument(doc, exists))
        return false;
    (void)exists;
    JsonVariant slot = doc[resource.name_];
    JsonObject record = slot.is<JsonObject>() ? slot.as<JsonObject>()
                                               : slot.to<JsonObject>();
    record.remove("enabled");
    record.remove("period");
    record["advertise_ms"] = periodMs;
    return writeResourceSettingsDocument(doc);
}

bool ResourcesManager::persistPollOverride(const NetValueResource &resource,
                                           int32_t pollMs) const
{
    if (!beginRemoteResourceStorage())
        return false;
    JsonDocument doc;
    bool exists = false;
    if (!readResourceSettingsDocument(doc, exists))
        return false;
    JsonVariant slot = doc[resource.name_];
    JsonObject record = slot.is<JsonObject>() ? slot.as<JsonObject>()
                                               : slot.to<JsonObject>();
    record["poll_ms"] = pollMs;
    return writeResourceSettingsDocument(doc);
}

bool ResourcesManager::removePollOverride(const NetValueResource &resource) const
{
    if (!beginRemoteResourceStorage())
        return false;
    JsonDocument doc;
    bool exists = false;
    if (!readResourceSettingsDocument(doc, exists))
        return false;
    if (!exists || !doc[resource.name_].is<JsonObject>())
        return true;
    doc[resource.name_].as<JsonObject>().remove("poll_ms");
    return writeResourceSettingsDocument(doc);
}

bool ResourcesManager::restoreResourceSettings(NetValueResource &resource)
{
    if (!resource.isOwned() || !beginRemoteResourceStorage())
        return resource.isOwned();
    JsonDocument doc;
    bool exists = false;
    if (!readResourceSettingsDocument(doc, exists))
        return false;
    if (!exists || !doc[resource.name_].is<JsonObjectConst>())
        return true;

    JsonObject record = doc[resource.name_].as<JsonObject>();
    bool changed = false;
    if (record["advertise_ms"].is<int32_t>())
    {
        resource.advertisementPeriodMs_ = record["advertise_ms"].as<int32_t>();
        if (resource.advertisementPeriodMs_ < 0 &&
            resource.advertisementPeriodMs_ != NetResourceAdvertisementDisabled)
        {
            resource.advertisementPeriodMs_ = NetResourceAdvertisementDisabled;
            record["advertise_ms"] = resource.advertisementPeriodMs_;
            changed = true;
        }
    }
    else if (record["enabled"].is<bool>() && record["period"].is<uint32_t>() &&
             record["period"].as<uint32_t>() <= static_cast<uint32_t>(INT32_MAX / 1000))
    {
        const uint32_t seconds = record["period"].as<uint32_t>();
        resource.advertisementPeriodMs_ = record["enabled"].as<bool>()
            ? static_cast<int32_t>(seconds * 1000UL)
            : NetResourceAdvertisementDisabled;
        record.remove("enabled");
        record.remove("period");
        record["advertise_ms"] = resource.advertisementPeriodMs_;
        changed = true;
    }
    else
    {
        LOG_WARNING("RM", "Invalid advertisement settings for '%s'; restoring defaults",
                    resource.name_.c_str());
        resource.advertisementPeriodMs_ = NetResourceDefaultAdvertisementPeriodMs;
        record.remove("enabled");
        record.remove("period");
        record["advertise_ms"] = resource.advertisementPeriodMs_;
        changed = true;
    }
    if (!record["enabled"].isNull() || !record["period"].isNull())
    {
        record.remove("enabled");
        record.remove("period");
        changed = true;
    }
    resource.advertisementPolicyKnown_ = true;
    resource.withdrawalPending_ = resource.advertisementPeriodMs_ < 0;

    if (resource.hardwarePolicyDeclared_ && record["poll_ms"].is<int32_t>())
    {
        const int32_t pollMs = record["poll_ms"].as<int32_t>();
        if ((resource.hardwarePolicy_.flags & CONFIGURABLE_POLL) != 0 &&
            (pollMs >= 0 || (resource.hardwarePolicy_.flags & CAN_DISABLE) != 0))
            resource.hardwarePolicy_.pollMs = pollMs;
        else
        {
            record.remove("poll_ms");
            changed = true;
        }
    }
    return !changed || writeResourceSettingsDocument(doc);
}

bool ResourcesManager::loadResourceSettings()
{
    if (resourceSettingsLoaded_)
        return true;
    if (!beginRemoteResourceStorage())
        return false;

    JsonDocument doc;
    bool exists = false;
    if (!readResourceSettingsDocument(doc, exists))
        return false;

    bool changed = false;
    // Migrate every stored record, including Resources not present in this
    // firmware build, so a successful load leaves one canonical file shape.
    for (JsonPair entry : doc.as<JsonObject>())
    {
        if (!entry.value().is<JsonObject>())
            continue;
        JsonObject record = entry.value().as<JsonObject>();
        if (!record["advertise_ms"].is<int32_t>() &&
            record["enabled"].is<bool>() && record["period"].is<uint32_t>() &&
            record["period"].as<uint32_t>() <= static_cast<uint32_t>(INT32_MAX / 1000))
        {
            const uint32_t seconds = record["period"].as<uint32_t>();
            record["advertise_ms"] = record["enabled"].as<bool>()
                ? static_cast<int32_t>(seconds * 1000UL)
                : NetResourceAdvertisementDisabled;
            changed = true;
        }
        if (record["advertise_ms"].is<int32_t>() &&
            record["advertise_ms"].as<int32_t>() < 0 &&
            record["advertise_ms"].as<int32_t>() != NetResourceAdvertisementDisabled)
        {
            record["advertise_ms"] = NetResourceAdvertisementDisabled;
            changed = true;
        }
        if (record["advertise_ms"].is<int32_t>() &&
            (!record["enabled"].isNull() || !record["period"].isNull()))
        {
            record.remove("enabled");
            record.remove("period");
            changed = true;
        }
    }
    for (int i = 0; i < resourceCount_; ++i)
    {
        NetResource *resource = resources_[i];
        if (!resource->isOwned() || resource->kind_ != NetResourceType::VALUE)
            continue;

        NetValueResource &value = *static_cast<NetValueResource *>(resource);
        JsonVariant slot = doc[value.name_];
        if (slot.isNull())
            continue;

        if (!slot.is<JsonObject>())
        {
            LOG_WARNING("RM", "Invalid advertisement settings for '%s'; restoring defaults",
                        value.name_.c_str());
            value.advertisementPeriodMs_ = NetResourceDefaultAdvertisementPeriodMs;
            JsonObject replacement = doc[value.name_].to<JsonObject>();
            replacement["advertise_ms"] = value.advertisementPeriodMs_;
            changed = true;
        }
        else
        {
            JsonObject record = slot.as<JsonObject>();
            if (record["advertise_ms"].is<int32_t>())
            {
                value.advertisementPeriodMs_ = record["advertise_ms"].as<int32_t>();
                if (value.advertisementPeriodMs_ < 0 &&
                    value.advertisementPeriodMs_ != NetResourceAdvertisementDisabled)
                {
                    value.advertisementPeriodMs_ = NetResourceAdvertisementDisabled;
                    record["advertise_ms"] = value.advertisementPeriodMs_;
                    changed = true;
                }
            }
            else if (record["enabled"].is<bool>() && record["period"].is<uint32_t>() &&
                     record["period"].as<uint32_t>() <=
                         static_cast<uint32_t>(INT32_MAX / 1000))
            {
                const uint32_t seconds = record["period"].as<uint32_t>();
                value.advertisementPeriodMs_ = record["enabled"].as<bool>()
                    ? static_cast<int32_t>(seconds * 1000UL)
                    : NetResourceAdvertisementDisabled;
                record.remove("enabled");
                record.remove("period");
                record["advertise_ms"] = value.advertisementPeriodMs_;
                changed = true;
            }
            else
            {
                value.advertisementPeriodMs_ = NetResourceDefaultAdvertisementPeriodMs;
                record.remove("enabled");
                record.remove("period");
                record["advertise_ms"] = value.advertisementPeriodMs_;
                changed = true;
            }
            if (!record["enabled"].isNull() || !record["period"].isNull())
            {
                record.remove("enabled");
                record.remove("period");
                changed = true;
            }
            if (value.hardwarePolicyDeclared_ && record["poll_ms"].is<int32_t>())
            {
                const int32_t pollMs = record["poll_ms"].as<int32_t>();
                if ((value.hardwarePolicy_.flags & CONFIGURABLE_POLL) != 0 &&
                    (pollMs >= 0 || (value.hardwarePolicy_.flags & CAN_DISABLE) != 0))
                    value.hardwarePolicy_.pollMs = pollMs;
                else
                {
                    record.remove("poll_ms");
                    changed = true;
                }
            }
        }
        value.advertisementPolicyKnown_ = true;
        value.withdrawalPending_ = value.advertisementPeriodMs_ < 0;
    }

    if (changed && !writeResourceSettingsDocument(doc))
        return false;
    resourceSettingsLoaded_ = true;
    return true;
}

bool ResourcesManager::bindResource(NetResource *resource)
{
    if (resource == nullptr || resource->resourceManager_ != nullptr ||
        resourceCount_ >= MaxResources)
        return false;
    if (resource->kind_ == NetResourceType::ACTION &&
        !validActionSchema(*static_cast<NetActionResource *>(resource)))
    {
        LOG_ERROR("RM", "Cannot bind action '%s': invalid argument schema", resource->name_.c_str());
        return false;
    }

    if (!validSegment(resource->name_))
    {
        LOG_ERROR("RM", "Cannot bind resource: invalid local name '%s'", resource->name_.c_str());
        return false;
    }
    bool ambiguous = false;
    if (findResourceByName(resource->name_, ambiguous) != nullptr || ambiguous)
    {
        LOG_ERROR("RM", "Cannot bind resource '%s': local name already bound",
                  resource->name_.c_str());
        return false;
    }

    const std::string &thisDevice = gDeviceIdentity.getDeviceName();
    if (resource->isOwned())
    {
        if (!DeviceIdentity::validDeviceName(thisDevice))
        {
            LOG_ERROR("RM", "Cannot bind managed resource '%s': invalid name or local identity",
                      resource->name_.c_str());
            return false;
        }
        gDeviceIdentity.lockAddress();
    }
    else if (sourceConfigured(*resource))
    {
        // Configured, so it has to be a usable address: a present-but-invalid
        // source is a mistake, unlike one that simply has not been set yet.
        if (!hasResolvedSource(*resource) || resource->ownerDevice_.deviceName == thisDevice)
        {
            LOG_ERROR("RM", "Cannot bind remote resource '%s' for device '%s': invalid source",
                      resource->name_.c_str(), resource->ownerDevice_.deviceName.c_str());
            return false;
        }
    }

    // An unconfigured remote resource has no logical address yet, so it cannot
    // collide with anything.
    if (hasResolvedSource(*resource) &&
        findResource(resolveResourceOwner(*resource),
                     resource->isOwned() ? resource->name_
                                         : resource->sourceResourceName_) != nullptr)
    {
        LOG_ERROR("RM", "Cannot bind resource '%s' for device '%s': already bound",
                  resource->name_.c_str(), resolveResourceOwner(*resource).c_str());
        return false;
    }

    if (resourceSettingsLoaded_ && resource->isOwned() &&
        resource->kind_ == NetResourceType::VALUE &&
        !restoreResourceSettings(*static_cast<NetValueResource *>(resource)))
    {
        LOG_ERROR("RM", "Cannot bind resource '%s': resource settings unavailable",
                  resource->name_.c_str());
        return false;
    }

    const bool firstFromOwner = !resource->isOwned() && hasResolvedSource(*resource) &&
                                !remoteOwnerInUse(resource->ownerDevice_.deviceName, resource);
    resource->resourceManager_ = this;
    resources_[resourceCount_++] = resource;
    LOG("RM", "Bound %s '%s' (%s) for device '%s'", kindName(resource->kind_),
        resource->name_.c_str(), resource->isOwned() ? "managed" : "remote",
        resolveResourceOwner(*resource).c_str());

    subscribeResource(*resource, firstFromOwner);

    if (resource->isOwned())
    {
        publishManifest();
        if (resource->kind_ == NetResourceType::VALUE)
            publishState(*static_cast<NetValueResource *>(resource));
    }
    else
        publishConsumeManifest();
    return true;
}

bool ResourcesManager::bindEnlisted()
{
    // The list is newest-first; reverse it so binding follows declaration order.
    NetResource *reversed = nullptr;
    for (NetResource *node = NetResource::enlistedHead(); node != nullptr;)
    {
        NetResource *next = node->nextEnlisted_;
        node->nextEnlisted_ = reversed;
        reversed = node;
        node = next;
    }
    NetResource::enlistedHead() = nullptr;

    bool ok = true;
    for (NetResource *node = reversed; node != nullptr;)
    {
        NetResource *next = node->nextEnlisted_;
        node->nextEnlisted_ = nullptr;
        node->enlisted_ = false;
        if (node->resourceManager_ == nullptr && !bindResource(node))
            ok = false;
        node = next;
    }
    return ok;
}

void ResourcesManager::unbindResource(NetResource *resource)
{
    if (resource == nullptr)
        return;
    for (int i = 0; i < resourceCount_; ++i)
    {
        if (resources_[i] != resource)
            continue;

        const bool managed = resource->isOwned();
        // Unbinding a source stops it ever updating again, which leaves any
        // mirror of it retained and wrong, exactly as a withdrawal would.
        if (resource->kind_ == NetResourceType::VALUE)
            withdrawFromDependents(*static_cast<const NetValueResource *>(resource));
        // Drop the retained state this device put on the broker.
        if (managed && resource->kind_ == NetResourceType::VALUE && publisher_ != nullptr &&
            static_cast<NetValueResource *>(resource)->hasAuthoritativeValue_ &&
            hasResolvedSource(*resource))
            publisher_->publish(resolveResourceTopic(*resource, ResourceTopicOperation::STATE),
                                std::string(), true);

        for (int j = i; j < resourceCount_ - 1; ++j)
            resources_[j] = resources_[j + 1];
        resources_[--resourceCount_] = nullptr;
        resource->resourceManager_ = nullptr;

        // Now that it is out of the registry, "last one for this owner" is an
        // honest question to ask.
        unsubscribeResource(*resource,
                            !remoteOwnerInUse(resource->ownerDevice_.deviceName, resource));
        if (managed)
            publishManifest();
        else
        {
            removePersistedRemoteSource(resource->name_);
            publishConsumeManifest();
        }
        return;
    }
}

bool ResourcesManager::configureRemoteSource(NetResource &resource, const std::string &deviceName,
                                             const std::string &resourceName, bool persist)
{
    if (resource.isOwned() || !validSegment(resource.name_))
        return false;

    const bool clearing = deviceName.length() == 0 && resourceName.length() == 0;
    if (!clearing)
    {
        if (!DeviceIdentity::validDeviceName(deviceName) || !validSegment(resourceName) ||
            deviceName == gDeviceIdentity.getDeviceName() ||
            addressTakenByOther(deviceName, resourceName, &resource))
            return false;
    }
    else if (deviceName.length() != resourceName.length())
        return false;

    if (resource.ownerDevice_.deviceName == deviceName &&
        resource.sourceResourceName_ == resourceName)
    {
        const bool saved = !persist || persistRemoteSource(resource);
        if (saved)
            publishConsumeManifest();
        return saved;
    }

    const NetDeviceIdentity oldOwner = resource.ownerDevice_;
    const std::string oldName = resource.sourceResourceName_;
    resource.ownerDevice_ = NetDeviceIdentity(deviceName);
    resource.sourceResourceName_ = resourceName;
    resource.resetRemoteState();
    notifySourceChanged(resource, oldOwner, oldName);

    if (persist && !persistRemoteSource(resource))
    {
        const NetDeviceIdentity failedOwner = resource.ownerDevice_;
        const std::string failedName = resource.sourceResourceName_;
        resource.ownerDevice_ = oldOwner;
        resource.sourceResourceName_ = oldName;
        resource.resetRemoteState();
        notifySourceChanged(resource, failedOwner, failedName);
        return false;
    }

    publishConsumeManifest();
    return true;
}

void ResourcesManager::notifySourceChanged(NetResource &resource, const NetDeviceIdentity &oldOwner,
                                           const std::string &oldName)
{
    if (resource.resourceManager_ != this || resource.isOwned())
        return;

    // The caller has already dropped what this resource learned from the old
    // source, so anything mirroring it is holding a value that no longer has
    // an owner behind it. True for a retarget and for a clear alike.
    if (resource.kind_ == NetResourceType::VALUE)
        withdrawFromDependents(static_cast<const NetValueResource &>(resource));

    const bool ownerChanged = oldOwner.deviceName != resource.ownerDevice_.deviceName;

    if (subscriber_ != nullptr)
    {
        const std::string oldIngress = ingressTopicFor(resource, oldOwner.deviceName, oldName);
        if (oldIngress.length() != 0)
            subscriber_->unsubscribe(oldIngress);
        // The resource already carries the new owner, so it no longer counts
        // towards the old one.
        if (ownerChanged && DeviceIdentity::validDeviceName(oldOwner.deviceName) &&
            !remoteOwnerInUse(oldOwner.deviceName, nullptr))
            subscriber_->unsubscribe(
                resolveResourceManifestTopic(oldOwner.deviceName, DocumentFormat::MSGPACK));
    }
    // The resource carries the new owner already, so it no longer counts for the old.
    if (commands(resource) && ownerChanged && DeviceIdentity::validDeviceName(oldOwner.deviceName) &&
        !ownerCommanded(oldOwner.deviceName, nullptr))
        unfollowOwner(oldOwner.deviceName);

    if (!sourceConfigured(resource))
        return; // Registered, but not pointed at anything yet.

    const std::string newOwner = resource.ownerDevice_.deviceName;

    if (subscriber_ != nullptr)
    {
        if (ownerChanged && !remoteOwnerInUse(newOwner, &resource))
            subscriber_->subscribe(
                resolveResourceManifestTopic(newOwner, DocumentFormat::MSGPACK));
        if (commands(resource))
            subscriber_->subscribe(resolveResourceStatusTopic(newOwner));
        const std::string ingress = ingressTopicFor(resource);
        if (ingress.length() != 0)
            subscriber_->subscribe(ingress);
    }
}

bool ResourcesManager::publishManifest()
{
    const std::string &thisDevice = gDeviceIdentity.getDeviceName();
    bool published = publisher_ != nullptr && DeviceIdentity::validDeviceName(thisDevice);

    // MessagePack is canonical. Only its outcome controls dirty/retry state.
    std::string packed;
    if (published)
        published = serializeManifest(packed, DocumentFormat::MSGPACK) &&
                    publisher_->publish(
                         resolveResourceManifestTopic(thisDevice, DocumentFormat::MSGPACK),
                        packed, true);

#if NM_ENABLE_JSON_WIRE
    if (published)
    {
        std::string json;
        if (!serializeManifest(json, DocumentFormat::JSON) ||
            !publisher_->publish(resolveResourceManifestTopic(thisDevice, DocumentFormat::JSON),
                                 json, true))
            LOG_WARNING("RM", "Canonical manifest published; optional JSON sibling failed");
    }
#endif

    manifestDirty_ = !published;
    if (!published)
        nextManifestRetryMs_ = static_cast<uint32_t>(NightMare::Platform::monotonicMillis()) + NetResourceManifestRetryMs;
    return published;
}

bool ResourcesManager::publishManifest(DocumentFormat format)
{
    const std::string &thisDevice = gDeviceIdentity.getDeviceName();
    if (publisher_ == nullptr || !DeviceIdentity::validDeviceName(thisDevice))
        return false;
    std::string payload;
    return serializeManifest(payload, format) &&
           publisher_->publish(resolveResourceManifestTopic(thisDevice, format), payload, true);
}

bool ResourcesManager::publishConsumeManifest()
{
    const std::string &thisDevice = gDeviceIdentity.getDeviceName();
    if (publisher_ == nullptr || !DeviceIdentity::validDeviceName(thisDevice))
        return false;

    std::string packed;
    if (!serializeConsumeManifest(packed, DocumentFormat::MSGPACK) ||
        !publisher_->publish(resolveResourceConsumeManifestTopic(thisDevice,
                                                                 DocumentFormat::MSGPACK),
                             packed, true))
        return false;
#if NM_ENABLE_JSON_WIRE
    std::string json;
    if (!serializeConsumeManifest(json, DocumentFormat::JSON) ||
        !publisher_->publish(resolveResourceConsumeManifestTopic(thisDevice,
                                                                 DocumentFormat::JSON),
                             json, true))
        LOG_WARNING("RM", "Canonical consume manifest published; optional JSON sibling failed");
#endif
    return true;
}

bool ResourcesManager::publishConsumeManifest(DocumentFormat format)
{
    const std::string &thisDevice = gDeviceIdentity.getDeviceName();
    if (publisher_ == nullptr || !DeviceIdentity::validDeviceName(thisDevice))
        return false;
    std::string payload;
    return serializeConsumeManifest(payload, format) &&
           publisher_->publish(resolveResourceConsumeManifestTopic(thisDevice, format),
                               payload, true);
}

// The optional readable JSON manifest uses named fields and spelled-out enums.
void ResourcesManager::buildNamedManifest(JsonDocument &doc) const
{
    doc["version"] = ResourceManifestVersion;
    JsonArray items = doc["resources"].to<JsonArray>();
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        if (!resource.isOwned())
            continue; // Only what this device implements.
        JsonObject item = items.add<JsonObject>();
        item["name"] = resource.name_;
        item["kind"] = kindName(resource.kind_);
        if (resource.kind_ == NetResourceType::VALUE)
        {
            const NetValueResource &value = static_cast<const NetValueResource &>(resource);
            item["access"] = accessName(value.access_);
            item["type"] = valueTypeName(value.valueType_);
            // The local name of the value this one mirrors, resolved by the
            // reader against this same device: a Managed source appears above,
            // a Remote one in the consume manifest. Omitted when there is none,
            // so a value that declares no dependency is unchanged on the wire.
            if (value.dependency() != nullptr)
                item["depends_on"] = value.dependency()->name();
            item["advertise_ms"] = value.advertisementPeriodMs_;
            if (value.hardwarePolicyDeclared_)
            {
                JsonObject hardware = item["hardware"].to<JsonObject>();
                hardware["poll_ms"] = value.hardwarePolicy_.pollMs;
                hardware["flags"] = value.hardwarePolicy_.flags;
                if ((value.hardwarePolicy_.flags & REPORT_HW_CONNECTION) != 0)
                    hardware["connected"] = value.hardwareConnected_;
                if (value.hardwarePolicy_.note.length() != 0)
                    hardware["note"] = value.hardwarePolicy_.note;
            }
        }
        else if (resource.kind_ == NetResourceType::EVENT)
        {
            // name, kind and type only. No access, dependency, advertisement or
            // hardware: an event has none of the state those describe.
            item["type"] = valueTypeName(static_cast<const NetEventResource &>(resource).payloadType_);
        }
        else
        {
            // Published whether or not payloads are checked: this is the
            // action describing itself.
            const NetActionResource &action = static_cast<const NetActionResource &>(resource);
            JsonArray args = item["arguments"].to<JsonArray>();
            for (size_t a = 0; a < action.argumentCount(); ++a)
            {
                JsonObject argument = args.add<JsonObject>();
                argument["name"] = action.argument(a).name;
                argument["type"] = valueTypeName(action.argument(a).type);
                argument["required"] = action.argument(a).required;
            }
        }
    }
}

// The compact manifest: positions instead of keys, enum values instead of
// names. The layout and the rules for changing it live in NetResources.h and
// are not restated here -- there must be one description of a wire format.
void ResourcesManager::buildPositionalManifest(JsonDocument &doc) const
{
    JsonArray root = doc.to<JsonArray>();
    root.add(ManifestEncodingVersion); // Position 0, frozen for all time.
    root.add(ResourceManifestVersion);
    JsonArray items = root.add<JsonArray>();

    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        if (!resource.isOwned())
            continue;
        JsonArray item = items.add<JsonArray>();
        // Kind first: it tells a reader which shape the rest of this array is.
        item.add(static_cast<uint8_t>(resource.kind_));
        item.add(resource.name_);

        if (resource.kind_ == NetResourceType::VALUE)
        {
            const NetValueResource &value = static_cast<const NetValueResource &>(resource);
            item.add(static_cast<uint8_t>(value.access_));
            item.add(static_cast<uint8_t>(value.valueType_));
            if (value.dependency() != nullptr)
                item.add(value.dependency()->name());
            else
                item.add(nullptr);
            item.add(value.advertisementPeriodMs_);
            if (!value.hardwarePolicyDeclared_)
                item.add(nullptr);
            else
            {
                JsonArray hardware = item.add<JsonArray>();
                hardware.add(value.hardwarePolicy_.pollMs);
                hardware.add(value.hardwarePolicy_.flags);
                const bool reportsConnection =
                    (value.hardwarePolicy_.flags & REPORT_HW_CONNECTION) != 0;
                if (reportsConnection)
                    hardware.add(value.hardwareConnected_);
                else if (value.hardwarePolicy_.note.length() != 0)
                    hardware.add(nullptr);
                if (value.hardwarePolicy_.note.length() != 0)
                    hardware.add(value.hardwarePolicy_.note);
            }
            continue;
        }

        if (resource.kind_ == NetResourceType::EVENT)
        {
            item.add(static_cast<uint8_t>(
                static_cast<const NetEventResource &>(resource).payloadType_));
            continue;
        }

        const NetActionResource &action = static_cast<const NetActionResource &>(resource);
        JsonArray args = item.add<JsonArray>();
        for (size_t a = 0; a < action.argumentCount(); ++a)
        {
            JsonArray argument = args.add<JsonArray>();
            argument.add(action.argument(a).name);
            argument.add(static_cast<uint8_t>(action.argument(a).type));
            argument.add(action.argument(a).required);
        }
    }
}

void ResourcesManager::buildNamedConsumeManifest(JsonDocument &doc) const
{
    doc["version"] = ConsumeManifestVersion;
    // Every Remote Resource, bound or not: a source-less one is not a
    // dependency, but it has to be discoverable or nothing can SOURCE it.
    JsonArray remotes = doc["remotes"].to<JsonArray>();
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        if (resource.isOwned())
            continue;
        JsonObject item = remotes.add<JsonObject>();
        item["name"] = resource.name_;
        item["bound"] = hasResolvedSource(resource);
        item["device"] = resource.ownerDevice_.deviceName;
        item["resource"] = resource.sourceResourceName_;
        item["kind"] = kindName(resource.kind_);
        if (resource.kind_ == NetResourceType::VALUE)
        {
            const NetValueResource &value = static_cast<const NetValueResource &>(resource);
            item["access"] = accessName(value.access_);
            item["type"] = valueTypeName(value.valueType_);
        }
        else if (resource.kind_ == NetResourceType::EVENT)
        {
            item["type"] = valueTypeName(static_cast<const NetEventResource &>(resource).payloadType_);
        }
        else
        {
            const NetActionResource &action = static_cast<const NetActionResource &>(resource);
            JsonArray args = item["arguments"].to<JsonArray>();
            for (size_t a = 0; a < action.argumentCount(); ++a)
            {
                JsonObject argument = args.add<JsonObject>();
                argument["name"] = action.argument(a).name;
                argument["type"] = valueTypeName(action.argument(a).type);
                argument["required"] = action.argument(a).required;
            }
        }
    }
}

void ResourcesManager::buildPositionalConsumeManifest(JsonDocument &doc) const
{
    JsonArray root = doc.to<JsonArray>();
    root.add(ConsumeManifestEncodingVersion);
    root.add(ConsumeManifestVersion);
    // Every Remote Resource exactly once. Bound entries derive consume edges.
    JsonArray remotes = root.add<JsonArray>();
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        if (resource.isOwned())
            continue;
        JsonArray item = remotes.add<JsonArray>();
        item.add(static_cast<uint8_t>(resource.kind_));
        item.add(resource.name_);
        item.add(hasResolvedSource(resource));
        item.add(resource.ownerDevice_.deviceName);
        item.add(resource.sourceResourceName_);
        if (resource.kind_ == NetResourceType::VALUE)
        {
            const NetValueResource &value = static_cast<const NetValueResource &>(resource);
            item.add(static_cast<uint8_t>(value.access_));
            item.add(static_cast<uint8_t>(value.valueType_));
        }
        else if (resource.kind_ == NetResourceType::EVENT)
        {
            item.add(static_cast<uint8_t>(
                static_cast<const NetEventResource &>(resource).payloadType_));
        }
        else
        {
            const NetActionResource &action = static_cast<const NetActionResource &>(resource);
            JsonArray args = item.add<JsonArray>();
            for (size_t a = 0; a < action.argumentCount(); ++a)
            {
                JsonArray argument = args.add<JsonArray>();
                argument.add(action.argument(a).name);
                argument.add(static_cast<uint8_t>(action.argument(a).type));
                argument.add(action.argument(a).required);
            }
        }
    }
}

bool ResourcesManager::serializeManifest(std::string &payload, DocumentFormat format) const
{
    // ArduinoJson 7 documents size themselves, growing through a chain of small
    // pools instead of one block fixed at construction. That deletes the
    // question this function used to have to answer -- how big a manifest is
    // about to be -- and with it the 16KB contiguous request that answer
    // defaulted to. It also removes the failure mode: there is no capacity to
    // overflow, so a manifest can no longer be silently dropped for being
    // larger than a guess made before it was built.
    JsonDocument doc;
    const bool packed = format == DocumentFormat::MSGPACK;
    if (packed)
        buildPositionalManifest(doc);
    else
        buildNamedManifest(doc);

    // All or nothing. A manifest is retained, so a short one is not a failure
    // that gets retried -- it is a lie that stays on the broker, and every
    // reader that later asks what this device offers is told the truncated
    // answer. Refusing leaves the previous manifest up, which is at worst out
    // of date rather than wrong.
    const size_t measured = packed ? measureMsgPack(doc) : measureJson(doc);
    const PayloadResult outcome = serializeWholeDocument(
        doc, packed ? DocumentFormat::MSGPACK : DocumentFormat::JSON, payload);
    if (outcome != PayloadResult::Complete)
    {
        LOG_WARNING("RM", "Not publishing the %s manifest (%u bytes): %s "
                          "(8bit heap free=%u largest=%u)",
                    packed ? "MessagePack" : "JSON", (unsigned)measured,
                    describePayloadResult(outcome),
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return false;
    }

    // The protocol ceiling is still enforced, just on the finished document
    // rather than on a guess made before building it: a manifest too large to
    // publish is a real condition, a pool too small to build one is not.
    if (payload.length() > MaxManifestLength)
    {
        LOG_WARNING("RM", "Manifest is %u bytes, over the %u-byte ceiling; publishing nothing",
                    (unsigned)payload.length(), (unsigned)MaxManifestLength);
        payload = std::string();
        return false;
    }
    return true;
}

bool ResourcesManager::serializeConsumeManifest(std::string &payload, DocumentFormat format) const
{
    JsonDocument doc;
    const bool packed = format == DocumentFormat::MSGPACK;
    if (packed)
        buildPositionalConsumeManifest(doc);
    else
        buildNamedConsumeManifest(doc);
    if (serializeWholeDocument(doc, packed ? DocumentFormat::MSGPACK : DocumentFormat::JSON,
                               payload) != PayloadResult::Complete ||
        payload.length() > MaxManifestLength)
    {
        payload = std::string();
        return false;
    }
    return true;
}

bool ResourcesManager::publishState(NetValueResource &resource)
{
    if (publisher_ == nullptr || !resource.isOwned() || !resource.hasAuthoritativeValue_ ||
        !resource.available_ || resource.advertisementPeriodMs_ < 0 ||
        !hasResolvedSource(resource))
        return false;
    // The wire format is the codec's own representation: "23.5", "true", raw
    // string. The declared type is already in the manifest. Empty would read as
    // a deletion, and the size limit holds however the value got here.
    const std::string encoded = resource.encodedValue();
    if (encoded.length() == 0 || encoded.length() > MaxValueLength)
    {
        LOG_WARNING("RM", "Not publishing '%s': encoded length %u is outside 1..%u",
                    resource.name_.c_str(), (unsigned)encoded.length(), (unsigned)MaxValueLength);
        return false;
    }
    const bool published = publisher_->publish(
        resolveResourceTopic(resource, ResourceTopicOperation::STATE), encoded, true);
    const uint32_t now = static_cast<uint32_t>(NightMare::Platform::monotonicMillis());
    if (published)
    {
        resource.lastAdvertisementMs_ = now;
        resource.advertisementRetryScheduled_ = false;
    }
    else
    {
        resource.nextAdvertisementRetryMs_ = now + NetResourceAdvertisementRetryMs;
        resource.advertisementRetryScheduled_ = true;
    }
    return published;
}

bool ResourcesManager::withdrawState(NetValueResource &resource)
{
    if (publisher_ == nullptr || !resource.isOwned() || !hasResolvedSource(resource))
    {
        resource.withdrawalPending_ = true;
        return false;
    }
    const bool published = publisher_->publish(
        resolveResourceTopic(resource, ResourceTopicOperation::STATE), std::string(), true);
    const uint32_t now = static_cast<uint32_t>(NightMare::Platform::monotonicMillis());
    resource.withdrawalPending_ = !published;
    resource.advertisementRetryScheduled_ = !published;
    if (!published)
        resource.nextAdvertisementRetryMs_ = now + NetResourceAdvertisementRetryMs;
    return published;
}

ActionResult ResourcesManager::listResources() const
{
    auto displayName = [](const NetResource &resource) -> std::string
    {
        return resource.name_.length() == 0 ? std::string("<unnamed>") : resource.name_;
    };
    auto displayOwner = [](const NetResource &resource) -> std::string
    {
        if (resource.isOwned())
            return std::string("self");
        const std::string &owner = resolveResourceOwner(resource);
        return owner.length() == 0 ? std::string("-") : owner;
    };
    // The value type of a Value, the payload type of an Event; an Action has neither.
    auto displayPayloadType = [](const NetResource &resource) -> std::string
    {
        if (resource.kind_ == NetResourceType::VALUE)
            return valueTypeName(static_cast<const NetValueResource &>(resource).valueType_);
        if (resource.kind_ == NetResourceType::EVENT)
            return valueTypeName(static_cast<const NetEventResource &>(resource).payloadType_);
        return "-";
    };
    auto displayValue = [](const NetResource &resource) -> std::string
    {
        // An event has no value to show, only its role, where a Remote one
        // listens, and when it last happened.
        if (resource.kind_ == NetResourceType::EVENT)
        {
            std::string description = resource.isOwned() ? "managed" : "remote";
            if (!resource.isOwned())
            {
                description += " source=";
                if (sourceConfigured(resource))
                {
                    description += resource.ownerDevice_.deviceName;
                    description += '/';
                    description += resource.sourceResourceName_;
                }
                else
                    description += '-';
            }
            description += " last_update_ms=";
            description += std::to_string(static_cast<const NetEventResource &>(resource).lastUpdateMs_);
            return description;
        }

        std::string value;
        if (resource.kind_ == NetResourceType::ACTION)
            value = "-";
        else
        {
            const NetValueResource &typed = static_cast<const NetValueResource &>(resource);
            value = typed.hasValueImpl() ? typed.encodedCurrentValue()
                                         : std::string("<unavailable>");
            NightMare::Text::replaceAll(value, "\r", "\\r");
            NightMare::Text::replaceAll(value, "\n", "\\n");
            NightMare::Text::replaceAll(value, "\t", "\\t");
        }
        return value;
    };

    size_t typeWidth = 4;
    size_t nameWidth = 4;
    size_t payloadWidth = 4;
    size_t ownerWidth = 5;
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        const size_t typeLength = strlen(kindName(resource.kind_));
        const size_t nameLength = displayName(resource).length();
        if (typeLength > typeWidth)
            typeWidth = typeLength;
        if (nameLength > nameWidth)
            nameWidth = nameLength;
        const size_t payloadLength = displayPayloadType(resource).length();
        if (payloadLength > payloadWidth)
            payloadWidth = payloadLength;
        const size_t ownerLength = displayOwner(resource).length();
        if (ownerLength > ownerWidth)
            ownerWidth = ownerLength;
    }

    std::string response;
    auto appendColumn = [&response](const std::string &text, size_t width)
    {
        response += text;
        for (size_t i = text.length(); i < width; ++i)
            response += ' ';
    };
    appendColumn("KIND", typeWidth);
    response += "  ";
    appendColumn("NAME", nameWidth);
    response += "  ";
    appendColumn("TYPE", payloadWidth);
    response += "  ";
    appendColumn("OWNER", ownerWidth);
    response += "  VALUE";
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        response += '\n';
        appendColumn(kindName(resource.kind_), typeWidth);
        response += "  ";
        appendColumn(displayName(resource), nameWidth);
        response += "  ";
        appendColumn(displayPayloadType(resource), payloadWidth);
        response += "  ";
        appendColumn(displayOwner(resource), ownerWidth);
        response += "  ";
        response += displayValue(resource);
        if (response.length() > MaxManifestLength)
            return {false, std::string("Resource list too large")};
    }
    return {true, response};
}

bool ResourcesManager::announceAll()
{
    bool published = publishManifest();
    if (!publishConsumeManifest())
        published = false;
    if (!publishResourceStates())
        published = false;
    return published;
}

bool ResourcesManager::publishResourceStates()
{
    bool published = true;
    for (int i = 0; i < resourceCount_; ++i)
    {
        NetResource *resource = resources_[i];
        if (!resource->isOwned() || resource->kind_ != NetResourceType::VALUE)
            continue;
        NetValueResource &value = *static_cast<NetValueResource *>(resource);
        if (value.hasAuthoritativeValue_ && value.available_ &&
            value.advertisementPeriodMs_ >= 0 && !publishState(value))
            published = false;
    }
    return published;
}

bool ResourcesManager::withdrawIdentity(const std::string &oldDeviceName)
{
    // Never the running identity: that data is live, not leftover.
    if (publisher_ == nullptr || !DeviceIdentity::validDeviceName(oldDeviceName) ||
        oldDeviceName == gDeviceIdentity.getDeviceName())
        return false;

    // Explicit old addresses; the resources themselves keep the current identity.
    bool withdrawn = true;
    for (int i = 0; i < resourceCount_; ++i)
    {
        const NetResource &resource = *resources_[i];
        if (!resource.isOwned() || resource.kind_ != NetResourceType::VALUE ||
            !validSegment(resource.name_))
            continue;
        if (!publisher_->publish(resolveResourceTopic(oldDeviceName, resource.name_,
                                                      ResourceTopicOperation::STATE),
                                 std::string(), true))
            withdrawn = false;
    }
    // This protocol pass deliberately adds no document-topic migration or
    // tombstoning. Actions and events are transient; document cleanup remains
    // outside this operation.
    return withdrawn;
}

SendResult ResourcesManager::setValue(NetValueResource &resource, const std::string &encoded)
{
    if (resource.resourceManager_ != this)
        return SendCode::NotBound;
    if (encoded.length() == 0 || encoded.length() > MaxValueLength)
        return SendCode::BadSize;

    if (!resource.isOwned())
    {
        // A remote write only counts once the connection took it; otherwise the
        // caller would start an optimistic window over a request nobody sent.
        if (resource.access_ != AccessPolicy::READ_WRITE)
            return SendCode::NotWritable;
        if (!hasResolvedSource(resource))
            return SendCode::NotBound;
        const SendCode state = ownerState(resource.ownerDevice_.deviceName);
        if (state != SendCode::Sent)
            return state;
        if (publisher_ == nullptr ||
            !publisher_->publish(resolveResourceTopic(resource, ResourceTopicOperation::SET),
                                 encoded, false))
            return SendCode::NotConnected;
        return SendCode::Sent;
    }

    // Local truth does not depend on advertisement policy or the network.
    // Publication is best-effort; a successful send resets the refresh age.
    (void)encoded;
    if (resource.available_)
    {
        publishState(resource);
        propagateToDependents(resource);
    }
    return SendCode::Sent;
}

bool ResourcesManager::setAvailability(NetValueResource &resource, bool available)
{
    if (resource.resourceManager_ != this || !resource.isOwned())
        return false;
    if (resource.available_ == available)
        return true;
    resource.available_ = available;
    if (!available)
    {
        withdrawState(resource);
        withdrawFromDependents(resource);
        return true;
    }
    resource.withdrawalPending_ = false;
    if (resource.hasAuthoritativeValue_)
    {
        publishState(resource);
        propagateToDependents(resource);
    }
    return true;
}

bool ResourcesManager::setAdvertisementPolicy(NetValueResource &resource,
                                              int32_t milliseconds)
{
    if (resource.resourceManager_ != this || !resource.isOwned())
        return false;
    if (!persistAdvertisementPolicy(resource, milliseconds))
        return false;
    const int32_t previous = resource.advertisementPeriodMs_;
    resource.advertisementPeriodMs_ = milliseconds;
    resource.advertisementPolicyKnown_ = true;
    if (!publishManifest())
        LOG_WARNING("RM", "Advertisement policy manifest queued for retry");
    if (milliseconds < 0)
        withdrawState(resource);
    else
    {
        resource.withdrawalPending_ = false;
        if (previous < 0 && resource.available_ && resource.hasAuthoritativeValue_)
            publishState(resource);
    }
    return true;
}

bool ResourcesManager::setHardwarePolicy(NetValueResource &resource,
                                         const HardwarePolicy &policy)
{
    if (resource.resourceManager_ != this || !resource.isOwned() ||
        policy.note.length() > NetResourceHardwareNoteMaxLength)
        return false;
    resource.hardwarePolicy_ = policy;
    resource.hardwareDefaultPollMs_ = policy.pollMs;
    resource.hardwarePolicyDeclared_ = true;
    if (resourceSettingsLoaded_ && !restoreResourceSettings(resource))
        return false;
    if (!publishManifest())
        LOG_WARNING("RM", "Hardware policy manifest queued for retry");
    return true;
}

bool ResourcesManager::setHardwareConnected(NetValueResource &resource, bool connected)
{
    if (resource.resourceManager_ != this || !resource.isOwned() ||
        !resource.hardwarePolicyDeclared_ ||
        (resource.hardwarePolicy_.flags & REPORT_HW_CONNECTION) == 0)
        return false;
    if (resource.hardwareConnected_ == connected)
        return true;
    resource.hardwareConnected_ = connected;
    if (!publishManifest())
        LOG_WARNING("RM", "Hardware connection manifest queued for retry");
    return true;
}

bool ResourcesManager::setPollOverride(NetValueResource &resource, int32_t milliseconds)
{
    if (resource.resourceManager_ != this || !resource.isOwned() ||
        !resource.hardwarePolicyDeclared_ ||
        (resource.hardwarePolicy_.flags & CONFIGURABLE_POLL) == 0 ||
        (milliseconds < 0 && (resource.hardwarePolicy_.flags & CAN_DISABLE) == 0))
        return false;
    if (!persistPollOverride(resource, milliseconds))
        return false;
    resource.hardwarePolicy_.pollMs = milliseconds;
    if (!publishManifest())
        LOG_WARNING("RM", "Hardware poll manifest queued for retry");
    return true;
}

bool ResourcesManager::resetPollOverride(NetValueResource &resource)
{
    if (resource.resourceManager_ != this || !resource.isOwned() ||
        !resource.hardwarePolicyDeclared_ ||
        (resource.hardwarePolicy_.flags & CONFIGURABLE_POLL) == 0 ||
        !removePollOverride(resource))
        return false;
    resource.hardwarePolicy_.pollMs = resource.hardwareDefaultPollMs_;
    if (!publishManifest())
        LOG_WARNING("RM", "Hardware poll manifest queued for retry");
    return true;
}

void ResourcesManager::tick()
{
    const uint32_t now = static_cast<uint32_t>(NightMare::Platform::monotonicMillis());
    if (manifestDirty_ && static_cast<int32_t>(now - nextManifestRetryMs_) >= 0)
    {
        publishManifest();
        return;
    }
    if (resourceCount_ == 0)
        return;
    if (housekeepingCursor_ >= static_cast<size_t>(resourceCount_))
        housekeepingCursor_ = 0;
    NetResource *resource = resources_[housekeepingCursor_++];
    if (resource->kind_ != NetResourceType::VALUE)
        return;

    NetValueResource &value = *static_cast<NetValueResource *>(resource);
    const bool retryScheduled = value.advertisementRetryScheduled_;
    const bool retryReady = !value.advertisementRetryScheduled_ ||
                            static_cast<int32_t>(now - value.nextAdvertisementRetryMs_) >= 0;

    if (value.isOwned())
    {
        if (value.withdrawalPending_)
        {
            if (retryReady)
                withdrawState(value);
            return;
        }
        if (publisher_ == nullptr || value.advertisementPeriodMs_ < 0 || !value.available_ ||
            !value.hasAuthoritativeValue_ || !retryReady)
            return;
        if (retryScheduled || (value.advertisementPeriodMs_ > 0 &&
            static_cast<uint32_t>(now - value.lastAdvertisementMs_) >=
                static_cast<uint32_t>(value.advertisementPeriodMs_)))
            publishState(value);
        return;
    }

    if (value.available_ && value.hasAuthoritativeValue_ &&
        value.advertisementPolicyKnown_ &&
        value.advertisementPeriodMs_ > 0 &&
        static_cast<uint32_t>(now - value.lastUpdateMs_) >=
            static_cast<uint32_t>(value.advertisementPeriodMs_) * 2UL)
        value.freshness_ = ResourceFreshness::STALE;
}

// Every value that declared this one as its dependency now holds the same
// value and says so. Declaring the relationship is the whole point: the
// application writes the source and nothing else.
//
// One level, deliberately. A dependent is not treated as a source in turn, so
// a chain a -> b -> c stops at b and a cycle cannot spin. Chain resolution is
// a protocol feature that does not exist yet, and until it does, a mirror of a
// mirror is a declaration the application should not be making.
//
// A linear scan of the registry, with no reverse index: at most a hundred
// resources, only on an authoritative change, and the alternative costs
// permanent RAM to save a walk that is already cheap.
void ResourcesManager::propagateToDependents(const NetValueResource &source)
{
    const std::string encoded = source.encodedCurrentValue();
    if (encoded.length() == 0 || encoded.length() > MaxValueLength)
        return;

    for (int i = 0; i < resourceCount_; ++i)
    {
        NetResource *candidate = resources_[i];
        if (candidate->kind_ != NetResourceType::VALUE || !candidate->isOwned())
            continue;
        NetValueResource &dependent = *static_cast<NetValueResource *>(candidate);
        if (dependent.dependency_ != &source)
            continue;

        // The owner path, not the write path: the source changing underneath a
        // ManagedState is not a request to change it, so onWrite must not see
        // it. setDependency() already checked that the two agree on the type,
        // so a failure here is a codec refusing its own encoding.
        dependent.available_ = true;
        if (!dependent.applyEncodedOwnerValue(encoded))
        {
            LOG_WARNING("RM", "Could not mirror '%s' into '%s'", source.name_.c_str(),
                        dependent.name_.c_str());
            continue;
        }
        publishState(dependent);
    }
}

// The other half of mirroring: a dependent that claims to be the same value as
// its source cannot go on advertising one after the source stops having one.
//
// Without this, a withdrawn source leaves the dependent's retained /state on
// the broker looking perfectly valid, and every consumer that does not resolve
// depends_on for itself reads a value nothing stands behind any more.
//
// The decoded value stays readable locally. What is withdrawn is the claim
// that it is current: the resource becomes unavailable -- so a reconnect does
// not re-announce it -- and its retained state is tombstoned.
void ResourcesManager::withdrawFromDependents(const NetValueResource &source)
{
    for (int i = 0; i < resourceCount_; ++i)
    {
        NetResource *candidate = resources_[i];
        if (candidate->kind_ != NetResourceType::VALUE || !candidate->isOwned())
            continue;
        NetValueResource &dependent = *static_cast<NetValueResource *>(candidate);
        if (dependent.dependency_ != &source)
            continue;

        dependent.available_ = false;
        withdrawState(dependent);
    }
}

SendResult ResourcesManager::invoke(NetActionResource &resource, const std::string &payload)
{
    // Only a remote action is dispatched; a managed one is executed instead.
    if (resource.resourceManager_ != this || resource.isOwned() || !hasResolvedSource(resource))
        return SendCode::NotBound;
    if (payload.length() > MaxValueLength)
        return SendCode::BadSize;
#if NM_ENABLE_ACTION_PAYLOAD_ASSERTION
    // Only against a schema this caller chose to declare. None is the normal
    // case and is never itself a failure, nor is a manifest never received.
    if (resource.hasSchema())
    {
        std::string error;
        if (!assertActionPayload(resource, payload, error))
        {
            LOG_WARNING("RM", "Not invoking '%s/%s': %s", resource.ownerDevice_.deviceName.c_str(),
                        resource.name_.c_str(), error.c_str());
            return SendCode::BadArgs;
        }
    }
#endif
    const SendCode state = ownerState(resource.ownerDevice_.deviceName);
    if (state != SendCode::Sent)
        return state;
    if (publisher_ == nullptr ||
        !publisher_->publish(resolveResourceTopic(resource, ResourceTopicOperation::INVOKE),
                             payload, false))
        return SendCode::NotConnected;
    return SendCode::Sent;
}

bool ResourcesManager::fire(NetEventResource &resource, const std::string &encoded)
{
    if (resource.resourceManager_ != this || !resource.isOwned() || encoded.length() == 0 ||
        encoded.length() > MaxValueLength)
        return false;
    // Transient on purpose: retain would make the broker replay an old
    // occurrence to every late subscriber, which is state, not an event.
    if (publisher_ == nullptr || !hasResolvedSource(resource))
        return false;
    return publisher_->publish(resolveResourceTopic(resource, ResourceTopicOperation::EVENT),
                               encoded, false);
}

ActionResult ResourcesManager::executeAction(NetActionResource &action, const std::string &canonicalPayload)
{
    if (!action.isOwned())
        return {false, std::string("not implemented by this device")};
    if (canonicalPayload.length() > MaxValueLength)
        return {false, std::string("payload too large")};
#if NM_ENABLE_ACTION_PAYLOAD_ASSERTION
    // A managed action always has a declaration, even an empty one: zero
    // arguments still means "an empty payload or a JSON object".
    std::string error;
    if (!assertActionPayload(action, canonicalPayload, error))
        return {false, error};
#endif
    return action.execute(canonicalPayload);
}

ActionResult ResourcesManager::executeCommand(const std::string &expression)
{
    LOG("RM", "Executing command: '%s'", expression.c_str());
    const ParsedCommand command = parseCommand(expression);
    if (expression.length() == 0)
        return {false, std::string("Usage: >list | >manifest | >drop <name|owner/name> | >raw <topic> [payload] | > <name|owner/name> [verb [payload]]")};

    if (command.internalSyntax)
    {
        if (command.internalCommand == InternalCommands::LIST)
        {
            std::string arguments = command.payload;
            NightMare::Text::trim(arguments);
            if (arguments.length() != 0)
                return {false, std::string("Usage: >list")};
            return listResources();
        }

        if (command.internalCommand == InternalCommands::MANIFEST)
        {
            // Binary MessagePack is not useful through a text response. Asking
            // for it republishes the retained compact manifest instead.
            std::string arguments = command.payload;
            NightMare::Text::trim(arguments);
            size_t position = 0;
            std::string first = commandToken(arguments, position);
            std::string firstUpper = first;
            NightMare::Text::toUpper(firstUpper);
            const bool explicitPublish = firstUpper == "PUBLISH";
            std::string formatArgument = explicitPublish ? commandToken(arguments, position) : first;
            std::string extra = position < arguments.length() ? NightMare::Text::slice(arguments, position) : std::string();
            NightMare::Text::trim(extra);
            if (extra.length() != 0)
                return {false, std::string("Usage: >manifest [publish] [json|msgpack]")};

            if (explicitPublish && formatArgument.length() == 0)
            {
                const bool published = publishManifest();
                return {published, published ? std::string("Republished.")
                                             : std::string("Manifest publish failed.")};
            }

            DocumentFormat format = DocumentFormat::MSGPACK;
            if (!parseDocumentFormat(formatArgument, format))
                return {false, std::string("Usage: >manifest [publish] [json|msgpack]")};

            if (explicitPublish || format == DocumentFormat::MSGPACK)
            {
                const bool published = publishManifest(format);
                return {published, published ? std::string("Republished.")
                                             : std::string("Manifest publish failed.")};
            }

            std::string manifest;
            if (!serializeManifest(manifest, format))
                return {false, std::string("Could not serialize manifest")};
            return {true, manifest};
        }

        if (command.internalCommand == InternalCommands::DROP)
        {
            size_t position = 0;
            const std::string name = commandToken(command.payload, position);
            std::string extra = position < command.payload.length()
                               ? NightMare::Text::slice(command.payload, position)
                               : std::string();
            NightMare::Text::trim(extra);
            if (name.length() == 0 || extra.length() != 0)
                return {false, std::string("Usage: >drop <name|owner/name>")};

            bool ambiguous = false;
            NetResource *resource = findCommandResource(name, ambiguous);
            if (ambiguous)
                return {false, std::string("Resource name is ambiguous; use owner/name")};
            if (resource == nullptr)
                return {false, std::string("Resource not found")};

            unbindResource(resource);
            return {true, std::string("Dropped resource: ") + name};
        }

        if (command.internalCommand == InternalCommands::RAW)
        {
            if (command.target.length() == 0)
                return {false, std::string("Usage: >raw <topic> [payload]")};
            const bool consumed = handleIngressMessage(command.target, command.payload);
            return {consumed, consumed ? std::string("OK") : std::string("Resource topic not consumed")};
        }

        return {false, std::string("Unknown resource-manager action: ") + command.internalAction};
    }

    if (command.target.length() == 0)
        return {false, std::string("Usage: > <name|owner/name> [get|set|invoke|source|advertise|poll] [payload]")};

    auto invokeAction = [this](NetActionResource &action, const std::string &payload) -> ActionResult
    {
        if (action.isOwned())
        {
            ActionResult result = executeAction(action, payload);
            if (result.result.length() == 0)
                result.result = result.success ? std::string("OK") : std::string("Action failed");
            return result;
        }
        const SendResult sent = invoke(action, payload);
        return {sent, sent ? std::string("OK") : std::string("Not sent: ") + sent.text()};
    };

    bool ambiguous = false;
    NetResource *resource = findCommandResource(command.target, ambiguous);
    if (ambiguous)
        return {false, std::string("Resource name is ambiguous; use owner/name")};
    if (resource == nullptr)
        return {false, std::string("Resource not found")};

    std::string verb = command.verb;
    NightMare::Text::toUpper(verb);
    if (verb.length() == 0)
    {
        if (resource->kind_ == NetResourceType::ACTION)
            return invokeAction(*static_cast<NetActionResource *>(resource), std::string());

        // There is no payload to return: an event is not state. Describe it.
        if (resource->kind_ == NetResourceType::EVENT)
        {
            std::string description = "EVENT ";
            description += resource->name_;
            description += " last_update_ms=";
            description += std::to_string(static_cast<NetEventResource *>(resource)->lastUpdateMs_);
            return {true, description};
        }

        NetValueResource &value = *static_cast<NetValueResource *>(resource);
        if (!value.hasValueImpl())
            return {false, std::string("Value unavailable")};
        return {true, value.encodedCurrentValue()};
    }

    if (verb == "SOURCE")
    {
        if (resource->isOwned())
            return {false, std::string("SOURCE requires a Remote resource")};

        std::string payload = command.payload;
        NightMare::Text::trim(payload);
        if (payload.length() == 0)
        {
            if (!sourceConfigured(*resource))
                return {true, std::string("CLEAR")};
            return {true, resource->ownerDevice_.deviceName + '/' +
                              resource->sourceResourceName_};
        }

        std::string owner;
        std::string sourceName;
        std::string upper = payload;
        NightMare::Text::toUpper(upper);
        bool clear = upper == "CLEAR";
        bool valid = clear;

        if (!clear && payload[0] == '{')
        {
            JsonDocument doc;
            if (!deserializeJson(doc, payload) && doc.is<JsonObject>())
            {
                JsonObjectConst object = doc.as<JsonObjectConst>();
                if (object["source"].is<const char *>())
                {
                    std::string encoded = object["source"].as<std::string>();
                    NightMare::Text::trim(encoded);
                    std::string encodedUpper = encoded;
                    NightMare::Text::toUpper(encodedUpper);
                    clear = encodedUpper == "CLEAR";
                    valid = clear || parseSourceAddress(encoded, owner, sourceName);
                }
                else if (object["owner"].is<const char *>() &&
                         object["resource"].is<const char *>())
                {
                    owner = object["owner"].as<std::string>();
                    sourceName = object["resource"].as<std::string>();
                    NightMare::Text::trim(owner);
                    NightMare::Text::trim(sourceName);
                    valid = DeviceIdentity::validDeviceName(owner) && validSegment(sourceName);
                }
            }
        }
        else if (!clear)
            valid = parseSourceAddress(payload, owner, sourceName);

        if (!valid)
            return {false, std::string("SOURCE expects OWNER/RESOURCE, CLEAR, or a source object")};
        if (!configureRemoteSource(*resource, clear ? std::string() : owner,
                                   clear ? std::string() : sourceName))
            return {false, std::string("Could not save or apply source")};
        return {true, clear ? std::string("CLEAR") : owner + '/' + sourceName};
    }

    if (verb == "GET")
    {
        if (resource->kind_ != NetResourceType::VALUE)
            return {false, std::string("GET requires a value resource")};
        std::string unexpected = command.payload;
        NightMare::Text::trim(unexpected);
        if (unexpected.length() != 0)
            return {false, std::string("GET does not accept a payload")};

        NetValueResource &value = *static_cast<NetValueResource *>(resource);
        if (!value.hasValueImpl())
            return {false, std::string("Value unavailable")};
        return {true, value.encodedCurrentValue()};
    }

    if (verb == "ADVERTISE")
    {
        if (resource->kind_ != NetResourceType::VALUE || !resource->isOwned())
            return {false, std::string("ADVERTISE requires a Managed value resource")};
        std::string payload = command.payload;
        NightMare::Text::trim(payload);
        NetValueResource &value = *static_cast<NetValueResource *>(resource);
        if (payload.length() == 0)
            return {true, std::to_string(value.advertisementPeriodMs_)};
        int32_t milliseconds = 0;
        if (!NetCodec<int32_t>::decode(payload, milliseconds))
            return {false, std::string("ADVERTISE expects signed milliseconds")};
        if (milliseconds < 0)
            milliseconds = NetResourceAdvertisementDisabled;
        if (!setAdvertisementPolicy(value, milliseconds))
            return {false, std::string("Could not persist advertisement setting")};
        return {true, std::to_string(milliseconds)};
    }

    if (verb == "POLL")
    {
        if (resource->kind_ != NetResourceType::VALUE || !resource->isOwned())
            return {false, std::string("POLL requires a Managed value resource")};
        NetValueResource &value = *static_cast<NetValueResource *>(resource);
        if (!value.hardwarePolicyDeclared_)
            return {false, std::string("POLL requires a hardware policy")};
        std::string payload = command.payload;
        NightMare::Text::trim(payload);
        if (payload.length() == 0)
            return {true, std::to_string(value.hardwarePolicy_.pollMs)};
        std::string upper = payload;
        NightMare::Text::toUpper(upper);
        if (upper == "RESET")
        {
            if ((value.hardwarePolicy_.flags & CONFIGURABLE_POLL) == 0)
                return {false, std::string("POLL is not configurable")};
            if (!resetPollOverride(value))
                return {false, std::string("Could not reset poll override")};
            return {true, std::to_string(value.hardwarePolicy_.pollMs)};
        }
        int32_t milliseconds = 0;
        if (!NetCodec<int32_t>::decode(payload, milliseconds))
            return {false, std::string("POLL expects signed milliseconds or RESET")};
        if ((value.hardwarePolicy_.flags & CONFIGURABLE_POLL) == 0)
            return {false, std::string("POLL is not configurable")};
        if (milliseconds < 0 && (value.hardwarePolicy_.flags & CAN_DISABLE) == 0)
            return {false, std::string("POLL cannot disable this hardware")};
        if (!setPollOverride(value, milliseconds))
            return {false, std::string("Could not persist poll override")};
        return {true, std::to_string(milliseconds)};
    }

    if (verb == "SET")
    {
        if (resource->kind_ != NetResourceType::VALUE)
            return {false, std::string("SET requires a value resource")};
        if (command.payload.length() == 0)
            return {false, std::string("SET requires a payload")};
        if (command.payload.length() > MaxValueLength)
            return {false, std::string("Payload too large")};

        NetValueResource &value = *static_cast<NetValueResource *>(resource);
        if (value.isOwned())
        {
            if (!applyManagedWrite(value, command.payload))
                return {false, std::string("Value write rejected")};
            return {true, value.encodedCurrentValue()};
        }
        const SendResult sent = value.requestEncodedValue(command.payload);
        return {sent, sent ? std::string("OK") : std::string("Not sent: ") + sent.text()};
    }

    if (verb != "INVOKE" && verb != "ACTION")
        return {false, std::string("Unknown resource verb: ") + command.verb};
    if (resource->kind_ != NetResourceType::ACTION)
        return {false, std::string("INVOKE requires an action resource")};

    if (command.payload.length() > MaxValueLength)
        return {false, std::string("Payload too large")};
    return invokeAction(*static_cast<NetActionResource *>(resource), command.payload);
}

bool ResourcesManager::applyRemoteState(NetValueResource &value, const std::string &message)
{
    if (message.length() == 0)
    {
        // The retained state was deleted. The last known value stays readable;
        // only setSource() discards it, because only that changes what the
        // resource represents.
        value.available_ = false;
        // Anything mirroring this value has just lost its authority too.
        withdrawFromDependents(value);
        return true;
    }
    if (message.length() > MaxValueLength)
    {
        LOG_WARNING("RM", "Ignored oversized state for '%s/%s' (%u bytes)",
                    value.ownerDevice_.deviceName.c_str(), value.sourceResourceName_.c_str(),
                    (unsigned)message.length());
        return false;
    }
    // The decode belongs to NetValue<T>/NetCodec<T>, never here.
    if (!value.applyEncodedOwnerValue(message))
    {
        LOG_WARNING("RM", "Ignored undecodable state for '%s/%s'",
                    value.ownerDevice_.deviceName.c_str(), value.sourceResourceName_.c_str());
        return false;
    }
    propagateToDependents(value);
    return true;
}

bool ResourcesManager::applyManagedWrite(NetValueResource &value, const std::string &message)
{
    if (value.access_ != AccessPolicy::READ_WRITE)
    {
        LOG_WARNING("RM", "Ignored write to read-only '%s'", value.name_.c_str());
        return false;
    }
    if (message.length() > MaxValueLength)
    {
        LOG_WARNING("RM", "Ignored oversized write to '%s' (%u bytes)", value.name_.c_str(),
                    (unsigned)message.length());
        return false;
    }
    // Rejected or undecodable: state is unchanged, so there is nothing to publish.
    if (!value.applyEncodedWrite(message))
    {
        LOG("RM", "Write to '%s' was not applied", value.name_.c_str());
        return false;
    }
    publishState(value);
    if (value.available_)
        propagateToDependents(value);
    return true;
}

// An occurrence is delivered or dropped, never kept. Unlike a state there is no
// deletion marker to honour and no previous value to compare against, so an
// identical payload is a second occurrence and calls the handler again. An
// empty payload cannot be an encoded T (fire() never sends one), so it is
// treated as malformed along with anything the codec refuses.
bool ResourcesManager::applyRemoteEvent(NetEventResource &event, const std::string &message)
{
    if (message.length() == 0 || message.length() > MaxValueLength)
    {
        LOG_WARNING("RM", "Ignored event for '%s/%s': payload length %u is outside 1..%u",
                    event.ownerDevice_.deviceName.c_str(), event.sourceResourceName_.c_str(),
                    (unsigned)message.length(), (unsigned)MaxValueLength);
        return false;
    }
    if (!event.applyEncodedEvent(message))
    {
        LOG_WARNING("RM", "Ignored undecodable event for '%s/%s'",
                    event.ownerDevice_.deviceName.c_str(), event.sourceResourceName_.c_str());
        return false;
    }
    return true;
}

// The JSON manifest, for a handler that asked for it. Nothing in the library
// reads this topic any more -- verification moved to the compact encoding -- so
// this path exists to hand a validated payload to a consumer and does nothing
// else with it.
//
// A manifest is description: it feeds discovery and compatibility diagnostics
// and nothing else. Value freshness belongs to /state alone, so no outcome here
// (missing, mismatched, withdrawn or malformed) touches it, and nothing here
// gates /state, /set or /invoke. Whether the message belongs to this Manager is
// decided by handleIngressMessage(), not here.
void ResourcesManager::applyOtherDeviceManifest(const std::string &deviceName, const std::string &message)
{
    if (message.length() > MaxManifestLength)
    {
        LOG_WARNING("RM", "Ignored oversized manifest from '%s' (%u bytes)", deviceName.c_str(),
                    (unsigned)message.length());
        return;
    }

    // An empty retained manifest withdraws the declarations, and nothing more:
    // values keep whatever freshness their own /state gave them. Discovery
    // consumers still need to hear about it, so it counts as valid.
    if (message.length() == 0)
    {
        if (manifestHandler_ != nullptr)
            manifestHandler_(deviceName, message);
        return;
    }

    JsonDocument doc;
    const DeserializationError error = deserializeJson(doc, message);
    // Running out of room is reported apart from bad data on purpose. They have
    // nothing to do with each other -- one is this device's problem and the
    // other is the sender's -- and a single "malformed" for both sends whoever
    // reads the log to inspect a manifest that was perfectly good.
    //
    // Under ArduinoJson 7 this is a genuine out-of-memory rather than a pool
    // guessed too small: the document grows in small pools as it parses, so
    // reaching here means the heap could not spare even those. The heap is read
    // where the failure happens, on the MQTT task in the middle of the connect
    // burst, because by the time any periodic sample looks the moment is gone.
    if (error == DeserializationError::NoMemory)
    {
        LOG_WARNING("RM", "Out of memory parsing the manifest from '%s' (%u bytes of JSON; "
                          "8bit heap free=%u largest=%u)",
                    deviceName.c_str(), (unsigned)message.length(),
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return;
    }
    if (error || !doc["resources"].is<JsonArray>())
    {
        // Not valid data, so the handler, which is promised only valid data, is not called.
        LOG_WARNING("RM", "Ignored malformed manifest from '%s'", deviceName.c_str());
        return;
    }

    manifestHandler_(deviceName, message);
}

void ResourcesManager::applyAdvertisementMetadata(const std::string &deviceName,
                                                  JsonArrayConst items)
{
    for (int i = 0; i < resourceCount_; ++i)
    {
        NetResource *resource = resources_[i];
        if (resource->isOwned() || resource->kind_ != NetResourceType::VALUE ||
            resource->ownerDevice_.deviceName != deviceName)
            continue;
        NetValueResource &value = *static_cast<NetValueResource *>(resource);
        value.advertisementPolicyKnown_ = false;
        for (JsonVariantConst element : items)
        {
            JsonArrayConst entry = element.as<JsonArrayConst>();
            const char *name = entry.size() >= 2 ? entry[1].as<const char *>() : nullptr;
            if (name == nullptr || value.sourceResourceName_ != name || entry.size() < 6 ||
                entry[0].as<uint8_t>() != static_cast<uint8_t>(NetResourceType::VALUE) ||
                !entry[5].is<int32_t>())
                continue;
            value.advertisementPeriodMs_ = entry[5].as<int32_t>();
            value.advertisementPolicyKnown_ = true;
            break;
        }
    }
}

#if NM_ENABLE_REMOTE_RESOURCE_VERIFICATION
// Positional throughout: entry[0] kind, entry[1] name, then the shape kind
// chose. Rule 4 governs the enum comparisons -- a value this build does not
// recognise is reported as the number it is, never translated through a name
// table that would quietly read it as something else.
void ResourcesManager::verifyAgainstManifest(const std::string &deviceName, JsonArrayConst items)
{
    for (int i = 0; i < resourceCount_; ++i)
    {
        NetResource *resource = resources_[i];
        if (resource->isOwned() || resource->ownerDevice_.deviceName != deviceName)
            continue;

        JsonArrayConst declaration;
        for (JsonVariantConst element : items)
        {
            JsonArrayConst entry = element.as<JsonArrayConst>();
            if (entry.size() < 2)
                continue;
            const char *name = entry[1].as<const char *>();
            if (name != nullptr && resource->sourceResourceName_ == name)
            {
                declaration = entry;
                break;
            }
        }

        // The local declaration is intentional and is never rewritten from a
        // remote manifest. A disagreement is reported, and that is all.
        const bool declared =
            declaration.size() >= 2 &&
            declaration[0].as<uint8_t>() == static_cast<uint8_t>(resource->kind_);

        if (resource->kind_ == NetResourceType::VALUE)
        {
            const NetValueResource &value = *static_cast<NetValueResource *>(resource);
            bool compatible = declared && declaration.size() >= 4 &&
                              declaration[3].as<uint8_t>() ==
                                  static_cast<uint8_t>(value.valueType_);
            // Asymmetric on purpose: reading a read_write resource is fine,
            // writing a read-only one is not.
            if (compatible && value.access_ == AccessPolicy::READ_WRITE &&
                declaration[2].as<uint8_t>() !=
                    static_cast<uint8_t>(AccessPolicy::READ_WRITE))
                compatible = false;
            if (!compatible)
                LOG_WARNING("RM",
                            "Source '%s/%s' is missing or incompatible with the local declaration",
                            deviceName.c_str(), resource->name_.c_str());
            continue;
        }

        // An event is checked on the one thing it declares: its payload type. As
        // everywhere, the manifest describes and never gates -- events keep being
        // delivered however this comparison turns out.
        if (resource->kind_ == NetResourceType::EVENT)
        {
            const NetEventResource &event = *static_cast<NetEventResource *>(resource);
            if (!declared || declaration.size() < 3 ||
                declaration[2].as<uint8_t>() != static_cast<uint8_t>(event.payloadType_))
                LOG_WARNING("RM",
                            "Event '%s/%s' is missing or incompatible with the local declaration",
                            deviceName.c_str(), resource->sourceResourceName_.c_str());
            continue;
        }

        // For an action the manifest is description, never a gate: invoke()
        // keeps working however this comparison turns out.
        if (!declared)
        {
            LOG_WARNING("RM", "Action '%s/%s' is not declared by its device", deviceName.c_str(),
                        resource->name_.c_str());
            continue;
        }
        const NetActionResource &action = *static_cast<NetActionResource *>(resource);
        if (!action.hasSchema())
            continue;
        JsonArrayConst remoteArgs =
            declaration.size() >= 3 ? declaration[2].as<JsonArrayConst>() : JsonArrayConst();
        for (size_t a = 0; a < action.argumentCount(); ++a)
        {
            const ActionArgMetadata &expected = action.argument(a);
            bool found = false;
            for (JsonVariantConst argumentElement : remoteArgs)
            {
                JsonArrayConst argument = argumentElement.as<JsonArrayConst>();
                if (argument.size() < 2)
                    continue;
                const char *name = argument[0].as<const char *>();
                if (name == nullptr || strcmp(name, expected.name) != 0)
                    continue;
                found = true;
                const uint8_t remoteType = argument[1].as<uint8_t>();
                if (remoteType != static_cast<uint8_t>(expected.type))
                    LOG_WARNING("RM", "Action '%s/%s' argument '%s' is type %u remotely, expected %s",
                                deviceName.c_str(), resource->name_.c_str(), expected.name,
                                (unsigned)remoteType, valueTypeName(expected.type));
                break;
            }
            if (!found)
                LOG_WARNING("RM", "Action '%s/%s' does not declare expected argument '%s'",
                            deviceName.c_str(), resource->name_.c_str(), expected.name);
        }
        for (JsonVariantConst argumentElement : remoteArgs)
        {
            JsonArrayConst argument = argumentElement.as<JsonArrayConst>();
            if (argument.size() < 1)
                continue;
            const char *remoteName = argument[0].as<const char *>();
            if (remoteName == nullptr)
                continue;
            bool known = false;
            for (size_t a = 0; a < action.argumentCount() && !known; ++a)
                known = strcmp(remoteName, action.argument(a).name) == 0;
            // A missing "required" means required, as it did before the field existed.
            const bool required = argument.size() >= 3 ? argument[2].as<bool>() : true;
            if (!known && required)
                LOG_WARNING("RM", "Action '%s/%s' requires argument '%s' this caller does not know",
                            deviceName.c_str(), resource->name_.c_str(), remoteName);
        }
    }
}
#endif // NM_ENABLE_REMOTE_RESOURCE_VERIFICATION

// Validate, apply advertisement metadata, optionally verify, then deliver. This
// is the manifest the manager itself reads: freshness and compatibility use the
// compact form because that is the cheap one, and on a real 20-resource
// manifest it is 375 bytes against 1753.
// The saving is a parse, not just a transfer -- and it lands during the connect
// burst, when retained manifests replay while the TLS session is still holding
// its record buffers, which is the exact moment this device has least to spare.
//
// The handler is promised a payload that is well formed and in an encoding this
// build understands, so it never has to re-check either. An empty payload is a
// retained withdrawal and is passed straight through, matching how the JSON
// manifest reports the same thing.
void ResourcesManager::applyEncodedManifest(const std::string &deviceName, const std::string &message)
{
    if (message.length() > MaxManifestLength)
    {
        LOG_WARNING("RM", "Ignored oversized encoded manifest from '%s' (%u bytes)",
                    deviceName.c_str(), (unsigned)message.length());
        return;
    }
    // A withdrawal removes declarations and nothing else: values keep whatever
    // freshness their own /state gave them, so there is nothing to verify.
    if (message.length() == 0)
    {
        applyAdvertisementMetadata(deviceName, JsonArrayConst());
        if (encodedManifestHandler_ != nullptr)
            encodedManifestHandler_(deviceName, message);
        return;
    }

    JsonDocument probe;
    if (deserializeMsgPack(probe, message.c_str(), message.length()) || !probe.is<JsonArray>())
    {
        LOG_WARNING("RM", "Ignored malformed encoded manifest from '%s'", deviceName.c_str());
        return;
    }
    JsonArrayConst root = probe.as<JsonArrayConst>();
    const uint8_t encoding = root.size() != 0 ? root[0].as<uint8_t>() : 0;
    if (root.size() < 3 || encoding != ManifestEncodingVersion)
    {
        LOG_WARNING("RM", "Encoded manifest from '%s' is encoding %u, this build reads %u -- "
                          "document rejected",
                    deviceName.c_str(), (unsigned)encoding, (unsigned)ManifestEncodingVersion);
        return;
    }

    applyAdvertisementMetadata(deviceName, root[2].as<JsonArrayConst>());

#if NM_ENABLE_REMOTE_RESOURCE_VERIFICATION
    verifyAgainstManifest(deviceName, root[2].as<JsonArrayConst>());
#endif

    // Independently of verification: a handler asked for every device's
    // manifest, not for this manager's opinion of it.
    if (encodedManifestHandler_ != nullptr)
        encodedManifestHandler_(deviceName, message);
}

bool ResourcesManager::handleIngressMessage(const std::string &topic, const std::string &message,
                                            bool retained)
{
    const int firstSlash = NightMare::Text::indexOf(topic, '/');
    if (firstSlash <= 0)
        return false;
    const std::string deviceName = NightMare::Text::slice(topic, 0, firstSlash);
    if (!DeviceIdentity::validDeviceName(deviceName))
        return false;
    const std::string path = NightMare::Text::slice(topic, firstSlash + 1);
    // Manifests are a sibling subtree of resource, not a member of it, so the
    // two are told apart by prefix and never by counting segments.
    // Read, never consumed: the application may follow the same status.
    if (path == "status")
    {
        if (ownerCommanded(deviceName, nullptr))
            applyOwnerStatus(deviceName, message);
        return false;
    }
    if (path == "manifest/json")
    {
        // Consumed only when a handler wants every device's manifest. The
        // manager's own verification reads the compact form now, so nothing
        // inside the library needs this topic; without a handler it falls
        // through to the project callback rather than being parsed here.
        if (manifestHandler_ == nullptr || deviceName == gDeviceIdentity.getDeviceName())
            return false;
        applyOtherDeviceManifest(deviceName, message);
        return true;
    }
    if (path == "manifest/msgpack")
    {
        // Consumed when a bound Remote resource needs owner advertisement
        // metadata, optional compatibility verification wants it, or a handler
        // wants every manifest. This device's own manifest is left alone.
        const bool wantedByResources = remoteOwnerInUse(deviceName, nullptr);
        if (deviceName == gDeviceIdentity.getDeviceName() ||
            (!wantedByResources && encodedManifestHandler_ == nullptr))
            return false;
        applyEncodedManifest(deviceName, message);
        return true;
    }
    if (!NightMare::Text::startsWith(path, "resource/"))
        return false;

    const std::string tail = NightMare::Text::slice(path, sizeof("resource/") - 1);
    const int finalSlash = NightMare::Text::indexOf(tail, '/');
    if (finalSlash <= 0)
        return false;
    const std::string name = NightMare::Text::slice(tail, 0, finalSlash);
    const std::string operation = NightMare::Text::slice(tail, finalSlash + 1);
    if (!validSegment(name) || NightMare::Text::indexOf(operation, '/') >= 0)
        return false;

    NetResource *resource = findResource(deviceName, name);
    if (resource == nullptr)
        return false;

    // From here the topic addresses a known resource with an operation that
    // fits its role, so the message is consumed whatever happens next.
    // Mismatches (this device's own /state echo, say) are left alone.
    if (operation == "state" && resource->kind_ == NetResourceType::VALUE && !resource->isOwned())
    {
        applyRemoteState(*static_cast<NetValueResource *>(resource), message);
        return true;
    }
    if (operation == "event" && resource->kind_ == NetResourceType::EVENT && !resource->isOwned())
    {
        // /event + retained=false is an occurrence; /event + retained=true is not
        // one. A broker replays retained messages to every new subscription, so
        // delivering it would turn a reconnect into a phantom occurrence. The
        // protocol enforces this itself rather than trusting every publisher.
        if (retained)
        {
            LOG_WARNING("RM", "Ignored retained event for '%s/%s': events are never retained",
                        resource->ownerDevice_.deviceName.c_str(),
                        resource->sourceResourceName_.c_str());
            return true;
        }
        applyRemoteEvent(*static_cast<NetEventResource *>(resource), message);
        return true;
    }
    // /set and /invoke are requests, never state. A retained one is replayed by
    // the broker on every (re)connect and would run again each time, so it is
    // consumed without running.
    const bool isWrite = operation == "set" && resource->kind_ == NetResourceType::VALUE;
    const bool isInvoke = operation == "invoke" && resource->kind_ == NetResourceType::ACTION;
    if (retained && resource->isOwned() && (isWrite || isInvoke))
    {
        LOG_WARNING("RM", "Ignored retained /%s for '%s': requests are never retained",
                    operation.c_str(), name.c_str());
        return true;
    }
    if (isWrite && resource->isOwned())
    {
        applyManagedWrite(*static_cast<NetValueResource *>(resource), message);
        return true;
    }
    if (isInvoke && resource->isOwned())
    {
        // Raw MQTT has nowhere to put a result; correlated callers use
        // executeAction() directly and keep it.
        const ActionResult result =
            executeAction(*static_cast<NetActionResource *>(resource), message);
        if (!result.success)
            LOG_WARNING("RM", "Action '%s' failed: %s", name.c_str(), result.result.c_str());
        return true;
    }
    return false;
}

#endif // NM_ENABLE_RESOURCES
