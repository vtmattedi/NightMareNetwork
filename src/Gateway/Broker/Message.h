#pragma once
#include <stdint.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>
namespace NightMare
{
    enum class Direction : uint8_t
    {
        LOCAL_TO_REMOTE,
        REMOTE_TO_LOCAL,
    };
    struct Message
    {
        Direction direction = Direction::LOCAL_TO_REMOTE;
        std::string topic;
        std::vector<uint8_t> payload;
        bool persistent = false;
        static Message fromTopicAndPayload(const std::string &topic, const std::vector<uint8_t> &payload, bool persistent = false, Direction direction = Direction::LOCAL_TO_REMOTE);
        // The data of MESSAGE and LAST_WILL, on every link (spec/links/session.md):
        //     [ flags u8, bit 0 = retained ][ topic length u8 ][ topic ][ payload ]
        // `oldLayout` is what ESP-NOW firmware from before sealed sessions uses:
        //     [ retained: bit 7, topic length: bits 0-5 ][ topic ][ payload ]
        // An empty topic in the result means the buffer was malformed.
        static Message fromRawData(const uint8_t *data, size_t length, bool oldLayout);
        // Consumes a reassembly buffer without copying its potentially large payload.
        static Message fromRawData(std::vector<uint8_t> &&raw, bool oldLayout);
        // Empty if the topic can't be encoded.
        std::vector<uint8_t> toRawData(bool oldLayout) const;
    };
    // A retained message plus the bookkeeping the web UI shows for it.
    struct RetainedEntry
    {
        Message message;
        uint64_t updatedAtMs = 0; // caller's clock (uptime) when it was last replaced
        uint32_t revisions = 0;   // how many times this topic has been retained
    };
    // Written by the gateway task, read by the web server task: every public
    // member takes the lock.
    class MessageVault
    {
    public:
        // Retain a message for a specific topic. If a message already exists for that topic, it will be replaced.
        // If the payload is empty, the retained message for that topic will be deleted.
        // nowMs only feeds RetainedEntry::updatedAtMs.
        bool retainMessage(const std::string &topic, const std::vector<uint8_t> &payload, uint32_t payload_length, Direction direction = Direction::LOCAL_TO_REMOTE, uint64_t nowMs = 0);
        // Retrieve the retained message for a specific topic. Returns true if a message was found, false otherwise.
        // The topic is treated as a filter, so a subscriber gets every retained message below it.
        bool getMessagesForTopic(const std::string &topic, std::vector<Message> &output);
        // Copies every retained message, in topic order, for telemetry. `version`
        // (optional) is set to the vault version the copy corresponds to.
        size_t snapshot(std::vector<RetainedEntry> &output, uint32_t *version = nullptr);
        size_t size();
        // Changes on every retain, replace or delete, so a reader that has seen
        // version N knows its copy is current while version() is still N. Starts
        // at 1 and skips 0 on wrap, leaving 0 for "never fetched".
        uint32_t version();

    private:
        void bumpVersion() { if (++version_ == 0) version_ = 1; }

        std::mutex lock_;
        uint32_t version_ = 1;
        std::map<std::string, RetainedEntry> retained;
    };
}
