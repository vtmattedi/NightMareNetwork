#pragma once
// Host build of the ESP-NOW client and broker (tests/host/espnow).
#define NM_NETWORK_ESPNOW 1
#define NM_ENABLE_GATEWAY 1
#define NM_GATEWAY_ESPNOW 1
#define NM_GATEWAY_MQTT 0
// Not a real combination: here the parent and the child share one program.
#define NM_GATEWAY_ESPNOW_UPLINK 1
#define NM_GATEWAY_ESPNOW_UPLINK_QUEUE 8
#define NM_ENABLE_WIFI_RADIO 1
#define NM_GATEWAY_TCP 0
#define NM_GATEWAY_OWN_TASK 0
#define NM_GATEWAY_ESPNOW_RX_QUEUE 64
#define NM_GATEWAY_ESPNOW_RX_QUEUE_INTERNAL 64
#define NM_GATEWAY_TCP_PORT 7411
#define NM_GATEWAY_MAX_CLIENTS 64
