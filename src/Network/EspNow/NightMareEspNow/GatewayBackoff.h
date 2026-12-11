#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The gateways a client is leaving alone for a while, after a BUSY or a
// goodbye DISCONNECT. Per MAC, so the client keeps looking for another gateway
// meanwhile, and always bounded: BUSY is unauthenticated, and the most a forged
// one can do is keep the client off one address for MaxBusyS.

namespace NightMare
{
    class GatewayBackoff
    {
    public:
        static constexpr size_t Capacity = 4;
        static constexpr uint16_t MaxBusyS = 30;    // BUSY, from anyone
        static constexpr uint16_t MaxGoodbyeS = 60; // DISCONNECT, authenticated

        // Blocks `mac` for retryAfterS, clamped to 1..limitS. A full table
        // drops the entry that would have expired first.
        void block(const uint8_t mac[6], uint64_t nowUs, uint16_t retryAfterS, uint16_t limitS)
        {
            uint16_t seconds = retryAfterS == 0 ? 1 : retryAfterS;
            if (seconds > limitS)
                seconds = limitS;
            Entry *slot = find(mac);
            if (slot == nullptr)
            {
                slot = &entries_[0];
                for (Entry &entry : entries_)
                    if (entry.untilUs < slot->untilUs)
                        slot = &entry;
            }
            memcpy(slot->mac, mac, sizeof(slot->mac));
            slot->untilUs = nowUs + static_cast<uint64_t>(seconds) * 1000000u;
        }

        bool blocked(const uint8_t mac[6], uint64_t nowUs)
        {
            const Entry *entry = find(mac);
            return entry != nullptr && nowUs < entry->untilUs;
        }

        void clear()
        {
            for (Entry &entry : entries_)
                entry = Entry();
        }

    private:
        struct Entry
        {
            uint8_t mac[6] = {};
            uint64_t untilUs = 0; // 0: free
        };

        Entry *find(const uint8_t mac[6])
        {
            for (Entry &entry : entries_)
                if (entry.untilUs != 0 && memcmp(entry.mac, mac, sizeof(entry.mac)) == 0)
                    return &entry;
            return nullptr;
        }

        Entry entries_[Capacity];
    };
}
