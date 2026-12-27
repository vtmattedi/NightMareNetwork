#pragma once
#include <NightMare/Features.h>
#if NM_ENABLE_RESOURCES
#include "NetResources.h"
#include <ArduinoJson.h>
#include <vector>

// Implement this at the connection boundary. A successful return means that the
// message was accepted for publishing; it does not acknowledge execution by another device.
class ResourcePublisher
{
public:
    virtual ~ResourcePublisher() = default;
    virtual bool publish(const std::string &topic, const std::string &payload, bool retained) = 0;
};

class ResourceSubscriber
{
public:
    virtual ~ResourceSubscriber() = default;
    virtual bool subscribe(const std::string &topicFilter) = 0;
    virtual bool unsubscribe(const std::string &topicFilter) = 0;
};
enum class InternalCommands
{
    NONE,
    LIST,
    MANIFEST,
    DROP,
    RAW,
};

InternalCommands parseInternalCommand(const std::string &command);

struct ParsedCommand
{
    bool internalSyntax = false;
    std::string internalAction;
    std::string target;
    std::string verb;
    std::string payload;
    InternalCommands internalCommand = InternalCommands::NONE;
};

ParsedCommand parseCommand(const std::string &expression);

/// @brief Registration, routing, manifests, subscriptions and reconnect
/// behaviour for declared resources. Deliberately non-template: it only ever
/// sees NetResource, NetValueResource, NetActionResource, NetEventResource and
/// std::string. Everything type-specific lives in NetValue<T>, NetEvent<T>,
/// NetCodec<T> and ManagedState<T>.
///
/// It owns participation and routing, not identity: every topic comes from the
/// resource layer's resolveResourceTopic(), and a managed resource's owner is
/// always the current DeviceIdentity.
class ResourcesManager
{
public:
    static constexpr int MaxResources = 100;

    // Framework setup: publishing is injected by the active connection.
    void setPublisher(ResourcePublisher *publisher);
    void setSubscriber(ResourceSubscriber *subscriber);

    // Project API: resources remain owned by the project and must outlive their
    // binding. A Remote resource may be bound before it has a source; it is
    // registered now and subscribed when setSource() supplies one.
    bool bindResource(NetResource *resource);
    // Binds every resource constructed so far that is not bound yet, in
    // declaration order. Called by startNightMareESP(); calling bindResource()
    // by hand is no longer required. Returns false if any of them was refused.
    bool bindEnlisted();
    void unbindResource(NetResource *resource);

    // Restore persisted Remote bindings after the application has bound all
    // resources and before networking starts.
    bool loadRemoteSources();
    /// Restore persistent advertisement policy and hardware poll overrides for
    /// bound Managed values.
    bool loadResourceSettings();

    /// Cooperative bounded housekeeping. Performs one due manifest retry or
    /// inspects at most one Resource.
    void tick();

    // Call after connection reconnection to republish the retained manifest and
    // every managed value that has authoritative state. Binding one also announces it.
    bool announceAll();
    bool publishManifest();
    bool publishConsumeManifest();
    bool publishResourceStates();
    // Rebuild exact subscriptions after a connection reconnects.
    void subscribeAll();
    bool needsSubscription(const std::string &topicFilter) const;

    /// @brief True when the message was resource traffic this Manager consumed,
    /// whether or not the operation succeeded. A rejected write, a failed
    /// action or an undecodable state still returns true, so it cannot leak
    /// into the application's generic MQTT callback. Only traffic that is not
    /// for a known resource returns false.
    ///
    /// `retained` is the transport's retain flag for this delivery. Only Events
    /// care: an `/event` is a live occurrence, so a retained one is a broker
    /// replay from a publisher that broke the protocol. It is consumed and
    /// ignored, never delivered.
    bool handleIngressMessage(const std::string &topic, const std::string &message,
                              bool retained = false);

    // Called for valid manifests from other devices, including retained deletion
    // (an empty payload).
    using ManifestHandler = void (*)(const std::string &deviceName, const std::string &manifest);

    /// @brief Install a handler for every device's manifest, and subscribe to
    /// them. Setting one is the request: a handler wants the whole network, not
    /// only the devices this one happens to bind resources from, so the manager
    /// takes "+/manifest/json" on its behalf and gives it back when the handler is
    /// cleared. Independent of NM_ENABLE_REMOTE_RESOURCE_VERIFICATION, which
    /// governs only the manager's own checking of its own Remote resources.
    ///
    /// The handler is stored before the subscription is asked for, deliberately.
    /// A subscribe is queued, not established, when the call returns, and a
    /// retained manifest can be delivered the instant the broker processes it --
    /// so a handler installed afterwards would miss exactly the replay it was
    /// set up to receive.
    void setManifestHandler(ManifestHandler handler);

    // Called for the compact MessagePack manifest of every device, once one of
    // these is installed. Separate from ManifestHandler on purpose: the two
    // topics carry the same document in different encodings, and a consumer
    // wants one of them, not both.
    using EncodedManifestHandler = void (*)(const std::string &deviceName, const std::string &encoded);

    /// @brief Install a handler for every device's compact manifest, and
    /// subscribe to them. This is the encoding the manager itself reads, so a
    /// build with verification on is already decoding the manifests of the
    /// devices it binds from; a handler widens that to the whole network.
    ///
    /// The payload handed over is the raw MessagePack, already checked to be
    /// well formed and to carry an encoding version this build understands. A
    /// manifest in a version it does not is dropped with a warning rather than
    /// guessed at.
    ///
    /// Stored before subscribing, for the same reason as setManifestHandler().
    void setEncodedManifestHandler(EncodedManifestHandler handler);

    /// @brief Expand a compact manifest into the same named-key document the
    /// JSON form has, so a consumer can read either through one code path and
    /// never hardcode a position. False when the payload is not well formed or
    /// its encoding version is not ManifestEncodingVersion.
    ///
    /// Optional: the handler receives the raw payload, and a consumer happy to
    /// read positions directly can skip this and keep the compact document.
    static bool decodeManifest(const std::string &encoded, JsonDocument &into);

    /// @brief Expand `[encodingVersion, consumeVersion, remotes[]]` MessagePack
    /// into the named JSON consume-manifest shape.
    static bool decodeConsumeManifest(const std::string &encoded, JsonDocument &into);

    /// @brief Runs a locally implemented action and hands back what it returned.
    /// Raw MQTT ingress uses this and drops the result; a correlated caller
    /// (controlled console / MQTTP) uses the same path and keeps it, so action
    /// execution is never implemented twice.
    ActionResult executeAction(NetActionResource &action, const std::string &canonicalPayload);

    /// @brief Executes the resource-command expression after a leading `>`.
    /// `list`, `manifest`, `drop <name|owner/name>` and `raw <topic> <payload>` are
    /// manager operations (no space after `>`). A leading space selects a
    /// resource by unique short name or exact owner/name; a bare address
    /// performs its default operation and an optional verb selects get, set,
    /// invoke, or the Remote-only source configuration operation explicitly.
    ActionResult executeCommand(const std::string &expression);

    /// @brief Removes retained state for every currently declared managed value
    /// under a previous identity. Document-topic migration is deliberately
    /// outside this operation.
    /// Only values declared now can be found, so one declared under the old name
    /// and since removed from the firmware is not reached. True only when every
    /// deletion was accepted for publishing, so a failure can be retried.
    bool withdrawIdentity(const std::string &oldDeviceName);

private:
    friend class NetResource;
    friend struct NetValueResource;
    friend struct NetActionResource;
    friend class NetEventResource;

    // Resource methods delegate here. A managed write keeps local truth even if
    // publication fails; a remote request succeeds only when it was transported.
    SendResult setValue(NetValueResource &resource, const std::string &encoded);
    bool setAvailability(NetValueResource &resource, bool available);
    bool setAdvertisementPolicy(NetValueResource &resource, int32_t milliseconds);
    bool setHardwarePolicy(NetValueResource &resource, const HardwarePolicy &policy);
    bool setHardwareConnected(NetValueResource &resource, bool connected);
    bool setPollOverride(NetValueResource &resource, int32_t milliseconds);
    bool resetPollOverride(NetValueResource &resource);
    SendResult invoke(NetActionResource &resource, const std::string &payload);

    // SEND-1: a set or an invoke is not sent to an owner whose status says it
    // cannot take it. Only owners this device can command are followed.
    struct OwnerStatus
    {
        std::string owner;
        std::string generation; // Only a gateway has one (GW-2).
        bool online = true;
        bool asleep = false;
        uint32_t sleepSince = 0; // Unix seconds, 0 when the status had none.
        uint32_t sleepTtlS = 0;  // 0 when only something outside wakes it.
        uint32_t receivedMs = 0;
    };
    static bool commands(const NetResource &resource);
    bool ownerCommanded(const std::string &deviceName, const NetResource *exclude) const;
    void unfollowOwner(const std::string &deviceName);
    void applyOwnerStatus(const std::string &deviceName, const std::string &message);
    // Sent when nothing known says otherwise, including before any status.
    SendCode ownerState(const std::string &deviceName) const;
    /// @brief Publishes one occurrence of a Managed event, transient. True only
    /// when the connection accepted it.
    bool fire(NetEventResource &resource, const std::string &encoded);
    bool configureRemoteSource(NetResource &resource, const std::string &deviceName,
                               const std::string &resourceName, bool persist = true);

    /// @brief A bound Remote resource was pointed at a different source. The old
    /// owner and name arrive explicitly because the resource has already been
    /// retargeted and its previous topics can no longer be reconstructed.
    void notifySourceChanged(NetResource &resource, const NetDeviceIdentity &oldOwner,
                             const std::string &oldName);

    bool persistRemoteSource(const NetResource &resource) const;
    bool removePersistedRemoteSource(const std::string &localName) const;
    bool saveRemoteSources() const;
    static bool parseSourceAddress(const std::string &encoded, std::string &owner, std::string &resourceName);
    bool restoreResourceSettings(NetValueResource &resource);
    bool persistAdvertisementPolicy(const NetValueResource &resource,
                                    int32_t periodMs) const;
    bool persistPollOverride(const NetValueResource &resource, int32_t pollMs) const;
    bool removePollOverride(const NetValueResource &resource) const;

    static bool validSegment(const std::string &segment);
    static bool validActionSchema(const NetActionResource &action);
    // Every part of a Remote source is set; it may still be invalid.
    static bool sourceConfigured(const NetResource &resource);
    static bool hasResolvedSource(const NetResource &resource);
    NetResource *findResource(const std::string &deviceName, const std::string &name) const;
    NetResource *findResourceByName(const std::string &name, bool &ambiguous) const;
    NetResource *findCommandResource(const std::string &address, bool &ambiguous) const;
    bool addressTakenByOther(const std::string &deviceName, const std::string &name,
                             const NetResource *self) const;

    // The one ingress topic a resource needs, or empty when it needs none
    // (ManagedSensor, ManagedEvent, RemoteAction, or a Remote resource with no
    // source yet).
    std::string ingressTopicFor(const NetResource &resource) const;
    std::string ingressTopicFor(const NetResource &resource, const std::string &deviceName,
                           const std::string &resourceName) const;
    // Manifests are subscribed once per remote device, not once per resource.
    bool remoteOwnerInUse(const std::string &deviceName, const NetResource *exclude) const;

    bool publishManifest(DocumentFormat format);
    bool publishConsumeManifest(DocumentFormat format);
    // One builder per encoding rather than one with branches: the JSON form is
    // frozen and the compact form is free to change, and keeping them apart is
    // what stops a change to the second quietly altering the first.
    void buildNamedManifest(JsonDocument &doc) const;
    void buildPositionalManifest(JsonDocument &doc) const;
    void buildNamedConsumeManifest(JsonDocument &doc) const;
    void buildPositionalConsumeManifest(JsonDocument &doc) const;
    void applyEncodedManifest(const std::string &deviceName, const std::string &message);
    /// @brief Build this device's manifest in one encoding. The document is the
    /// same either way; MSGPACK writes kind, access and type as their numeric
    /// values rather than their names, which is most of what it saves.
    bool serializeManifest(std::string &payload, DocumentFormat format) const;
    bool serializeConsumeManifest(std::string &payload, DocumentFormat format) const;
    bool publishState(NetValueResource &resource);
    bool withdrawState(NetValueResource &resource);
    void applyAdvertisementMetadata(const std::string &deviceName, JsonArrayConst items);
    /// @brief Copies an authoritative value into every Managed value that
    /// declared it with dependsOn(), and publishes each one. One level only;
    /// see the definition.
    void propagateToDependents(const NetValueResource &source);
    /// @brief The reverse: the source lost its value, so each dependent becomes
    /// unavailable and its retained state is tombstoned.
    void withdrawFromDependents(const NetValueResource &source);
    ActionResult listResources() const;
    void applyOtherDeviceManifest(const std::string &deviceName, const std::string &message);
#if NM_ENABLE_REMOTE_RESOURCE_VERIFICATION
    /// @brief Compare every Remote resource bound from one device against what
    /// that device declares, reading the compact manifest in place.
    ///
    /// Positions and enum values are read directly rather than expanded back
    /// into named keys first. Expanding would cost about what parsing the JSON
    /// manifest cost, which is the expense this moved off the connect burst;
    /// comparing integers also removes the std::string built per field per resource
    /// that the named comparison needed.
    void verifyAgainstManifest(const std::string &deviceName, JsonArrayConst items);
#endif
    void subscribeResource(const NetResource &resource, bool includeManifest);
    void unsubscribeResource(const NetResource &resource, bool removeManifest);

    // Consumers for recognised traffic. MQTT ingress consumes the message
    // either way; correlated command callers also use the returned outcome.
    bool applyRemoteState(NetValueResource &value, const std::string &message);
    bool applyManagedWrite(NetValueResource &value, const std::string &message);
    /// @brief One live occurrence of a Remote event. Not retained state, so it is
    /// decoded and delivered or dropped; nothing is stored or republished.
    bool applyRemoteEvent(NetEventResource &event, const std::string &message);

    NetResource *resources_[MaxResources] = {};
    std::vector<OwnerStatus> ownerStatuses_;
    int resourceCount_ = 0;
    ResourcePublisher *publisher_ = nullptr;   // Non-owning.
    ResourceSubscriber *subscriber_ = nullptr; // Non-owning.
    ManifestHandler manifestHandler_ = nullptr;
    EncodedManifestHandler encodedManifestHandler_ = nullptr;
    bool resourceSettingsLoaded_ = false;
    bool manifestDirty_ = false;
    uint32_t nextManifestRetryMs_ = 0;
    size_t housekeepingCursor_ = 0;
};

extern ResourcesManager gResourcesManager;
#endif // NM_ENABLE_RESOURCES
