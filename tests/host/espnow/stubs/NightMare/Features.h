#pragma once
// Host build of the ESP-NOW client and broker (tests/host/espnow).
#define NM_NETWORK_ESPNOW 1
#define NM_ENABLE_GATEWAY 1
#define NM_GATEWAY_ESPNOW 1
#define NM_GATEWAY_MQTT 0
#define NM_GATEWAY_TCP 0
#define NM_GATEWAY_OWN_TASK 0
#define NM_GATEWAY_ESPNOW_RX_QUEUE 64
#define NM_GATEWAY_ESPNOW_RX_QUEUE_INTERNAL 64
#define NM_GATEWAY_TCP_PORT 7411
