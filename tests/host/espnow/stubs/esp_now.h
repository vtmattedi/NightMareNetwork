#pragma once
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>
#include <esp_wifi.h>
#define ESP_NOW_KEY_LEN 16
#define ESP_ERR_ESPNOW_EXIST 0x3069
typedef struct
{
    uint8_t peer_addr[6];
    uint8_t lmk[ESP_NOW_KEY_LEN];
    uint8_t channel;
    wifi_interface_t ifidx;
    bool encrypt;
} esp_now_peer_info_t;
typedef struct { int rssi; } wifi_pkt_rx_ctrl_t;
typedef struct
{
    uint8_t *src_addr;
    uint8_t *des_addr;
    wifi_pkt_rx_ctrl_t *rx_ctrl;
} esp_now_recv_info_t;
typedef struct { const uint8_t *des_addr; } esp_now_send_info_t;
typedef enum { ESP_NOW_SEND_SUCCESS = 0, ESP_NOW_SEND_FAIL } esp_now_send_status_t;

// The fake radio, in link_test.cpp.
esp_err_t esp_now_send(const uint8_t *mac, const uint8_t *data, size_t length);
inline esp_err_t esp_now_add_peer(const esp_now_peer_info_t *) { return ESP_OK; }
inline esp_err_t esp_now_mod_peer(const esp_now_peer_info_t *) { return ESP_OK; }
inline esp_err_t esp_now_del_peer(const uint8_t *) { return ESP_OK; }
inline bool esp_now_is_peer_exist(const uint8_t *) { return false; }
