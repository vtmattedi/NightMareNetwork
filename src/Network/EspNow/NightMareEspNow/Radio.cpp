#include "Radio.h"
#if NM_NETWORK_ESPNOW || NM_GATEWAY_ESPNOW || NM_GATEWAY_ESPNOW_UPLINK
#include "Frame.h"
#include <Core/Logs.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <atomic>
#include <stddef.h>
#include <string.h>

namespace NightMare
{
    namespace EspNowRadio
    {
        namespace
        {
            const char *Tag = "espnowRadio";
            constexpr size_t RoleCount = 2;
            const uint8_t BroadcastMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

            // Read on the Wi-Fi task by the dispatchers, so plain atomics; written
            // under s_stateLock by attach()/detach().
            std::atomic<ReceiveCallback> s_receive[RoleCount] = {};
            std::atomic<SendCallback> s_sent[RoleCount] = {};
            std::atomic<uint8_t> s_attachedCount{0};
            std::atomic<uint8_t> s_inFlight{static_cast<uint8_t>(Role::Gateway)};

            portMUX_TYPE s_linkLock = portMUX_INITIALIZER_UNLOCKED;
            uint8_t s_clientLink[6] = {};
            bool s_clientLinkSet = false;

            uint8_t s_pmk[16] = {};

            // attach()/detach() run on different tasks (the gateway task, the
            // application's), and send scopes on more still: both mutexes are
            // created once, statically, the first time any of them is needed.
            StaticSemaphore_t s_stateLockBuffer;
            StaticSemaphore_t s_sendLockBuffer;
            SemaphoreHandle_t s_stateLock = nullptr;
            SemaphoreHandle_t s_sendLock = nullptr;
            std::atomic<uint8_t> s_locksReady{0}; // 0 none, 1 being made, 2 ready

            bool ensureLocks()
            {
                uint8_t expected = 0;
                if (s_locksReady.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
                {
                    s_stateLock = xSemaphoreCreateMutexStatic(&s_stateLockBuffer);
                    s_sendLock = xSemaphoreCreateMutexStatic(&s_sendLockBuffer);
                    s_locksReady.store(2, std::memory_order_release);
                }
                while (s_locksReady.load(std::memory_order_acquire) != 2)
                    vTaskDelay(1);
                return s_stateLock != nullptr && s_sendLock != nullptr;
            }

            size_t index(Role role)
            {
                return static_cast<size_t>(role);
            }

            bool bothAttached()
            {
                return s_attachedCount.load(std::memory_order_acquire) == RoleCount;
            }

            bool fromClientLink(const uint8_t *mac)
            {
                portENTER_CRITICAL(&s_linkLock);
                const bool match = s_clientLinkSet && memcmp(s_clientLink, mac, 6) == 0;
                portEXIT_CRITICAL(&s_linkLock);
                return match;
            }

            Role receiverFor(const esp_now_recv_info_t *info, const uint8_t *data, int len)
            {
                // One role: it gets everything, exactly as when it owned the radio.
                if (!bothAttached())
                    return s_receive[index(Role::Client)].load(std::memory_order_acquire) != nullptr ? Role::Client
                                                                                                     : Role::Gateway;
                if (info != nullptr && info->src_addr != nullptr && fromClientLink(info->src_addr))
                    return Role::Client;
                // Beacons only matter to a client looking for a gateway; the
                // broker ignores them.
                if (data != nullptr && len >= static_cast<int>(FrameHeaderSize) &&
                    data[offsetof(FrameHeader, type)] == static_cast<uint8_t>(FrameType::BEACON))
                    return Role::Client;
                return Role::Gateway;
            }

            void receiveDispatch(const esp_now_recv_info_t *info, const uint8_t *data, int len)
            {
                const ReceiveCallback callback =
                    s_receive[index(receiverFor(info, data, len))].load(std::memory_order_acquire);
                if (callback != nullptr)
                    callback(info, data, len);
            }

            void sendDispatch(const esp_now_send_info_t *info, esp_now_send_status_t status)
            {
                // One role: it sent the frame. Two: whoever holds the SendScope.
                size_t to = s_inFlight.load(std::memory_order_acquire);
                if (!bothAttached())
                    to = s_sent[index(Role::Client)].load(std::memory_order_acquire) != nullptr ? index(Role::Client)
                                                                                               : index(Role::Gateway);
                const SendCallback callback = s_sent[to].load(std::memory_order_acquire);
                if (callback != nullptr)
                    callback(info, status);
            }

            bool start(const uint8_t pmk[16])
            {
                // Modem sleep parks the radio between the AP's beacons and drops
                // ESP-NOW traffic.
                const esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
                if (ps != ESP_OK)
                    LOG_WARNING(Tag, "could not disable Wi-Fi power save: %s", esp_err_to_name(ps));

                const esp_err_t err = esp_now_init();
                if (err != ESP_OK)
                {
                    LOG_ERROR(Tag, "esp_now_init failed: %s", esp_err_to_name(err));
                    return false;
                }
                // Radio-global, so set once, here, before any encrypted peer exists.
                if (esp_now_set_pmk(pmk) != ESP_OK)
                {
                    LOG_ERROR(Tag, "could not set the ESP-NOW PMK");
                    esp_now_deinit();
                    return false;
                }
                esp_now_register_recv_cb(receiveDispatch);
                esp_now_register_send_cb(sendDispatch);

                esp_now_peer_info_t broadcast = {};
                memcpy(broadcast.peer_addr, BroadcastMac, sizeof(broadcast.peer_addr));
                broadcast.ifidx = WIFI_IF_STA;
                broadcast.encrypt = false;
                const esp_err_t peer = esp_now_add_peer(&broadcast);
                if (peer != ESP_OK && peer != ESP_ERR_ESPNOW_EXIST)
                    LOG_ERROR(Tag, "adding the broadcast peer failed: %s", esp_err_to_name(peer));

                memcpy(s_pmk, pmk, sizeof(s_pmk));
                return true;
            }

            void stop()
            {
                esp_now_unregister_recv_cb();
                esp_now_unregister_send_cb();
                esp_now_deinit(); // drops every peer, the session keys with them
                memset(s_pmk, 0, sizeof(s_pmk));
            }
        }

        bool attach(Role role, const uint8_t pmk[16], ReceiveCallback onReceive, SendCallback onSent)
        {
            if (pmk == nullptr || !ensureLocks())
                return false;
            xSemaphoreTake(s_stateLock, portMAX_DELAY);
            bool ok = false;
            if (s_receive[index(role)].load() != nullptr)
                LOG_ERROR(Tag, "%s is already attached", role == Role::Client ? "client" : "gateway");
            else if (s_attachedCount.load() == 0)
                ok = start(pmk);
            else if (memcmp(s_pmk, pmk, sizeof(s_pmk)) != 0)
                LOG_ERROR(Tag, "%s refused: its network key or namespace differs from the one ESP-NOW runs with",
                          role == Role::Client ? "client" : "gateway");
            else
                ok = true;

            if (ok)
            {
                s_sent[index(role)].store(onSent, std::memory_order_release);
                s_receive[index(role)].store(onReceive, std::memory_order_release);
                s_attachedCount.fetch_add(1, std::memory_order_acq_rel);
            }
            xSemaphoreGive(s_stateLock);
            return ok;
        }

        bool detach(Role role)
        {
            if (!ensureLocks())
                return false;
            xSemaphoreTake(s_stateLock, portMAX_DELAY);
            bool stillUp = false;
            if (s_receive[index(role)].load() != nullptr)
            {
                s_receive[index(role)].store(nullptr, std::memory_order_release);
                s_sent[index(role)].store(nullptr, std::memory_order_release);
                if (role == Role::Client)
                    setClientLink(nullptr);
                if (s_attachedCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
                    stop();
                else
                    stillUp = true;
            }
            xSemaphoreGive(s_stateLock);
            return stillUp;
        }

        bool attached(Role role)
        {
            return s_receive[index(role)].load(std::memory_order_acquire) != nullptr;
        }

        void setClientLink(const uint8_t *mac)
        {
            portENTER_CRITICAL(&s_linkLock);
            s_clientLinkSet = mac != nullptr;
            if (mac != nullptr)
                memcpy(s_clientLink, mac, sizeof(s_clientLink));
            else
                memset(s_clientLink, 0, sizeof(s_clientLink));
            portEXIT_CRITICAL(&s_linkLock);
        }

        SendScope::SendScope(Role role)
        {
            if (ensureLocks())
                xSemaphoreTake(s_sendLock, portMAX_DELAY);
            s_inFlight.store(static_cast<uint8_t>(role), std::memory_order_release);
        }

        SendScope::~SendScope()
        {
            if (s_sendLock != nullptr)
                xSemaphoreGive(s_sendLock);
        }
    }
}

#endif // NM_NETWORK_ESPNOW || NM_GATEWAY_ESPNOW || NM_GATEWAY_ESPNOW_UPLINK
