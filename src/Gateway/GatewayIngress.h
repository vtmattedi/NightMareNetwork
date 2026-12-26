#pragma once
#include <NightMare/Features.h>
#if NM_ENABLE_GATEWAY
#include <Gateway/Broker/Message.h>
#include <stddef.h>
#include <string>
#include <vector>

// One way children reach the gateway: ESP-NOW (Gateway/EspNow) or TCP
// (Gateway/Tcp). A gateway is a core (routing, the vault, the projections),
// one uplink (Gateway/Uplink) and any number of ingresses.
//
// The core routes and reports through this table, and an ingress hands what its
// children say back through the two GatewayIngress_* functions below. Starting,
// ticking and stopping stay with each ingress: their prerequisites differ.

// A child as the gateway's client list shows it.
struct GatewayChild
{
    std::string id; // its MAC or client id, "AA:BB:CC:DD:EE:FF"
    std::string name; // learned from "<name>/status", may be empty
    const char *transport = ""; // GatewayIngress::transport
    bool connected = false;
    std::string lastWillTopic; // empty without one
    std::vector<uint8_t> lastWillPayload;
    bool lastWillRetained = false;
};

struct GatewayIngress
{
    const char *transport; // "espnow", "tcp"
    // Sends to every child subscribed to the topic, except the session `except`
    // (which may belong to another ingress, and then matches none). Gateway
    // tick only. True if at least one child took it.
    bool (*deliver)(const NightMare::Message &message, const void *except);
    // Connected children, and those of them with a subscription. Gateway tick.
    size_t (*sessionCount)();
    size_t (*subscriberCount)();
    // Whether a connected child speaks for this node. Gateway tick.
    bool (*hasNode)(const std::string &name);
    // Appends every child. Safe from any task.
    void (*snapshot)(std::vector<GatewayChild> &out);
};

// --- Implemented by the gateway, called by an ingress, on the gateway tick ----

// A child published this (its Last Will included). `sender` identifies its
// session and is never delivered back to.
void GatewayIngress_publish(const void *sender, NightMare::Message message);
// Appends the retained messages a new subscription to `filter` should get.
void GatewayIngress_retained(const std::string &filter, std::vector<NightMare::Message> &out);
// Drops the kept copy of a topic without publishing anything.
void GatewayIngress_forget(const std::string &topic);

#endif // NM_ENABLE_GATEWAY
