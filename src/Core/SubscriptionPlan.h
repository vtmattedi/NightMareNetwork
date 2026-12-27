#pragma once
#include <cstddef>
#include <string>
#include <vector>

// Which filters to ask a link for, when a node needs more topics than the link
// keeps filters (SUB rules). No platform dependency.
namespace NightMare
{
// What every gateway keeps for one session, at least. A node starts by assuming
// more (LinkFilterLimit) and comes down to this when it is refused.
constexpr size_t MinSessionFilters = 32;
constexpr size_t LinkFilterLimit = 128;

// True when every topic `narrow` matches is matched by `wide` too.
bool FilterCovers(const std::string &wide, const std::string &narrow);

// The filters to hold so that every topic of `declared` arrives, in at most
// `limit` filters (0: no limit). It widens only as far as it must: exact filters,
// then <owner>/resource/+/<leaf>, then +/resource/+/<leaf>, then #.
std::vector<std::string> PlanSubscriptions(const std::vector<std::string> &declared, size_t limit);

// The filters one session holds, and what has to be sent to make them right.
class SubscriptionSync
{
public:
    struct Change
    {
        bool subscribe; // false: unsubscribe
        std::string filter;
    };

    explicit SubscriptionSync(size_t limit = 0) : initialLimit_(limit), limit_(limit) {}

    // A new session holds nothing. The limit learned from a refusal is kept
    // until then only: the next session may be with another gateway.
    void reset();

    // What to send, in order. `added`, when not null, is a filter the caller has
    // just asked for: if a held filter already covers it, that one is sent again,
    // because a repeated SUBSCRIBE is what brings the retained messages.
    // `again` sends every planned filter, held or not: a node that wants the
    // retained messages once more.
    std::vector<Change> update(const std::vector<std::string> &declared, const std::string *added = nullptr,
                               bool again = false);

    // The gateway refused `filter`. True when update() has something to send.
    bool refused(const std::string &filter);

    const std::vector<std::string> &held() const { return held_; }
    size_t limit() const { return limit_; }
    // Some held filter takes more than was declared, so what arrives needs sorting.
    bool widened() const { return widened_; }
    // Everything is being asked for.
    bool takesEverything() const;

private:
    size_t initialLimit_;
    size_t limit_;
    std::vector<std::string> held_;
    bool widened_ = false;
    // Asked for under a higher limit: their refusals are expected and say nothing new.
    std::vector<std::string> overAsked_;
};
}
