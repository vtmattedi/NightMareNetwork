#pragma once
#include <NightMare/Features.h>
#if NM_NETWORK_TCP
#include <Network/Connectivity.h>
#include <Network/NmConnection.h>
#include <string>

// The TCP link to a gateway as a connection, next to MQTT and ESP-NOW. One task
// owns the socket: it connects, reconnects and delivers what arrives.
namespace NmTcpConnection
{
bool publish(const char *topic, const uint8_t *payload, size_t length, bool retained = false);
bool subscribe(const char *topicFilter);
bool unsubscribe(const char *topicFilter);
// The transport changed: keep a Last Will at the gateway only while TCP is it.
void onRoutingChanged();
}

namespace NightMare
{
// Saved (Config nightmare:connection:tcp_enabled) and restored by
// startNightMareESP(). The gateway's address is Config
// nightmare:connection:tcp_host; without one, enabling is refused.
bool Tcp_enable();
bool Tcp_disable();
bool Tcp_savedEnabled();
bool Tcp_enabled();
ConnectivityState Tcp_state();
// "ESP-NM-AABBCCDDEEFF" while connected, else empty.
std::string Tcp_gatewayId();
uint32_t Tcp_rttMs();
}
#endif // NM_NETWORK_TCP
