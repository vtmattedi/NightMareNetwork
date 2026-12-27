#pragma once
// The gateway's TCP ingress: TcpServer bound to the ESP32 (clock, RNG, PSRAM,
// identity) and to the gateway core.
#include <NightMare/Features.h>
#if NM_GATEWAY_TCP
#include <Gateway/GatewayIngress.h>
#include <Gateway/Tcp/TcpServer.h>
#include <string>
#include <vector>

extern const GatewayIngress g_tcpIngress;

// Copies the network key. False if it is not 16..64 bytes.
bool tcpIngress_configure(const uint8_t *key, size_t keyLength, uint16_t port);

// Gateway tick. Opens the port once `ipReady` (the network stack must be up),
// retrying every few seconds if that fails, then serves it.
void tcpIngress_process(bool ipReady);
// Publishes every session's Last Will and forgets it (TcpServer::publishWills).
void tcpIngress_publishWills();
// Says goodbye to every node, then closes the port and every session. Publishes
// no wills itself: call tcpIngress_publishWills() first.
void tcpIngress_stop(NightMare::LinkReason reason, uint16_t retryAfterS);

// Appends every node's subscriptions. Gateway tick.
void tcpIngress_filters(std::vector<std::string> &out);

// For the tick's sleep: input was left waiting, or connections are open.
bool tcpIngress_busy();
bool tcpIngress_hasConnections();

// Safe from any task.
size_t tcpIngress_sessionCount();
bool tcpIngress_listening();
uint16_t tcpIngress_port();
size_t tcpIngress_snapshotSessions(std::vector<NightMare::TcpLink::SessionInfo> &out);

#endif // NM_GATEWAY_TCP
