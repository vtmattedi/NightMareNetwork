#pragma once
#include <NightMare/Features.h>
#if NM_NETWORK_ESPNOW || NM_GATEWAY_ESPNOW || NM_GATEWAY_ESPNOW_UPLINK
#include <esp_now.h>
#include <stdint.h>

// The one owner of ESP-NOW on this board. ESP-NOW has a single init, a single
// PMK, one receive callback and one send callback per radio, so the ESP-NOW
// client (NM_NETWORK_ESPNOW) and the gateway's broker (NM_GATEWAY_ESPNOW) both
// go through here instead of calling esp_now_init()/deinit() and registering
// callbacks themselves.
//
// With one role attached everything behaves as if that role owned the radio:
// every frame and every send completion goes to it. With both attached (a
// gateway whose uplink is an ESP-NOW parent), frames from the client's link
// (its gateway) and every BEACON go to the client, everything else to the
// gateway. Send completions go to the role whose frame is in flight.
namespace NightMare
{
    namespace EspNowRadio
    {
        enum class Role : uint8_t
        {
            Client = 0,
            Gateway = 1,
        };

        using ReceiveCallback = void (*)(const esp_now_recv_info_t *info, const uint8_t *data, int len);
        using SendCallback = void (*)(const esp_now_send_info_t *info, esp_now_send_status_t status);

        // Brings ESP-NOW up for `role`. The first role to attach initializes
        // ESP-NOW, turns Wi-Fi power save off, installs `pmk` and adds the
        // broadcast peer; a later role must pass the same PMK (same key and
        // namespace) or it is refused. False if ESP-NOW could not start, the
        // role is already attached, or the PMK differs.
        bool attach(Role role, const uint8_t pmk[16], ReceiveCallback onReceive, SendCallback onSent);

        // Takes `role` off the radio. The last role out deinitializes ESP-NOW,
        // which drops every peer. Returns true when ESP-NOW stays up for the
        // other role: the caller must then delete the peers it added itself.
        bool detach(Role role);

        bool attached(Role role);

        // The client's radio peer (its gateway), so frames from it reach the
        // client while the gateway role is attached too. nullptr clears it.
        void setClientLink(const uint8_t *mac);

        // Held around one esp_now_send() and the wait for its completion: one
        // frame in flight on the radio, whichever role sent it, so the
        // completion reaches that role.
        class SendScope
        {
        public:
            explicit SendScope(Role role);
            ~SendScope();
            SendScope(const SendScope &) = delete;
            SendScope &operator=(const SendScope &) = delete;
        };
    }
}

#endif // NM_NETWORK_ESPNOW || NM_GATEWAY_ESPNOW || NM_GATEWAY_ESPNOW_UPLINK
