#pragma once
#include <NightMare/Features.h>
#if NM_ENABLE_WIFI_RADIO

#include <esp_wifi.h>
#include <cstdint>

namespace NightMare
{
    // Whether the station is associated, with its signal and channel.
    //
    // On a radio behind a co-processor (ESP-Hosted, esp_wifi_remote) this must not
    // use esp_wifi_sta_get_ap_info(): the host driver copies the access-point record
    // out of the reply without checking it, so a reply that is late or empty (the
    // co-processor is busy during the boot burst) asserts in hosted_memcpy and
    // reboots the board. RSSI and channel replies are read safely, and the call
    // fails when the station is not associated, which is all callers need.
    inline bool staAssociation(int8_t *rssi = nullptr, uint8_t *channel = nullptr)
    {
#if defined(CONFIG_ESP_WIFI_REMOTE_ENABLED) && CONFIG_ESP_WIFI_REMOTE_ENABLED
        int level = 0;
        if (esp_wifi_sta_get_rssi(&level) != ESP_OK)
            return false;
        if (rssi != nullptr)
            *rssi = static_cast<int8_t>(level);
        if (channel != nullptr)
        {
            uint8_t primary = 0;
            wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
            *channel = esp_wifi_get_channel(&primary, &second) == ESP_OK ? primary : 0;
        }
        return true;
#else
        wifi_ap_record_t record = {};
        if (esp_wifi_sta_get_ap_info(&record) != ESP_OK)
            return false;
        if (rssi != nullptr)
            *rssi = record.rssi;
        if (channel != nullptr)
            *channel = record.primary;
        return true;
#endif
    }
} // namespace NightMare

#endif // NM_ENABLE_WIFI_RADIO
