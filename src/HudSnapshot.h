#pragma once

#include "Meter.h"
#include <memory>

namespace party {
struct HudSnapshot {
    std::shared_ptr<const Encounter> current;
    std::shared_ptr<const Encounter> previous;
    std::shared_ptr<const Encounter> waiting;
    unsigned activeSeats{};
    bool nativeHealthWrite{};
    Time lastHostile{};
    bool engaged{};
};

// Only reuse immutable, out-of-combat views. The published waiting list also
// gives the render thread a stable owner for its formatted ranking rows.
inline bool ReuseIdleHud(const Meter& meter, const HudSnapshot& old, unsigned seats, bool healthWrite)
{
    if (meter.Current() || old.current || seats != old.activeSeats || healthWrite != old.nativeHealthWrite)
        return false;
    if (!meter.History().empty())
        return old.previous && old.previous->id == meter.History().back().id;
    if (old.previous || !old.waiting || old.waiting->members.size() != meter.Roster().size()) return false;
    auto row = old.waiting->members.begin();
    for (const auto& [id, actor] : meter.Roster()) {
        if (row->first != id || row->second.actor != actor) return false;
        ++row;
    }
    return true;
}

inline HudSnapshot CaptureHudSnapshot(const Meter& meter, unsigned activeSeats, bool nativeHealthWrite,
    const HudSnapshot* published = nullptr)
{
    const auto summarize = [](const Encounter& fight) {
        Encounter summary{.id = fight.id, .start = fight.start, .end = fight.end,
            .lastEffectiveHeal = fight.lastEffectiveHeal, .reason = fight.reason, .enemies = fight.enemies};
        // The floating HUD needs skills, but not historical time bins, targets or death recaps.
        for (const auto& [id,m] : fight.members) {
            summary.members.emplace(id,Member{.actor=m.actor,.damage=m.damage,.taken=m.taken,.healing=m.healing,
                .received=m.received,.overkill=m.overkill,.overheal=m.overheal,.friendly=m.friendly,
                .selfDamage=m.selfDamage,.unknownLoss=m.unknownLoss,.unknownGain=m.unknownGain,.skills=m.skills,.resources=m.resources,
                .unknownWriters=m.unknownWriters,.verifiedWriters=m.verifiedWriters,.writerMethods=m.writerMethods,
                .contacts=m.contacts,.critical=m.critical,.blocked=m.blocked,.sneak=m.sneak,
                .melee=m.melee,.activeSeconds=m.activeSeconds,.peakSecond=m.peakSecond});
        }
        return summary;
    };
    HudSnapshot snapshot;
    snapshot.lastHostile = meter.LastHostile();
    snapshot.engaged = meter.HudEngaged();
    snapshot.activeSeats = activeSeats;
    snapshot.nativeHealthWrite = nativeHealthWrite;
    if (meter.Current()) snapshot.current = std::make_shared<const Encounter>(summarize(*meter.Current()));
    if (!meter.History().empty()) {
        const auto& last = meter.History().back();
        snapshot.previous = published && published->previous && published->previous->id == last.id
            ? published->previous : std::make_shared<const Encounter>(summarize(last));
    }
    if (!snapshot.current && !snapshot.previous) {
        auto waiting = std::make_shared<Encounter>();
        for (const auto& [id, actor] : meter.Roster()) waiting->members.emplace(id, Member{.actor = actor});
        snapshot.waiting = std::move(waiting);
    }
    return snapshot;
}
}
