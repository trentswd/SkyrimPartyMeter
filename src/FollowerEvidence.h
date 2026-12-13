#pragma once

#include "WeaponEvidence.h"
#include "EffectApplications.h"

#include "Meter.h"

#include <deque>
#include <functional>
#include <string_view>

namespace party {
enum class ScriptEvent { resource, splatter, resourceWrite };

// Returns normalized, ID-only evidence. Empty means an invalid payload.
Json DecodeFollowerEvent(ScriptEvent event, Id sender, std::string_view payload, float number);

class FollowerEvidence {
public:
    static constexpr Time matchWindow = 180;
    // A rejected record never enters the time-ordered evidence queues.
    bool Push(Json record);
    void Flush(Time now, const std::function<void(Json&)>& emit, bool complete = false, bool reliable = true);
    void Clear();

private:
    struct Change {
        Time time{};
        std::uint64_t sequence{};
        Id target{};
        std::string av;
        double before{}, after{}, delta{};
    };
    struct ChangeRecord {
        Change value;
        Id source{}, engineSource{};
        bool direct{}, conflict{};
    };
    struct ResourceHint {
        Change value;
        Id source{}, spell{}, listener{};
        std::string skill;
        Json text;
        std::string cause;
        bool periodic{};
    };
    struct LaunchHint {
        Time time{};
        std::uint64_t sequence{};
        Id source{}, launcher{}, root{}, impact{};
        std::string phase;
    };
    static Change ReadChange(const Json& record);
    static bool Matches(const ResourceHint& hint, const ChangeRecord& record);
    const ResourceHint* HintFor(const ChangeRecord& record) const;
    const ChangeRecord* ChangeFor(const ResourceHint& hint) const;
    void LinkLaunch(Json& settlement) const;
    void Resolve(Json& record) const;

    WeaponEvidence weapons;
    EffectApplications applications;
    struct Pending {
        Json row;
        Time time, window;
        bool passive;
    };
    std::deque<Pending> pending;
    std::deque<ChangeRecord> changes;
    std::deque<ResourceHint> hints;
    std::deque<LaunchHint> launches;
    std::set<Id> scriptLaunchers;
};
}
