#include "SubscriptionPlan.h"
#include <algorithm>

namespace NightMare
{
namespace
{
std::vector<std::string> levels(const std::string &filter)
{
    std::vector<std::string> out;
    size_t start = 0;
    while (true)
    {
        const size_t slash = filter.find('/', start);
        if (slash == std::string::npos)
        {
            out.push_back(filter.substr(start));
            return out;
        }
        out.push_back(filter.substr(start, slash - start));
        start = slash + 1;
    }
}

bool contains(const std::vector<std::string> &list, const std::string &value)
{
    return std::find(list.begin(), list.end(), value) != list.end();
}

// Drops repeats and every filter another one covers. Order is kept.
std::vector<std::string> uncovered(const std::vector<std::string> &filters)
{
    std::vector<std::string> out;
    for (size_t i = 0; i < filters.size(); ++i)
    {
        bool drop = false;
        for (size_t j = 0; !drop && j < filters.size(); ++j)
            if (j != i && FilterCovers(filters[j], filters[i]))
                // Of two that cover each other (equal ones), the first stays.
                drop = j < i || !FilterCovers(filters[i], filters[j]);
        if (!drop)
            out.push_back(filters[i]);
    }
    return out;
}

// The filter one step wider than `filter`, or empty when it has none.
std::string widerFilter(const std::string &filter, bool anyOwner)
{
    const std::vector<std::string> part = levels(filter);
    if (part.size() == 4 && part[1] == "resource" && part[3] != "#")
        return (anyOwner ? std::string("+") : part[0]) + "/resource/+/" + part[3];
    if (anyOwner && part.size() == 3 && part[1] == "manifest")
        return "+/manifest/" + part[2];
    return std::string();
}

// Merges one group at a time, the largest first, until it fits.
void widen(std::vector<std::string> &filters, size_t limit, bool anyOwner)
{
    while (filters.size() > limit)
    {
        std::string best;
        size_t bestCount = 1; // a group of one saves nothing
        for (const std::string &filter : filters)
        {
            const std::string wide = widerFilter(filter, anyOwner);
            if (wide.empty())
                continue;
            size_t count = 0;
            for (const std::string &other : filters)
                if (FilterCovers(wide, other))
                    ++count;
            if (count > bestCount)
            {
                best = wide;
                bestCount = count;
            }
        }
        if (best.empty())
            return;
        std::vector<std::string> next;
        for (const std::string &filter : filters)
            if (!FilterCovers(best, filter))
                next.push_back(filter);
        next.push_back(best);
        filters.swap(next);
    }
}
}

bool FilterCovers(const std::string &wide, const std::string &narrow)
{
    const std::vector<std::string> w = levels(wide);
    const std::vector<std::string> n = levels(narrow);
    for (size_t i = 0; i < w.size(); ++i)
    {
        if (w[i] == "#")
            return true; // also the parent level: a/# covers a
        if (i >= n.size() || n[i] == "#")
            return false;
        if (w[i] != "+" && w[i] != n[i])
            return false;
    }
    return w.size() == n.size();
}

std::vector<std::string> PlanSubscriptions(const std::vector<std::string> &declared, size_t limit)
{
    std::vector<std::string> plan = uncovered(declared);
    if (limit == 0 || plan.size() <= limit)
        return plan;
    widen(plan, limit, false);
    widen(plan, limit, true);
    if (plan.size() > limit)
        return {"#"};
    return plan;
}

void SubscriptionSync::reset()
{
    limit_ = initialLimit_;
    held_.clear();
    overAsked_.clear();
    widened_ = false;
}

std::vector<SubscriptionSync::Change> SubscriptionSync::update(const std::vector<std::string> &declared,
                                                               const std::string *added, bool again)
{
    const std::vector<std::string> plan = PlanSubscriptions(declared, limit_);
    std::vector<Change> subscribes, unsubscribes;
    size_t fresh = 0;
    widened_ = false;
    for (const std::string &filter : plan)
    {
        const bool held = contains(held_, filter);
        fresh += held ? 0 : 1;
        if (again || !held)
            subscribes.push_back({true, filter});
        widened_ = widened_ || !contains(declared, filter);
    }
    for (const std::string &filter : held_)
        if (!contains(plan, filter))
            unsubscribes.push_back({false, filter});

    if (added != nullptr && !again)
        for (const std::string &filter : plan)
            if (FilterCovers(filter, *added))
            {
                if (contains(held_, filter))
                    subscribes.push_back({true, filter});
                break;
            }

    // Subscribing first leaves no gap; with no room for both, the old go first.
    const bool room = limit_ == 0 || held_.size() + fresh <= limit_;
    std::vector<Change> changes = room ? subscribes : unsubscribes;
    const std::vector<Change> &second = room ? unsubscribes : subscribes;
    changes.insert(changes.end(), second.begin(), second.end());
    held_ = plan;
    return changes;
}

bool SubscriptionSync::refused(const std::string &filter)
{
    const auto it = std::find(held_.begin(), held_.end(), filter);
    const bool wasHeld = it != held_.end();
    if (wasHeld)
        held_.erase(it);
    const auto early = std::find(overAsked_.begin(), overAsked_.end(), filter);
    if (early != overAsked_.end())
    {
        overAsked_.erase(early);
        return wasHeld; // ask again, now that there is room
    }
    if (!wasHeld || limit_ == 0 || limit_ == 1)
        return false;
    overAsked_ = held_;
    if (limit_ > MinSessionFilters)
        limit_ = MinSessionFilters;
    else
        // A gateway that keeps less than it must. What it did take says how much.
        limit_ = std::max<size_t>(1, std::min(limit_ - 1, held_.size()));
    return true;
}

bool SubscriptionSync::takesEverything() const
{
    return contains(held_, "#");
}
}
