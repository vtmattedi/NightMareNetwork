#pragma once
#include <NightMare/Features.h>
#if NM_ENABLE_GATEWAY
#include <Gateway/Broker/Message.h>
#include <stdint.h>

// The gateway's link toward the rest of the network. A gateway is a core
// (its ESP-NOW children, the vault, routing) plus one uplink. Today the uplink
// is the MQTT client (NM_GATEWAY_MQTT); a gateway whose uplink is an ESP-NOW
// parent is the second kind (docs: the gateway chain, not built yet).
//
// The core only talks to the uplink through this table, and the uplink only
// talks back through the two GatewayUplink_* functions below.
struct GatewayUplink
{
    const char *name; // for logs: "mqtt"

    // Starts the link; the uplink reconnects on its own after that. Called from
    // the gateway tick once the uplink's prerequisites are met.
    void (*start)();
    // Disconnects; start() may bring it back. Called from the gateway tick.
    void (*stop)();
    // True while messages published now can reach the far side.
    bool (*connected)();
    // Queues a message toward the far side; never blocks. False if it could not
    // be queued (link down, queue full).
    bool (*publish)(NightMare::Message message);

    // Topic filters the far side should deliver: what this gateway's nodes
    // subscribe to, forwarded by the core. An uplink that already takes
    // everything (MQTT subscribes to the namespace wildcard) has maxFilters 0 and
    // is not asked. Called from the gateway tick.
    bool (*subscribe)(const char *filter);
    bool (*unsubscribe)(const char *filter);
    // The most filters the uplink holds at once; 0 = no limit. It widens them to
    // fit (Core/SubscriptionPlan.h).
    uint16_t maxFilters;

    // Waits until everything published so far has reached the far side, or the
    // timeout passes. False on timeout or when the link is down. The one entry
    // that blocks: the gateway calls it only while closing a downlink, so the
    // children's Last Wills are upstream before the children are told. May be
    // null for an uplink whose publish() does not queue.
    bool (*flush)(uint32_t timeoutMs);
};

// --- Implemented by the gateway, called by the uplink -------------------------

// A message arrived from the far side. Safe from the uplink's own task: it is
// queued and handled on the gateway tick.
void GatewayUplink_deliver(NightMare::Message message);

// Called after every (re)connect, before the uplink subscribes, so its retained
// replay cannot overwrite the gateway's own truth: publishes the vault's
// device-originated retained state, then the gateway's status, network and
// client projections, each through `publishNow`, which blocks until the uplink
// accepted it. False if any publish failed; the uplink should then reconnect.
bool GatewayUplink_prepareSession(bool (*publishNow)(const NightMare::Message &message));

// True while the gateway's uplink is connected (false with none built in).
bool NightMareGateway_uplinkConnected();

#endif // NM_ENABLE_GATEWAY
