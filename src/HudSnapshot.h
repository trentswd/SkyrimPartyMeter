#pragma once

#include "Meter.h"
#include <memory>

namespace party {
struct HudSnapshot {
    std::optional<Encounter> current;
    std::shared_ptr<const Encounter> previous;
    Encounter waiting;
    unsigned activeSeats{};
    bool nativeHealthWrite{};
};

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
                .unknownLoss=m.unknownLoss,.unknownGain=m.unknownGain,.skills=m.skills,.resources=m.resources,
                .unknownWriters=m.unknownWriters,.contacts=m.contacts,.critical=m.critical,.blocked=m.blocked,.sneak=m.sneak,
                .melee=m.melee,.activeSeconds=m.activeSeconds,.peakSecond=m.peakSecond});
        }
        return summary;
    };
    HudSnapshot snapshot;
    snapshot.activeSeats = activeSeats;
    snapshot.nativeHealthWrite = nativeHealthWrite;
    if (meter.Current()) snapshot.current = summarize(*meter.Current());
    if (!meter.History().empty()) {
        const auto& last = meter.History().back();
        snapshot.previous = published && published->previous && published->previous->id == last.id
            ? published->previous : std::make_shared<const Encounter>(summarize(last));
    }
    if (!snapshot.current && !snapshot.previous) {
        for (const auto& [id, actor] : meter.Roster()) snapshot.waiting.members.emplace(id, Member{.actor = actor});
    }
    return snapshot;
}
}
