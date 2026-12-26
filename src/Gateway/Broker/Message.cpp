#include <NightMare/Features.h>
#if NM_ENABLE_GATEWAY
#include <Gateway/Broker/Message.h>
#include <Gateway/Broker/Topic.h>
#include <Core/TopicFilter.h>
#include <algorithm>
#include <utility>

namespace NightMare
{
    namespace
    {
        // The vault serves every link, so it takes the longest topic any of
        // them carries. A replay to older firmware skips what does not fit.
        constexpr size_t MaxRetainedTopicLength = MaxTopicFilterLength;

        // Where the topic starts, its length and the flag. False: malformed.
        bool readStart(const uint8_t *data, size_t length, bool oldLayout, size_t &start, size_t &topicLength,
                       bool &retained)
        {
            start = oldLayout ? 1 : 2;
            if (data == nullptr || length < start)
                return false;
            topicLength = oldLayout ? data[0] & 0x3F : data[1];
            retained = (data[0] & (oldLayout ? 0x80 : 0x01)) != 0;
            return topicLength != 0 && length >= start + topicLength;
        }
    }

    Message Message::fromTopicAndPayload(const std::string &topic, const std::vector<uint8_t> &payload, bool persistent, Direction direction)
    {
        Message message;
        message.direction = direction;
        message.topic = topic;
        message.payload = payload;
        message.persistent = persistent;
        return message;
    }

    Message Message::fromRawData(const uint8_t *data, size_t length, bool oldLayout)
    {
        Message message;
        size_t start = 0;
        size_t topicLength = 0;
        bool retained = false;
        if (!readStart(data, length, oldLayout, start, topicLength, retained))
            return message;
        message.direction = Direction::LOCAL_TO_REMOTE;
        message.persistent = retained;
        message.topic.assign(reinterpret_cast<const char *>(data + start), topicLength);
        message.payload.assign(data + start + topicLength, data + length);
        return message;
    }

    Message Message::fromRawData(std::vector<uint8_t> &&raw, bool oldLayout)
    {
        Message message;
        size_t start = 0;
        size_t topicLength = 0;
        bool retained = false;
        if (!readStart(raw.data(), raw.size(), oldLayout, start, topicLength, retained))
            return message;
        message.direction = Direction::LOCAL_TO_REMOTE;
        message.persistent = retained;
        message.topic.assign(reinterpret_cast<const char *>(raw.data() + start), topicLength);
        raw.erase(raw.begin(), raw.begin() + start + topicLength);
        message.payload = std::move(raw);
        return message;
    }

    std::vector<uint8_t> Message::toRawData(bool oldLayout) const
    {
        std::vector<uint8_t> raw;
        if (!isValidPublishTopic(topic, oldLayout ? MaxTopicLength : MaxTopicFilterLength))
            return raw;

        raw.reserve(2 + topic.size() + payload.size());
        if (oldLayout)
            raw.push_back(static_cast<uint8_t>((persistent ? 0x80 : 0) | topic.size()));
        else
        {
            raw.push_back(persistent ? 1 : 0);
            raw.push_back(static_cast<uint8_t>(topic.size()));
        }
        raw.insert(raw.end(), topic.begin(), topic.end());
        raw.insert(raw.end(), payload.begin(), payload.end());
        return raw;
    }

    bool MessageVault::retainMessage(const std::string &topic, const std::vector<uint8_t> &payload, uint32_t payload_length, Direction direction, uint64_t nowMs)
    {
        if (!isValidPublishTopic(topic, MaxRetainedTopicLength))
            return false;

        std::lock_guard<std::mutex> guard(lock_);
        const size_t length = std::min<size_t>(payload_length, payload.size());
        if (length == 0)
        {
            const bool removed = retained.erase(topic) > 0;
            if (removed)
                bumpVersion();
            return removed;
        }

        RetainedEntry &entry = retained[topic];
        Message &slot = entry.message;
        slot.direction = direction;
        slot.topic = topic;
        slot.payload.assign(payload.begin(), payload.begin() + length);
        slot.persistent = true;
        entry.updatedAtMs = nowMs;
        entry.revisions++;
        bumpVersion();
        return true;
    }

    bool MessageVault::getMessagesForTopic(const std::string &topic, std::vector<Message> &output)
    {
        std::lock_guard<std::mutex> guard(lock_);
        bool found = false;
        for (const auto &entry : retained)
        {
            if (topicMatchesPattern(entry.first, topic))
            {
                output.push_back(entry.second.message);
                found = true;
            }
        }
        return found;
    }

    size_t MessageVault::snapshot(std::vector<RetainedEntry> &output, uint32_t *version)
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (version != nullptr)
            *version = version_;
        output.reserve(output.size() + retained.size());
        for (const auto &entry : retained)
            output.push_back(entry.second);
        return retained.size();
    }

    uint32_t MessageVault::version()
    {
        std::lock_guard<std::mutex> guard(lock_);
        return version_;
    }

    size_t MessageVault::size()
    {
        std::lock_guard<std::mutex> guard(lock_);
        return retained.size();
    }
}

#endif // NM_ENABLE_GATEWAY
