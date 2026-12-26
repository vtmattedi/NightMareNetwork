#include <NightMare/Features.h>
#if NM_NETWORK_ESPNOW || NM_GATEWAY_ESPNOW_UPLINK

#include "EspNowClient.h"
#include "NightMareEspNow/Auth.h"
#include "NightMareEspNow/Frame.h"
#include "NightMareEspNow/GatewayBackoff.h"
#include "NightMareEspNow/Radio.h"
#include "NightMareEspNow/Seal.h"
#include "Core/Logs.h"
#include "Core/DeviceIdentity.h"
#include "../WiFiRadio/NmStaLink.h"
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if __has_include(<creds.h>)
#include <creds.h>
#endif
#ifndef NM_ESPNOW_PSK
#error "The ESP-NOW client needs NM_ESPNOW_PSK (the gateway's ESP-NOW network key) defined in creds.h"
#endif
static_assert(sizeof(NM_ESPNOW_PSK) - 1 >= NightMare::EspNowAuth::MinPskLength,
              "NM_ESPNOW_PSK must be at least 16 characters");

namespace NightMare::EspNowClient
{
    namespace
    {
        namespace Auth = NightMare::EspNowAuth;
        namespace Radio = NightMare::EspNowRadio;

        // Use the shared NightMare logger for consistent connection diagnostics.
        constexpr char TagLink[] = "ESPNOW";  // search, handshake, session state
        constexpr char TagTx[] = "ESPNOW-TX"; // outgoing frames
        constexpr char TagRx[] = "ESPNOW-RX"; // incoming frames
        constexpr uint32_t SearchIntervalMs = 3000;   // probe rate on a fixed/AP channel
        constexpr uint32_t HopIntervalMs = 300;       // dwell per channel while hopping
        constexpr uint32_t HandshakeStepMs = 1000;    // CONNECT->CHALLENGE, AUTH->CONNACK
        constexpr uint32_t SecuringRetryMs = 300;     // between encrypted PINGs while SECURING
        constexpr uint8_t SecuringPings = 5;          // then the handshake failed
        constexpr uint8_t HandshakeAttempts = 3;      // on one gateway before searching again
        constexpr uint32_t RejectedBackoffMs = 10000; // after AUTH_FAILED / UNSUPPORTED_VERSION
        constexpr uint32_t MinHeartbeatMs = 1000;
        constexpr uint32_t MaxHeartbeatMs = 120000;
        constexpr uint8_t LastHopChannel = 13;
        constexpr uint32_t SendTimeoutMs = 50;
        constexpr uint32_t ReassemblyTimeoutMs = 5000;
        constexpr uint8_t BroadcastMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        constexpr uint8_t Psk[] = NM_ESPNOW_PSK;
        constexpr size_t PskLength = sizeof(Psk) - 1; // not the terminator

        // This device's namespace, copied in begin() (empty = legacy, NM protocol 0;
        // otherwise protocol 1). A change takes effect after a restart.
        char nsId[Auth::MaxNamespaceLength + 1] = {}; // NUL-terminated for logging
        size_t nsIdLength = 0;
        uint32_t nsTag = 0;
        // How long the log stays quiet about a gateway on the other protocol.
        constexpr uint32_t OtherProtocolLogMs = 30000;

        // `lock` (spinlock, tiny critical sections only) guards what the API and
        // the receive callback read: state, gateway, cid, rtt, message ids, callbacks.
        // `willMutex` guards the last will; `sendMutex` serialises
        // transmissions, since ESP-NOW allows one in flight.
        // Everything else about the handshake belongs to the client task alone.
        portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
        SemaphoreHandle_t willMutex = nullptr;
        SemaphoreHandle_t sendMutex = nullptr;
        SemaphoreHandle_t sendDone = nullptr;
        SemaphoreHandle_t pendingMutex = nullptr; // guards pendingControl
        TaskHandle_t task = nullptr;
        volatile bool running = false;
        volatile bool taskExited = true;

        Settings settings;
        State currentState = State::STOPPED;
        bool gatewayKnown = false;
        uint8_t gatewayMac[6] = {};
        char selectedGatewayId[65] = {};
        bool gatewayGenerationKnown = false;
        uint64_t gatewayGeneration = 0;
        uint16_t cid = 0;
        uint32_t lastRttMs = 0;
        uint16_t nextMessageId = 1;
        StateCallback stateCallback = nullptr;
        MessageCallback messageCallback = nullptr;

        bool willSet = false;
        std::vector<uint8_t> willRaw;

        // Client-task only.
        struct Handshake
        {
            uint8_t selfMac[6] = {};
            uint64_t clientNonce = 0;
            uint64_t gatewayNonce = 0;
            uint16_t connectId = 0; // CHALLENGE echoes it
            uint16_t authId = 0;    // CONNACK echoes it
            uint16_t pingId = 0;    // PONG echoes it
            uint64_t pingSentUs = 0;
            uint8_t pingTries = 0;
            uint8_t missed = 0;
            uint8_t failures = 0;
            uint32_t heartbeatMs = 0;
            uint64_t deadlineUs = 0;
            uint64_t backoffUntilUs = 0;
            // Checks that a DISCONNECT comes from the gateway of this session.
            uint8_t byeKey[Auth::GoodbyeKeySize] = {};
            bool byeKeySet = false;
        } hs;

        // Session frames are encrypted here, not by the radio. The sealer belongs
        // to whoever holds sendMutex, the opener to the client task.
        EspNowSeal::Sealer sealer;
        EspNowSeal::Opener opener;

        // Gateways that said they are busy or going away. Client task only.
        GatewayBackoff gatewayBackoff;

        // Keyed by cid + messageId: a new session may reuse a messageId, and its
        // fragments must never join a message left over from the old one.
        struct Reassembly
        {
            bool active = false;
            uint16_t cid = 0;
            uint16_t messageId = 0;
            uint8_t nextFrame = 0;
            uint8_t totalFrames = 0;
            uint64_t startedUs = 0;
            std::vector<uint8_t> buffer;
        } reassembly; // client task only

        uint64_t nowUs() { return static_cast<uint64_t>(esp_timer_get_time()); }

        // Set by the send callback, read after sendDone: whether the peer
        // MAC-acknowledged the last unicast (a broadcast always reports success).
        volatile esp_now_send_status_t lastSendStatus = ESP_NOW_SEND_SUCCESS;

        struct MacText
        {
            char text[18];
        };

        MacText macText(const uint8_t *mac)
        {
            MacText out;
            snprintf(out.text, sizeof(out.text), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
                     mac[2], mac[3], mac[4], mac[5]);
            return out;
        }

        uint8_t currentChannel()
        {
            uint8_t primary = 0;
            wifi_second_chan_t second;
            esp_wifi_get_channel(&primary, &second);
            return primary;
        }

        // --- Receive-side warnings ---------------------------------------------
        // The receive callback runs on the Wi-Fi task, which has no stack to spare for
        // formatting a log line (NMLog plus stdio, the same thing that overflowed
        // sys_evt). It only queues plain data here; rxLogTask formats and prints it.
        enum class RxNote : uint8_t
        {
            MessageIgnored, // value: 1 = not our gateway, 0 = not our session
            QueueFull,
            OtherProtocol, // value: the NM protocol the sender speaks
        };

        struct RxEvent
        {
            RxNote note;
            uint8_t type;
            int8_t rssi;
            uint16_t messageId;
            uint16_t cid;
            uint8_t mac[6];
            int32_t value;
        };

        constexpr UBaseType_t RxLogDepth = 16;
        QueueHandle_t rxLogQueue = nullptr;
        TaskHandle_t rxLogTask = nullptr;

        void note(RxNote what, const uint8_t *mac, const FrameHeader *header = nullptr,
                  int rssi = 0, int32_t value = 0)
        {
            if (rxLogQueue == nullptr)
                return;
            RxEvent event{};
            event.note = what;
            if (mac != nullptr)
                memcpy(event.mac, mac, 6);
            if (header != nullptr)
            {
                event.type = header->type;
                event.messageId = header->messageId;
                event.cid = header->cid;
            }
            event.rssi = static_cast<int8_t>(rssi);
            event.value = value;
            xQueueSend(rxLogQueue, &event, 0); // full: drop the note, never stall the Wi-Fi task
        }

        void printRxEvent(const RxEvent &e)
        {
            const MacText from = macText(e.mac);
            const char *type = frameTypeName(e.type);
            switch (e.note)
            {
            case RxNote::MessageIgnored:
                LOG_WARNING(TagRx, "MESSAGE #%u from %s ignored: %s", e.messageId, from.text,
                            e.value != 0 ? "not our gateway" : "not our session");
                break;
            case RxNote::QueueFull:
                LOG_WARNING(TagRx, "%s #%u from %s dropped: client queue full", type, e.messageId,
                            from.text);
                break;
            case RxNote::OtherProtocol:
            {
                static uint32_t lastLogMs = 0;
                const uint32_t nowMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
                if (lastLogMs != 0 && nowMs - lastLogMs < OtherProtocolLogMs)
                    break;
                lastLogMs = nowMs == 0 ? 1 : nowMs;
                LOG_WARNING(TagRx,
                            "%s from %s speaks NM protocol %d but this device speaks %u (namespace '%s'): "
                            "gateway and device must use the same namespace setting",
                            type, from.text, static_cast<int>(e.value), activeProtocolVersion(),
                            nsIdLength > 0 ? nsId : "(legacy)");
                break;
            }
            }
        }

        // Created once and never torn down: it only blocks on its queue, and keeping it
        // alive avoids a race with a quick end()/begin() leaving no printer running.
        void rxLogTaskMain(void *)
        {
            RxEvent event;
            for (;;)
                if (xQueueReceive(rxLogQueue, &event, portMAX_DELAY) == pdTRUE)
                    printRxEvent(event);
        }

        bool ensureRxLog()
        {
            if (rxLogQueue == nullptr)
                rxLogQueue = xQueueCreate(RxLogDepth, sizeof(RxEvent));
            if (rxLogQueue == nullptr)
                return false;
            if (rxLogTask == nullptr &&
                xTaskCreate(rxLogTaskMain, "espnow_rxlog", 3584, nullptr, 1, &rxLogTask) != pdPASS)
                rxLogTask = nullptr;
            return rxLogTask != nullptr;
        }

        // Handshake and heartbeat replies, handed from the receive callback to the
        // client task: answering them means sending, and a send blocks on the send
        // callback, which runs on the very task the receive callback does.
        struct RxFrame
        {
            uint8_t mac[6];
            Frame frame;
        };
        // Messages wait here too, so it has to take a burst: retained values after
        // a subscribe, or a long message in many frames.
        constexpr UBaseType_t ControlDepth = 24;
        QueueHandle_t controlQueue = nullptr;

        class Guard
        {
        public:
            explicit Guard(SemaphoreHandle_t m) : m_(m)
            {
                if (m_ != nullptr)
                    xSemaphoreTake(m_, portMAX_DELAY);
            }
            ~Guard()
            {
                if (m_ != nullptr)
                    xSemaphoreGive(m_);
            }
            Guard(const Guard &) = delete;
            Guard &operator=(const Guard &) = delete;

        private:
            SemaphoreHandle_t m_;
        };

        bool ensureMutexes()
        {
            portENTER_CRITICAL(&lock);
            const bool needed = willMutex == nullptr || sendMutex == nullptr || sendDone == nullptr ||
                                pendingMutex == nullptr;
            portEXIT_CRITICAL(&lock);
            if (!needed)
                return true;
            // Only called from begin()/the will setter before concurrent use.
            if (willMutex == nullptr)
                willMutex = xSemaphoreCreateMutex();
            if (sendMutex == nullptr)
                sendMutex = xSemaphoreCreateMutex();
            if (pendingMutex == nullptr)
                pendingMutex = xSemaphoreCreateMutex();
            if (sendDone == nullptr)
                sendDone = xSemaphoreCreateBinary();
            return willMutex != nullptr && sendMutex != nullptr && sendDone != nullptr && pendingMutex != nullptr;
        }

        void setState(State next)
        {
            StateCallback callback;
            portENTER_CRITICAL(&lock);
            const bool changed = currentState != next;
            currentState = next;
            callback = stateCallback;
            portEXIT_CRITICAL(&lock);
            if (changed && callback != nullptr)
                callback(next);
        }

        uint16_t currentCid()
        {
            portENTER_CRITICAL(&lock);
            const uint16_t value = cid;
            portEXIT_CRITICAL(&lock);
            return value;
        }

        void sendCallback(const esp_now_send_info_t *, esp_now_send_status_t status)
        {
            lastSendStatus = status;
            if (sendDone != nullptr)
                xSemaphoreGive(sendDone);
        }

        // Everything that belongs to a session leaves sealed.
        bool sendRaw(const uint8_t *mac, const Frame &plain)
        {
            Guard guard(sendMutex);
            Frame frame = plain;
            if (frame.header.cid != 0 && !sealer.seal(frame))
                return false;
            // One frame in flight on the radio, whether this side or the gateway side sends it.
            Radio::SendScope scope(Radio::Role::Client);
            xSemaphoreTake(sendDone, 0); // drop a stale completion from a timed-out send
            const esp_err_t err = esp_now_send(mac, reinterpret_cast<const uint8_t *>(&frame),
                                               frameSize(frame));
            if (err != ESP_OK)
            {
                LOG_WARNING(TagTx, "%s #%u to %s on ch %u: esp_now_send failed: %s",
                            frameTypeName(frame.header.type), frame.header.messageId,
                            macText(mac).text, currentChannel(), esp_err_to_name(err));
                return false;
            }
            if (xSemaphoreTake(sendDone, pdMS_TO_TICKS(SendTimeoutMs)) != pdTRUE)
            {
                LOG_WARNING(TagTx, "%s #%u to %s: no send completion within %lu ms",
                            frameTypeName(frame.header.type), frame.header.messageId,
                            macText(mac).text, static_cast<unsigned long>(SendTimeoutMs));
                return false;
            }
            // Reported, not acted on: the return value keeps meaning "the radio took it".
            if (lastSendStatus != ESP_NOW_SEND_SUCCESS)
                LOG_WARNING(TagTx, "%s #%u to %s: not acknowledged by the peer",
                            frameTypeName(frame.header.type), frame.header.messageId,
                            macText(mac).text);
            return true;
        }

        bool gatewayAddress(uint8_t out[6])
        {
            portENTER_CRITICAL(&lock);
            const bool known = gatewayKnown;
            if (known)
                memcpy(out, gatewayMac, 6);
            portEXIT_CRITICAL(&lock);
            return known;
        }

        uint16_t newMessageId()
        {
            portENTER_CRITICAL(&lock);
            const uint16_t id = nextMessageId++;
            if (nextMessageId == 0)
                nextMessageId = 1;
            portEXIT_CRITICAL(&lock);
            return id;
        }

        bool sendTo(const uint8_t *mac, FrameType type, uint16_t messageId, uint16_t frameCid,
                    const void *data = nullptr, size_t length = 0)
        {
            Frame frame{};
            if (!makeFrame(frame, type, messageId, frameCid, data, length))
            {
                LOG_ERROR(TagTx, "%s: %u data bytes exceed a frame", frameTypeName(static_cast<uint8_t>(type)),
                          static_cast<unsigned>(length));
                return false;
            }
            return sendRaw(mac, frame);
        }

        // Session traffic to the gateway: needs a session, carries its cid.
        // Control frames the gateway answers with an ACK (or ERROR REJECTED). A lost one would leave the
        // device silently under-subscribed or without its last will, so the client keeps each until it
        // is answered and repeats it. Data MESSAGEs stay best effort: state is retained and resynced.
        struct PendingControl
        {
            FrameType type;
            uint16_t id;
            uint8_t tries;
            uint64_t dueUs;
            std::vector<uint8_t> data;
        };
        static constexpr uint32_t ControlRetryMs = 400;
        static constexpr uint8_t ControlMaxTries = 4; // the first send and three repeats
        static constexpr size_t ControlMaxPending = 16;
        std::vector<PendingControl> pendingControl;

        static bool isAckedControl(FrameType type)
        {
            return type == FrameType::SUBSCRIBE || type == FrameType::UNSUBSCRIBE || type == FrameType::LAST_WILL;
        }

        void rememberControl(FrameType type, uint16_t id, const uint8_t *data, size_t length)
        {
            if (pendingMutex == nullptr)
                return;
            Guard guard(pendingMutex);
            if (pendingControl.size() >= ControlMaxPending)
            {
                LOG_WARNING(TagTx, "control frame backlog full, dropping the oldest (#%u)", pendingControl.front().id);
                pendingControl.erase(pendingControl.begin());
            }
            PendingControl entry{type, id, 1, nowUs() + static_cast<uint64_t>(ControlRetryMs) * 1000,
                                 std::vector<uint8_t>(data, data + length)};
            pendingControl.push_back(std::move(entry));
        }

        // An ACK (or a refusal, which will not change on a repeat) answers the frame with that id.
        void forgetControl(uint16_t id)
        {
            if (pendingMutex == nullptr)
                return;
            Guard guard(pendingMutex);
            for (size_t i = 0; i < pendingControl.size(); ++i)
            {
                if (pendingControl[i].id == id)
                {
                    pendingControl.erase(pendingControl.begin() + i);
                    return;
                }
            }
        }

        void clearControl()
        {
            if (pendingMutex == nullptr)
                return;
            Guard guard(pendingMutex);
            pendingControl.clear();
        }

        bool hasPendingControl()
        {
            if (pendingMutex == nullptr)
                return false;
            Guard guard(pendingMutex);
            return !pendingControl.empty();
        }

        // Repeats what is overdue. Called by the client task.
        void retryControl()
        {
            if (pendingMutex == nullptr || state() != State::CONNECTED)
                return;
            std::vector<PendingControl> due;
            {
                Guard guard(pendingMutex);
                const uint64_t now = nowUs();
                for (size_t i = 0; i < pendingControl.size();)
                {
                    PendingControl &entry = pendingControl[i];
                    if (now < entry.dueUs)
                    {
                        ++i;
                        continue;
                    }
                    if (entry.tries >= ControlMaxTries)
                    {
                        LOG_WARNING(TagTx, "%s #%u never acknowledged after %u tries",
                                    frameTypeName(static_cast<uint8_t>(entry.type)), entry.id, entry.tries);
                        pendingControl.erase(pendingControl.begin() + i);
                        continue;
                    }
                    ++entry.tries;
                    entry.dueUs = now + static_cast<uint64_t>(ControlRetryMs) * 1000;
                    due.push_back(entry);
                    ++i;
                }
            }
            uint8_t mac[6];
            const uint16_t session = currentCid();
            if (session == 0 || !gatewayAddress(mac))
                return;
            for (const PendingControl &entry : due)
            {
                LOG_DEBUG(TagTx, "%s #%u repeated (try %u)", frameTypeName(static_cast<uint8_t>(entry.type)), entry.id, entry.tries);
                sendTo(mac, entry.type, entry.id, session, entry.data.data(), entry.data.size());
            }
        }

        bool sendSession(FrameType type, const uint8_t *data, size_t length)
        {
            uint8_t mac[6];
            const uint16_t session = currentCid();
            if (session == 0 || !gatewayAddress(mac))
                return false;
            const uint16_t id = newMessageId();
            if (isAckedControl(type))
                rememberControl(type, id, data, length);
            return sendTo(mac, type, id, session, data, length);
        }

        // [retained:1][reserved:1][topicLength:6][topic][payload]
        bool encodeMessage(std::vector<uint8_t> &out, const char *topic, const uint8_t *payload,
                           size_t length, bool retained)
        {
            if (topic == nullptr || (payload == nullptr && length != 0))
                return false;
            const size_t topicLength = strlen(topic);
            if (topicLength == 0 || topicLength > MaxTopicLength ||
                strpbrk(topic, "+#") != nullptr)
                return false;
            out.clear();
            out.reserve(1 + topicLength + length);
            out.push_back(static_cast<uint8_t>((retained ? 0x80 : 0) | topicLength));
            out.insert(out.end(), topic, topic + topicLength);
            if (length > 0)
                out.insert(out.end(), payload, payload + length);
            return true;
        }

        bool sendMessageFrames(const std::vector<uint8_t> &raw)
        {
            uint8_t mac[6];
            const uint16_t session = currentCid();
            if (session == 0 || !gatewayAddress(mac))
                return false;
            const size_t totalFrames = (raw.size() + EspNowSeal::MaxData - 1) / EspNowSeal::MaxData;
            if (totalFrames == 0 || totalFrames > UINT8_MAX) // the header's fragment fields
                return false;
            const uint16_t id = newMessageId();
            for (size_t i = 0; i < totalFrames; ++i)
            {
                const size_t offset = i * EspNowSeal::MaxData;
                const size_t chunk = raw.size() - offset < EspNowSeal::MaxData ? raw.size() - offset
                                                                               : EspNowSeal::MaxData;
                Frame frame{};
                if (!makeFrame(frame, FrameType::MESSAGE, id, session, raw.data() + offset, chunk,
                               static_cast<uint8_t>(i), static_cast<uint8_t>(totalFrames)) ||
                    !sendRaw(mac, frame))
                    return false;
            }
            return true;
        }

        // --- Peer ---------------------------------------------------------------

        esp_now_peer_info_t gatewayPeer(const uint8_t *mac)
        {
            esp_now_peer_info_t peer = {};
            memcpy(peer.peer_addr, mac, 6);
            peer.channel = 0; // follow the station's channel
            peer.ifidx = WIFI_IF_STA;
            peer.encrypt = false;
            return peer;
        }

        bool setGateway(const uint8_t *mac)
        {
            esp_now_peer_info_t peer = gatewayPeer(mac);
            esp_err_t err = esp_now_add_peer(&peer);
            if (err == ESP_ERR_ESPNOW_EXIST)
                err = esp_now_mod_peer(&peer); // back to plaintext for the handshake
            if (err != ESP_OK)
            {
                LOG_ERROR(TagLink, "add gateway peer %s failed: %s", macText(mac).text,
                          esp_err_to_name(err));
                return false;
            }
            portENTER_CRITICAL(&lock);
            memcpy(gatewayMac, mac, 6);
            gatewayKnown = true;
            portEXIT_CRITICAL(&lock);
            Radio::setClientLink(mac); // its frames reach us even when a gateway shares the radio
            LOG(TagLink, "gateway %s on ch %u", macText(mac).text, currentChannel());
            return true;
        }

        void setGatewayIdentity(const Frame &beacon)
        {
            char id[sizeof(selectedGatewayId)] = {};
            beaconGatewayId(beacon, id, sizeof(id));
            uint64_t generation = 0;
            const bool generationKnown = beaconGeneration(beacon, generation);
            portENTER_CRITICAL(&lock);
            memcpy(selectedGatewayId, id, sizeof(selectedGatewayId));
            gatewayGenerationKnown = generationKnown;
            gatewayGeneration = generation;
            portEXIT_CRITICAL(&lock);
        }

        // A gateway first met through its CHALLENGE has no id yet, and routing
        // needs one to prefer this link over MQTT: take it from its beacons.
        void learnGatewayId(const Frame &beacon)
        {
            char id[sizeof(selectedGatewayId)] = {};
            if (!beaconGatewayId(beacon, id, sizeof(id)) || id[0] == '\0')
                return;
            portENTER_CRITICAL(&lock);
            memcpy(selectedGatewayId, id, sizeof(selectedGatewayId));
            portEXIT_CRITICAL(&lock);
        }

        bool updateGatewayGeneration(const Frame &beacon, uint64_t &previous, uint64_t &next)
        {
            if (!beaconGeneration(beacon, next))
                return false;
            portENTER_CRITICAL(&lock);
            const bool changed = gatewayGenerationKnown && gatewayGeneration != next;
            previous = gatewayGeneration;
            gatewayGenerationKnown = true;
            gatewayGeneration = next;
            portEXIT_CRITICAL(&lock);
            return changed;
        }

        void forgetGateway()
        {
            uint8_t mac[6];
            if (!gatewayAddress(mac))
                return;
            LOG(TagLink, "forgetting gateway %s", macText(mac).text);
            esp_now_del_peer(mac);
            Radio::setClientLink(nullptr);
            portENTER_CRITICAL(&lock);
            gatewayKnown = false;
            selectedGatewayId[0] = '\0';
            gatewayGenerationKnown = false;
            gatewayGeneration = 0;
            portEXIT_CRITICAL(&lock);
        }

        // Back to "no session": cid 0 and no keys, ready for a new handshake.
        void dropSession()
        {
            portENTER_CRITICAL(&lock);
            cid = 0;
            portEXIT_CRITICAL(&lock);
            reassembly.active = false;
            clearControl(); // the next session subscribes again from scratch
            Auth::wipe(&hs.clientNonce, sizeof(hs.clientNonce));
            Auth::wipe(&hs.gatewayNonce, sizeof(hs.gatewayNonce));
            Auth::wipe(hs.byeKey, sizeof(hs.byeKey));
            hs.byeKeySet = false;
            opener.clear();
            Guard guard(sendMutex);
            sealer.clear();
        }

        // --- Channel search -----------------------------------------------------

        // True only when no IP station owns the channel, so the client may pick it.
        // An associated station is pinned to its AP's channel. One with an AP configured but not
        // associated yet is mid-handshake (or retrying): retuning the radio under it every hop
        // breaks the join, the station retries, the next hop breaks that too, and neither ever
        // finishes. Leave the channel to the AP in both cases. With the network layer built this
        // does not arise: NmConnection suspends the station (WiFi_stop() clears its config)
        // whenever ESP-NOW is selected, so the search hops every channel. A radio-only device
        // has no station config at all and hops too.
        bool freeToTune()
        {
            wifi_config_t config = {};
            if (esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK && config.sta.ssid[0] != '\0')
                return false;
            return !NightMare::staAssociation();
        }

        // Whether the search should step through channels (no AP pins the radio, none is fixed).
        bool hoppingNow()
        {
            return settings.channel == 0 && freeToTune();
        }

        // Moves the radio to the next search channel, or the fixed one, when not pinned to an AP.
        void tuneForSearch()
        {
            if (!freeToTune())
                return;
            static uint8_t channel = 0;
            channel = settings.channel != 0 ? settings.channel
                                            : (channel >= LastHopChannel ? 1 : channel + 1);
            const esp_err_t err = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
            if (err != ESP_OK)
                LOG_WARNING(TagLink, "could not tune to ch %u: %s", channel, esp_err_to_name(err));
            else
                LOG_DEBUG(TagLink, "searching on ch %u", channel);
        }

        void wakeTask()
        {
            if (task != nullptr)
                xTaskNotifyGive(task);
        }

        // --- Handshake (client task) ------------------------------------------

        void setDeadline(uint32_t fromNowMs)
        {
            hs.deadlineUs = nowUs() + static_cast<uint64_t>(fromNowMs) * 1000;
        }

        // Broadcast even to a known gateway: a CONNECT has to get through
        // whatever state the gateway still holds for us, including an encrypted
        // peer from a session we lost (e.g. we rebooted). A broadcast also finds
        // a gateway we do not know yet: its CHALLENGE answers with its address.
        void sendConnect()
        {
            hs.clientNonce = Auth::freshNonce();
            hs.connectId = newMessageId();
            if (nsIdLength > 0)
            {
                ConnectPayloadV1 connect{};
                connect.clientNonce = hs.clientNonce;
                connect.capabilities = CAPABILITY_SEALED;
                connect.nsTag = nsTag;
                memcpy(connect.clientMac, hs.selfMac, 6);
                sendTo(BroadcastMac, FrameType::CONNECT, hs.connectId, 0, &connect, sizeof(connect));
                return;
            }
            const ConnectPayload connect{hs.clientNonce, CAPABILITY_SEALED};
            sendTo(BroadcastMac, FrameType::CONNECT, hs.connectId, 0, &connect, sizeof(connect));
        }

        void startHandshake()
        {
            dropSession();
            setState(State::CONNECTING);
            sendConnect();
            setDeadline(HandshakeStepMs);
        }

        void enterSearching(uint32_t backoffMs = 0)
        {
            dropSession();
            forgetGateway();
            hs.failures = 0;
            setState(State::SEARCHING);
            hs.backoffUntilUs = nowUs() + static_cast<uint64_t>(backoffMs) * 1000;
            hs.deadlineUs = hs.backoffUntilUs;
        }

        void handshakeFailed(const char *why)
        {
            ++hs.failures;
            LOG_WARNING(TagLink, "handshake failed (%s), attempt %u of %u", why, hs.failures,
                        HandshakeAttempts);
            if (hs.failures >= HandshakeAttempts)
                enterSearching();
            else
                startHandshake();
        }

        void sendPing()
        {
            uint8_t mac[6];
            const uint16_t session = currentCid();
            if (session == 0 || !gatewayAddress(mac))
                return;
            hs.pingId = newMessageId();
            hs.pingSentUs = nowUs();
            sendTo(mac, FrameType::PING, hs.pingId, session);
        }

        void restoreLastWill()
        {
            std::vector<uint8_t> will;
            {
                Guard guard(willMutex);
                if (willSet)
                    will = willRaw;
            }
            if (!will.empty() && !sendSession(FrameType::LAST_WILL, will.data(), will.size()))
                LOG_WARNING(TagLink, "could not restore LAST_WILL");
        }

        Auth::HandshakeContext handshakeContext(const uint8_t *gateway)
        {
            Auth::HandshakeContext context{};
            Auth::setNamespace(context, nsId, nsIdLength);
            memcpy(context.clientMac, hs.selfMac, 6); // the CONNECT's clientMac field
            memcpy(context.gatewayMac, gateway, 6);
            context.clientNonce = hs.clientNonce;
            context.gatewayNonce = hs.gatewayNonce;
            return context;
        }

        void onChallenge(const uint8_t *from, const Frame &frame)
        {
            const State now = state();
            if ((now != State::SEARCHING && now != State::CONNECTING) ||
                frame.header.messageId != hs.connectId)
                return; // a stale CHALLENGE, or one for another client's CONNECT

            uint8_t known[6];
            if (gatewayAddress(known))
            {
                if (memcmp(known, from, 6) != 0)
                    return; // another gateway answered our broadcast; we chose this one
            }
            else if (gatewayBackoff.blocked(from, nowUs()) || !setGateway(from))
            {
                return;
            }

            ChallengePayload challenge;
            memcpy(&challenge, frame.data, sizeof(challenge));
            hs.gatewayNonce = challenge.gatewayNonce;

            Auth::HandshakeContext context = handshakeContext(from);
            AuthPayload auth{};
            const bool ok = Auth::authProof(Psk, PskLength, context, auth.proof);
            Auth::wipe(&context, sizeof(context));
            if (!ok)
            {
                LOG_ERROR(TagLink, "could not compute the AUTH proof");
                handshakeFailed("no proof");
                return;
            }
            hs.authId = newMessageId();
            setState(State::AUTHENTICATING);
            sendTo(from, FrameType::AUTH, hs.authId, 0, &auth, sizeof(auth));
            setDeadline(HandshakeStepMs);
        }

        void onConnAck(const Frame &frame)
        {
            if (state() != State::AUTHENTICATING || frame.header.messageId != hs.authId)
                return;

            ConnAckPayload ack;
            memcpy(&ack, frame.data, sizeof(ack));
            uint32_t heartbeat = ack.heartbeatMs;
            if (heartbeat < MinHeartbeatMs)
                heartbeat = MinHeartbeatMs;
            if (heartbeat > MaxHeartbeatMs)
                heartbeat = MaxHeartbeatMs;
            hs.heartbeatMs = heartbeat;

            uint8_t mac[6];
            if (!gatewayAddress(mac))
                return;
            if ((ack.capabilities & CAPABILITY_SEALED) == 0)
            {
                // Either its firmware is older or someone changed our CONNECT on the
                // way. There is no falling back to the radio's encryption.
                LOG_ERROR(TagLink, "gateway %s cannot encrypt the session our way: update the gateway first",
                          macText(mac).text);
                gatewayBackoff.block(mac, nowUs(), 30, GatewayBackoff::MaxGoodbyeS);
                enterSearching();
                return;
            }
            Auth::HandshakeContext context = handshakeContext(mac);
            uint8_t up[EspNowSeal::KeySize];
            uint8_t down[EspNowSeal::KeySize];
            const bool derived = EspNowSeal::deriveKeys(Psk, PskLength, context, up, down);
            hs.byeKeySet = Auth::goodbyeKey(Psk, PskLength, context, hs.byeKey);
            Auth::wipe(&context, sizeof(context));
            Auth::wipe(&hs.clientNonce, sizeof(hs.clientNonce));
            Auth::wipe(&hs.gatewayNonce, sizeof(hs.gatewayNonce));
            if (derived)
            {
                opener.init(down);
                Guard guard(sendMutex);
                sealer.init(up);
            }
            Auth::wipe(up, sizeof(up));
            Auth::wipe(down, sizeof(down));
            if (!derived)
            {
                handshakeFailed("session key");
                return;
            }

            portENTER_CRITICAL(&lock);
            cid = frame.header.cid;
            portEXIT_CRITICAL(&lock);
            LOG(TagLink, "authenticated as session %u, securing", frame.header.cid);
            setState(State::SECURING);
            hs.pingTries = 1;
            sendPing();
            setDeadline(SecuringRetryMs);
        }

        void onPong(const Frame &frame)
        {
            if (frame.header.cid != currentCid() || frame.header.messageId != hs.pingId)
                return;
            const uint32_t rtt = static_cast<uint32_t>((nowUs() - hs.pingSentUs) / 1000);
            portENTER_CRITICAL(&lock);
            lastRttMs = rtt;
            portEXIT_CRITICAL(&lock);
            hs.missed = 0;
            if (state() != State::SECURING)
                return;

            // The PONG opened with the session key: both ends derived the same one.
            hs.failures = 0;
            uint8_t mac[6];
            gatewayAddress(mac);
            LOG(TagLink, "connected to gateway %s, session %u, rtt %lu ms, heartbeat %lu ms",
                macText(mac).text, frame.header.cid, static_cast<unsigned long>(rtt),
                static_cast<unsigned long>(hs.heartbeatMs));
            restoreLastWill();
            setState(State::CONNECTED);
            setDeadline(hs.heartbeatMs);
        }

        void onError(const Frame &frame)
        {
            const ErrorCode code = static_cast<ErrorCode>(frame.data[0]);
            const State now = state();
            switch (code)
            {
            case ErrorCode::AUTH_FAILED:
                if (now != State::AUTHENTICATING)
                    return;
                // The gateway answered, so it is in our namespace (or legacy on both
                // sides) and the proof is what failed: a different key.
                LOG_ERROR(TagLink, "gateway rejected our AUTH (AUTH_FAILED): NM_ESPNOW_PSK differs from "
                                   "the gateway's key for namespace '%s'",
                          nsIdLength > 0 ? nsId : "(legacy)");
                enterSearching(RejectedBackoffMs);
                return;
            case ErrorCode::UNSUPPORTED_VERSION:
                LOG_ERROR(TagLink, "gateway does not speak NM protocol %u (namespace '%s'): flash the "
                                   "gateway and its devices with the same namespace setting",
                          activeProtocolVersion(), nsIdLength > 0 ? nsId : "(legacy)");
                enterSearching(RejectedBackoffMs);
                return;
            case ErrorCode::INVALID_SESSION:
            case ErrorCode::NOT_CONNECTED:
                if (now != State::SECURING && now != State::CONNECTED)
                    return;
                LOG_WARNING(TagLink, "gateway no longer knows session %u, reconnecting", currentCid());
                if (now == State::CONNECTED)
                    setState(State::CONNECTING); // leaves CONNECTED before the new handshake
                startHandshake();
                return;
            case ErrorCode::REJECTED:
                forgetControl(frame.header.messageId); // a refusal does not change on a repeat
                LOG_WARNING(TagLink, "gateway refused request #%u (subscription table full?)",
                            frame.header.messageId);
                return;
            case ErrorCode::INVALID_FRAME:
                LOG_WARNING(TagLink, "gateway reports an invalid frame from us");
                return;
            }
        }

        // The gateway is ending our session: leave at once, so routing fails
        // over now instead of after missed heartbeats.
        void onDisconnect(const Frame &frame)
        {
            const State now = state();
            if ((now != State::SECURING && now != State::CONNECTED) || frame.header.cid != currentCid() ||
                frame.header.length != sizeof(GoodbyePayload) || !hs.byeKeySet)
                return;
            GoodbyePayload goodbye;
            memcpy(&goodbye, frame.data, sizeof(goodbye));
            uint8_t expected[Auth::GoodbyeTagSize];
            const bool genuine =
                Auth::goodbyeTag(hs.byeKey, frame.header.cid, goodbye.reason, goodbye.retryAfterS, expected) &&
                Auth::constantTimeEqual(expected, goodbye.tag, sizeof(expected));
            if (!genuine)
            {
                LOG_WARNING(TagLink, "ignoring a DISCONNECT that does not prove it is from our gateway");
                return;
            }
            uint8_t mac[6];
            if (!gatewayAddress(mac))
                return;
            LOG(TagLink, "gateway %s ended session %u: %s", macText(mac).text, frame.header.cid,
                linkReasonName(goodbye.reason));
            gatewayBackoff.block(mac, nowUs(), goodbye.retryAfterS, GatewayBackoff::MaxGoodbyeS);
            enterSearching();
        }

        // "I hear you but cannot serve you now." Unauthenticated, so it only
        // counts as the answer to our own CONNECT or AUTH, never touches an
        // established session, and costs a bounded wait on that one address.
        void onBusy(const uint8_t *from, const Frame &frame)
        {
            const State now = state();
            const bool answersConnect = (now == State::SEARCHING || now == State::CONNECTING) &&
                                        frame.header.messageId == hs.connectId;
            const bool answersAuth = now == State::AUTHENTICATING && frame.header.messageId == hs.authId;
            if (!answersConnect && !answersAuth)
                return;
            uint8_t known[6];
            const bool haveGateway = gatewayAddress(known);
            if (haveGateway && memcmp(known, from, 6) != 0)
                return;
            if (gatewayBackoff.blocked(from, nowUs()))
                return; // already waiting; a repeat does not extend it
            BusyPayload busy;
            memcpy(&busy, frame.data, sizeof(busy));
            LOG(TagLink, "gateway %s is busy (%s), leaving it alone for a while", macText(from).text,
                linkReasonName(busy.reason));
            gatewayBackoff.block(from, nowUs(), busy.retryAfterS, GatewayBackoff::MaxBusyS);
            // Straight back to searching: another gateway may answer.
            if (haveGateway)
                enterSearching();
        }

        void handleMessageFrame(const Frame &frame)
        {
            const FrameHeader &h = frame.header;
            const uint8_t *data = frame.data;
            size_t length = h.length;
            std::vector<uint8_t> whole;
            if (h.totalFrames > 1)
            {
                Reassembly &r = reassembly;
                if (r.active && (nowUs() - r.startedUs) / 1000 > ReassemblyTimeoutMs)
                    r.active = false;
                if (!r.active || r.cid != h.cid || r.messageId != h.messageId)
                {
                    if (h.frameIndex != 0)
                        return; // joined mid-message
                    r.active = true;
                    r.cid = h.cid;
                    r.messageId = h.messageId;
                    r.nextFrame = 0;
                    r.totalFrames = h.totalFrames;
                    r.startedUs = nowUs();
                    r.buffer.clear();
                }
                if (h.frameIndex != r.nextFrame)
                {
                    r.active = false; // out of order: drop the message
                    return;
                }
                r.buffer.insert(r.buffer.end(), frame.data, frame.data + h.length);
                if (++r.nextFrame < r.totalFrames)
                    return;
                r.active = false;
                whole.swap(r.buffer);
                data = whole.data();
                length = whole.size();
            }

            if (length < 1)
                return;
            const size_t topicLength = data[0] & 0x3F;
            if (topicLength == 0 || length < 1 + topicLength)
                return;
            MessageCallback callback;
            portENTER_CRITICAL(&lock);
            callback = messageCallback;
            portEXIT_CRITICAL(&lock);
            if (callback == nullptr)
                return;
            const std::string topic(reinterpret_cast<const char *>(data + 1), topicLength);
            callback(topic.c_str(), data + 1 + topicLength, length - 1 - topicLength,
                     (data[0] & 0x80) != 0);
        }

        void handleControl(RxFrame &rx)
        {
            if (isSealed(rx.frame.header))
            {
                // Forged, altered, repeated, or from an earlier session: no trace.
                if (rx.frame.header.cid != currentCid() || !opener.open(rx.frame) ||
                    validateFrame(reinterpret_cast<const uint8_t *>(&rx.frame), frameSize(rx.frame)) !=
                        FrameCheck::OK)
                    return;
            }
            uint8_t known[6];
            const bool haveGateway = gatewayAddress(known);
            const bool fromGateway = haveGateway && memcmp(known, rx.mac, 6) == 0;
            switch (static_cast<FrameType>(rx.frame.header.type))
            {
            case FrameType::BEACON:
                if (fromGateway)
                {
                    learnGatewayId(rx.frame);
                    uint64_t previous = 0;
                    uint64_t next = 0;
                    if (!updateGatewayGeneration(rx.frame, previous, next))
                        return;
                    LOG_WARNING(TagLink,
                                "gateway %s rebooted (generation %016llX -> %016llX); reconnecting",
                                macText(rx.mac).text, static_cast<unsigned long long>(previous),
                                static_cast<unsigned long long>(next));
                    startHandshake();
                    return;
                }
                if (state() != State::SEARCHING || haveGateway || nowUs() < hs.backoffUntilUs ||
                    gatewayBackoff.blocked(rx.mac, nowUs()))
                    return;
                if (!beaconSupports(rx.frame, EspNowFrameVersion::V1))
                {
                    LOG_WARNING(TagRx, "BEACON from %s does not offer V1 framing, ignored",
                                macText(rx.mac).text);
                    return;
                }
                LOG(TagRx, "BEACON from %s, connecting", macText(rx.mac).text);
                if (setGateway(rx.mac))
                {
                    setGatewayIdentity(rx.frame);
                    startHandshake();
                }
                return;
            case FrameType::CHALLENGE:
                onChallenge(rx.mac, rx.frame);
                return;
            case FrameType::CONNACK:
                if (fromGateway)
                    onConnAck(rx.frame);
                return;
            case FrameType::PONG:
                if (fromGateway)
                    onPong(rx.frame);
                return;
            case FrameType::MESSAGE:
                if (fromGateway && state() == State::CONNECTED)
                    handleMessageFrame(rx.frame);
                return;
            case FrameType::ACK:
                if (fromGateway)
                    forgetControl(rx.frame.header.messageId);
                return;
            case FrameType::ERROR:
                if (fromGateway)
                    onError(rx.frame);
                return;
            case FrameType::DISCONNECT:
                if (fromGateway)
                    onDisconnect(rx.frame);
                return;
            case FrameType::BUSY:
                onBusy(rx.mac, rx.frame);
                return;
            default:
                return;
            }
        }

        // Due work for the current state, once its deadline has passed.
        void runTimers()
        {
            const uint64_t now = nowUs();
            if (now < hs.deadlineUs)
                return;
            switch (state())
            {
            case State::SEARCHING:
            {
                if (now < hs.backoffUntilUs)
                {
                    hs.deadlineUs = hs.backoffUntilUs;
                    return;
                }
                const bool hopping = hoppingNow();
                if (hopping)
                    tuneForSearch(); // tune first, probe second, then a full dwell for the answer
                sendConnect();
                setDeadline(hopping ? HopIntervalMs : SearchIntervalMs);
                return;
            }
            case State::CONNECTING:
                // No answer at all is not AUTH_FAILED: a gateway of another
                // namespace or protocol stays silent on purpose.
                handshakeFailed(nsIdLength > 0
                                    ? "no CHALLENGE: no answer from the gateway; wrong namespace or it is not "
                                      "running NM protocol 1"
                                    : "no CHALLENGE");
                return;
            case State::AUTHENTICATING:
                handshakeFailed("no CONNACK");
                return;
            case State::SECURING:
                if (hs.pingTries >= SecuringPings)
                {
                    handshakeFailed("no PONG to the encrypted PING");
                    return;
                }
                ++hs.pingTries;
                sendPing();
                setDeadline(SecuringRetryMs);
                return;
            case State::CONNECTED:
                if (hs.missed >= settings.missedBeforeLost)
                {
                    LOG_WARNING(TagLink, "gateway silent for %u heartbeats, searching again",
                                settings.missedBeforeLost);
                    enterSearching();
                    return;
                }
                ++hs.missed;
                sendPing();
                setDeadline(hs.heartbeatMs);
                return;
            case State::STOPPED:
                return;
            }
        }

        // --- Receive callback (Wi-Fi task) --------------------------------------

        void receiveCallback(const esp_now_recv_info_t *info, const uint8_t *data, int len)
        {
            if (!running || info == nullptr || data == nullptr || len <= 0)
                return;
            // Runs on the Wi-Fi task: queue warnings with note(), never LOG -- see RxNote.
            const uint8_t *from = info->src_addr;
            const int rssi = info->rx_ctrl != nullptr ? info->rx_ctrl->rssi : 0;
            RxFrame rx;
            const FrameCheck check = decodeFrame(rx.frame, data, static_cast<size_t>(len));
            if (check != FrameCheck::OK)
            {
                // A gateway beaconing in the other protocol (legacy vs namespaced) is
                // the one mismatch worth telling the user about; the rest is noise.
                if (check == FrameCheck::UNSUPPORTED_PROTOCOL && static_cast<size_t>(len) >= FrameHeaderSize &&
                    data[3] == static_cast<uint8_t>(FrameType::BEACON))
                    note(RxNote::OtherProtocol, from, nullptr, rssi, nmProtocolVersion(data[2]));
                return;
            }
            const FrameHeader &header = rx.frame.header;

            uint8_t gateway[6];
            const bool fromGateway = gatewayAddress(gateway) && memcmp(gateway, from, 6) == 0;

            if (isSealed(header))
            {
                // Opened by the client task: this one has no stack for it.
                if (!fromGateway || header.cid != currentCid())
                {
                    if (static_cast<FrameType>(header.type) == FrameType::MESSAGE)
                        note(RxNote::MessageIgnored, from, &header, rssi, fromGateway ? 0 : 1);
                    return;
                }
            }
            else
            {
                // Readable: only what comes before a session, and beacons. Anyone
                // could have sent it, so nothing here may touch a session.
                switch (static_cast<FrameType>(header.type))
                {
                case FrameType::BEACON:
                    // While connected, only the exact selected gateway can make a
                    // beacon relevant. The client task compares its boot generation.
                    if (state() != State::SEARCHING && !fromGateway)
                        return;
                    break;
                case FrameType::ERROR:
                    if (state() == State::SECURING || state() == State::CONNECTED)
                        return;
                    break;
                case FrameType::CHALLENGE:
                case FrameType::CONNACK:
                case FrameType::BUSY:
                    break;
                default:
                    return;
                }
            }

            memcpy(rx.mac, from, 6);
            if (controlQueue == nullptr || xQueueSend(controlQueue, &rx, 0) != pdTRUE)
            {
                note(RxNote::QueueFull, from, &header, rssi);
                return;
            }
            wakeTask();
        }

        void clientTask(void *)
        {
            // 0 = not searching, 1 = hopping channels, 2 = held on the AP's (or the fixed) channel
            uint8_t lastMode = 0xFF;
            while (running)
            {
                const uint64_t now = nowUs();
                uint32_t waitMs = hs.deadlineUs > now
                                            ? static_cast<uint32_t>((hs.deadlineUs - now + 999) / 1000)
                                            : 0;
                // Unanswered control frames are checked on a short poll, not at the heartbeat's pace.
                if (waitMs > 100 && hasPendingControl())
                    waitMs = 100;
                if (waitMs > 0)
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(waitMs));
                if (!running)
                    break;

                RxFrame rx;
                while (xQueueReceive(controlQueue, &rx, 0) == pdTRUE)
                    handleControl(rx);
                runTimers();
                retryControl();

                const bool searching = state() == State::SEARCHING;
                const uint8_t mode = !searching ? 0 : hoppingNow() ? 1 : 2;
                if (mode != lastMode)
                {
                    lastMode = mode;
                    if (mode == 1)
                        LOG(TagLink, "searching: hopping ch 1..%u (no AP configured)", LastHopChannel);
                    else if (mode == 2)
                        LOG(TagLink, "searching: probing on ch %u every %lu ms (%s)",
                            currentChannel(), static_cast<unsigned long>(SearchIntervalMs),
                            settings.channel != 0 ? "fixed channel" : "channel follows the AP");
                }
            }
            taskExited = true;
            task = nullptr;
            vTaskDelete(nullptr);
        }
    }

    const char *stateName(State state)
    {
        switch (state)
        {
        case State::STOPPED: return "stopped";
        case State::SEARCHING: return "searching";
        case State::CONNECTING: return "connecting";
        case State::AUTHENTICATING: return "authenticating";
        case State::SECURING: return "securing";
        case State::CONNECTED: return "connected";
        }
        return "?";
    }

    bool begin(const Settings &config)
    {
        if (running)
            return true;
        if (config.missedBeforeLost == 0 || !ensureMutexes())
            return false;
        settings = config;

        if (controlQueue == nullptr)
            controlQueue = xQueueCreate(ControlDepth, sizeof(RxFrame));
        if (controlQueue == nullptr)
        {
            LOG_ERROR(TagLink, "could not allocate the control queue");
            return false;
        }
        xQueueReset(controlQueue);

        // Version policy: a namespaced device speaks NM protocol 1 only, a legacy
        // (empty namespace) one protocol 0 only. Set before the first frame.
        const std::string &ns = NightMare::Namespace();
        if (ns.length() > Auth::MaxNamespaceLength)
        {
            LOG_ERROR(TagLink, "namespace '%s' is longer than %u characters", ns.c_str(),
                      static_cast<unsigned>(Auth::MaxNamespaceLength));
            return false;
        }
        memset(nsId, 0, sizeof(nsId));
        memcpy(nsId, ns.data(), ns.length());
        nsIdLength = ns.length();
        nsTag = Auth::namespaceTag(nsId, nsIdLength);
        setActiveProtocolVersion(nsIdLength > 0 ? NM_PROTOCOL_VERSION_NS : NM_PROTOCOL_VERSION);

        hs = Handshake();
        gatewayBackoff.clear();
        esp_wifi_get_mac(WIFI_IF_STA, hs.selfMac);
        wifi_config_t station = {};
        const bool haveApConfig = esp_wifi_get_config(WIFI_IF_STA, &station) == ESP_OK &&
                                  station.sta.ssid[0] != '\0';
        LOG(TagLink, "starting on %s, ch %u, protocol %u, namespace '%s', lost after %u heartbeats, AP: %s",
            macText(hs.selfMac).text, currentChannel(), activeProtocolVersion(), nsId, config.missedBeforeLost,
            haveApConfig ? reinterpret_cast<const char *>(station.sta.ssid) : "(none)");

        if (!ensureRxLog())
            LOG_WARNING(TagLink, "no receive-side logging: could not start its task");

        // The namespace's PMK, the same one the gateway derives from the key and
        // namespace, not Espressif's default. The radio layer starts ESP-NOW
        // (power save off, PMK, broadcast peer) unless a gateway on this board
        // already did. Power save matters: in modem sleep the radio only wakes
        // around the AP's beacons, so the gateway's beacons and replies are missed.
        uint8_t pmk[Auth::PmkSize];
        const bool pmkOk = Auth::networkPmk(Psk, PskLength, nsId, nsIdLength, pmk);
        const bool attached = pmkOk && Radio::attach(Radio::Role::Client, pmk, receiveCallback, sendCallback);
        Auth::wipe(pmk, sizeof(pmk));
        if (!attached)
        {
            LOG_ERROR(TagLink, pmkOk ? "ESP-NOW could not start" : "could not derive the ESP-NOW PMK");
            return false;
        }

        portENTER_CRITICAL(&lock);
        gatewayKnown = false;
        selectedGatewayId[0] = '\0';
        cid = 0;
        lastRttMs = 0;
        portEXIT_CRITICAL(&lock);
        reassembly = Reassembly();

        running = true;
        taskExited = false;
        setState(State::SEARCHING);
        // 8 KB: NMLog::write formats on the stack, sendRaw can log, and frames are
        // opened here. Above the application's tasks, or a busy screen would let the
        // queue of received frames fill up.
        if (xTaskCreate(clientTask, "espnow_client", 8192, nullptr, 5, &task) != pdPASS)
        {
            LOG_ERROR(TagLink, "could not create the client task");
            running = false;
            taskExited = true;
            Radio::detach(Radio::Role::Client); // no gateway peer was added yet
            setState(State::STOPPED);
            return false;
        }
        return true;
    }

    void end()
    {
        if (!running)
            return;
        // A clean goodbye: the gateway ends the session without firing the last will.
        if (state() == State::CONNECTED)
            sendSession(FrameType::DISCONNECT, nullptr, 0);
        running = false;
        wakeTask();
        for (int i = 0; i < 100 && !taskExited; ++i)
            vTaskDelay(pdMS_TO_TICKS(10));
        // Deinit drops every peer, the session key with them, when the client was
        // the radio's only user. If a gateway keeps ESP-NOW up, drop ours by hand.
        uint8_t gateway[6];
        const bool hadGateway = gatewayAddress(gateway);
        if (Radio::detach(Radio::Role::Client) && hadGateway)
            esp_now_del_peer(gateway);
        portENTER_CRITICAL(&lock);
        gatewayKnown = false;
        selectedGatewayId[0] = '\0';
        cid = 0;
        portEXIT_CRITICAL(&lock);
        Auth::wipe(&hs, sizeof(hs));
        opener.clear();
        {
            Guard guard(sendMutex);
            sealer.clear();
        }
        setState(State::STOPPED);
    }

    State state()
    {
        portENTER_CRITICAL(&lock);
        const State s = currentState;
        portEXIT_CRITICAL(&lock);
        return s;
    }

    uint32_t rttMs()
    {
        portENTER_CRITICAL(&lock);
        const uint32_t v = lastRttMs;
        portEXIT_CRITICAL(&lock);
        return v;
    }

    uint16_t sessionId()
    {
        return currentCid();
    }

    std::string gatewayId()
    {
        char id[sizeof(selectedGatewayId)] = {};
        portENTER_CRITICAL(&lock);
        memcpy(id, selectedGatewayId, sizeof(id));
        portEXIT_CRITICAL(&lock);
        return std::string(id);
    }

    void onState(StateCallback callback)
    {
        portENTER_CRITICAL(&lock);
        stateCallback = callback;
        portEXIT_CRITICAL(&lock);
    }

    void onMessage(MessageCallback callback)
    {
        portENTER_CRITICAL(&lock);
        messageCallback = callback;
        portEXIT_CRITICAL(&lock);
    }

    bool subscribe(const char *filter)
    {
        if (filter == nullptr || filter[0] == '\0' || strlen(filter) > EspNowSeal::MaxData ||
            state() != State::CONNECTED || !ensureMutexes())
            return false;
        return sendSession(FrameType::SUBSCRIBE,
                           reinterpret_cast<const uint8_t *>(filter), strlen(filter));
    }

    bool unsubscribe(const char *filter)
    {
        if (filter == nullptr || filter[0] == '\0' || strlen(filter) > EspNowSeal::MaxData ||
            state() != State::CONNECTED || !ensureMutexes())
            return false;
        return sendSession(FrameType::UNSUBSCRIBE,
                           reinterpret_cast<const uint8_t *>(filter), strlen(filter));
    }

    bool setLastWill(const char *topic, const uint8_t *payload, size_t length, bool retained)
    {
        std::vector<uint8_t> raw;
        if (!encodeMessage(raw, topic, payload, length, retained) ||
            raw.size() > EspNowSeal::MaxData || !ensureMutexes())
            return false;
        {
            Guard guard(willMutex);
            willRaw = raw;
            willSet = true;
        }
        if (state() == State::CONNECTED)
            sendSession(FrameType::LAST_WILL, raw.data(), raw.size());
        return true;
    }

    bool clearLastWill()
    {
        if (!ensureMutexes())
            return false;
        bool hadWill = false;
        {
            Guard guard(willMutex);
            hadWill = willSet;
            willRaw.clear();
            willSet = false;
        }
        // A LAST_WILL whose topic length is 0 removes the stored will. A new
        // session starts without one, so only a live session needs telling.
        static const uint8_t NoWill[] = {0};
        if (hadWill && state() == State::CONNECTED)
            sendSession(FrameType::LAST_WILL, NoWill, sizeof(NoWill));
        return true;
    }

    bool publish(const char *topic, const uint8_t *payload, size_t length, bool retained)
    {
        if (state() != State::CONNECTED)
            return false;
        std::vector<uint8_t> raw;
        return encodeMessage(raw, topic, payload, length, retained) && sendMessageFrames(raw);
    }
}

#endif // NM_NETWORK_ESPNOW || NM_GATEWAY_ESPNOW_UPLINK
