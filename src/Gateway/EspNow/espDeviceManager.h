#pragma once
#include <stdio.h>
#include <string>
#include <vector>
#include <Gateway/Broker/Device.h>
#include <Network/EspNow/NightMareEspNow/macAddress.h>
#include <Network/EspNow/NightMareEspNow/Frame.h>
#include <NightMare/Features.h>
#ifndef NM_GATEWAY_MAX_CLIENTS
#define NM_GATEWAY_MAX_CLIENTS 64
#endif

// The gateway's ESP-NOW session table: pending handshakes, established
// sessions (Devices), the cid allocator, and the rule for which frames each
// sender may send (admit()).
//
// Nothing here touches the radio. Peer changes go through PeerOps, which the
// broker points at esp_now_* and the tests at fakes.
class espDeviceManager
{
public:
    // Everything the table is reserved for. How many are let in is up to full().
    static constexpr size_t MaxDevices = NM_GATEWAY_MAX_CLIENTS;
    // Of those, sessions the radio encrypts (older firmware): each keeps one of
    // the 17 encrypted peers the hardware has.
    static constexpr size_t MaxRadioEncrypted = 16;
    // Sessions + pending + the broadcast peer must fit ESP-NOW's 20-peer table.
    static constexpr size_t MaxPending = 3;
    static constexpr uint64_t HandshakeTimeoutMs = 5000; // CONNECT -> AUTH
    static constexpr uint64_t SecuringTimeoutMs = 5000;  // AUTH -> first encrypted PING

    struct PeerOps
    {
        // Registers mac as a plaintext peer (or turns an existing one back to plaintext).
        bool (*add)(const MacAddress &mac) = nullptr;
        // Installs the session LMK: from here on unicast to/from mac is encrypted.
        bool (*secure)(const MacAddress &mac, const uint8_t *lmk) = nullptr;
        void (*remove)(const MacAddress &mac) = nullptr;
    };

    struct PendingHandshake
    {
        bool active = false;
        MacAddress mac;       // linkMac: the radio sender, where frames go; keys this table
        // The MAC the proof and LMK bind to: CONNECT's clientMac field (protocol 1),
        // the sender (protocol 0). Equal to `mac` until relays relax that rule.
        MacAddress clientMac;
        uint64_t clientNonce = 0;
        uint64_t gatewayNonce = 0;
        uint16_t capabilities = 0;
        uint64_t startedAtMs = 0;
    };

    enum class Verdict : uint8_t
    {
        HANDSHAKE,       // CONNECT, or AUTH from a sender with a pending handshake
        SESSION,         // right MAC, right cid, allowed in the session's state
        IGNORE,          // unknown sender, a suspended session, or a frame it may not send
        INVALID_SESSION, // known MAC, wrong cid: tell it to start over
        NOT_CONNECTED,   // right cid, but the session has not finished securing
    };

    struct Admission
    {
        Verdict verdict;
        NightMare::Device *device; // set for SESSION, INVALID_SESSION, NOT_CONNECTED
    };

    explicit espDeviceManager(uint64_t sessionTimeoutMs, uint16_t firstCid = 1);
    void setPeerOps(const PeerOps &ops) { peers = ops; }

    // Which path a validated frame takes. `linkMac` is the radio sender (it keys
    // pending handshakes), `clientMac` the identity the frame speaks for (it
    // keys sessions). The broker passes the same address for both until relays
    // exist. Never creates anything.
    Admission admit(const MacAddress &linkMac, const MacAddress &clientMac, const NightMare::FrameHeader &header);

    // CONNECT, from radio sender `linkMac` for `clientMac`. Nothing here is
    // proven yet, so an existing session for the client MAC
    // is kept: it is only suspended, because the handshake needs the peer in
    // plaintext. A repeated CONNECT replaces the pending entry. Null when the
    // pending table is full of live entries or the peer could not be turned to
    // plaintext -- and then any existing session is left untouched.
    PendingHandshake *beginHandshake(const MacAddress &linkMac, const MacAddress &clientMac, uint64_t clientNonce,
                                     uint16_t capabilities, uint64_t gatewayNonce, uint64_t nowMs);
    PendingHandshake *pendingFor(const MacAddress &linkMac);
    // No room for a session for this client: the table is full and it has none
    // to replace. The gateway answers BUSY instead of starting a handshake.
    bool full(const MacAddress &clientMac, bool sealed, size_t elsewhere = 0);
    // Failed or expired: forgets the nonces, and puts a suspended session back
    // exactly as it was, encryption included. Without one, forgets the peer.
    void abandonHandshake(const MacAddress &linkMac);
    // AUTH verified -- the only thing that may replace a session. Consumes the
    // pending entry (nonces wiped), drops any previous session for this MAC
    // without firing its last will, and creates an AUTHENTICATED session with
    // a fresh non-zero cid. Null (handshake abandoned) when the session table
    // is full; replacing a session never needs room, so a reconnecting device
    // always gets back in.
    NightMare::Device *completeHandshake(const MacAddress &linkMac, uint64_t nowMs, bool sealed = false,
                                         size_t elsewhere = 0);
    // Installs the LMK and moves to SECURING. False (session ended) if the
    // peer could not be encrypted.
    bool secureSession(NightMare::Device &device, const uint8_t *lmk);
    void endSession(const MacAddress &clientMac);

    // By client identity: what a received frame resolves through.
    NightMare::Device *sessionFor(const MacAddress &clientMac);
    // By radio peer: for the send path's bookkeeping.
    NightMare::Device *sessionByLink(const MacAddress &linkMac);
    NightMare::Device *sessionByCid(uint16_t cid);

    // Times out handshakes, sessions stuck before CONNECTED, and CONNECTED
    // sessions silent for the session timeout. onLost is called for the last
    // kind only (the ones whose last will should fire), before removal.
    void expire(uint64_t nowMs, void (*onLost)(NightMare::Device &device) = nullptr);

    // Removes the radio peer of every session and pending handshake, for when
    // the gateway stops but ESP-NOW stays up for the client side.
    void removeAllPeers();

    // Drops every session and pending handshake without touching the radio or
    // firing last wills: for when the whole ESP-NOW stack is being torn down.
    void reset();

    uint8_t getDeviceCount() const { return (uint8_t)devices.size(); }
    NightMare::Device *deviceAt(uint8_t index);
    bool hasConnectedDeviceNamed(const std::string &name) const;
    uint8_t getSubscriberCount() const; // CONNECTED sessions with at least one subscription
    uint8_t pendingCount() const;

private:
    uint16_t allocateCid();
    void removePeer(const MacAddress &mac);
    // keepPeer: the caller is about to reuse the peer for a new session.
    void eraseSession(const MacAddress &clientMac, bool keepPeer);

    std::vector<NightMare::Device> devices;
    PendingHandshake pending[MaxPending];
    PeerOps peers;
    uint64_t sessionTimeoutMs;
    uint16_t nextCid;
};
