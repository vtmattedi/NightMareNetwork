#pragma once
#include <stdint.h>
#include <esp_err.h>
typedef enum { WIFI_IF_STA = 0 } wifi_interface_t;
typedef enum { WIFI_SECOND_CHAN_NONE = 0 } wifi_second_chan_t;
typedef struct { struct { uint8_t ssid[32]; } sta; } wifi_config_t;
typedef struct { uint8_t primary; int8_t rssi; uint8_t ssid[33]; uint8_t bssid[6]; } wifi_ap_record_t;
esp_err_t esp_wifi_get_mac(wifi_interface_t, uint8_t *mac);
inline esp_err_t esp_wifi_get_channel(uint8_t *primary, wifi_second_chan_t *) { *primary = 1; return ESP_OK; }
inline esp_err_t esp_wifi_set_channel(uint8_t, wifi_second_chan_t) { return ESP_OK; }
inline esp_err_t esp_wifi_get_config(wifi_interface_t, wifi_config_t *) { return ESP_FAIL; }
inline esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *) { return ESP_FAIL; }
