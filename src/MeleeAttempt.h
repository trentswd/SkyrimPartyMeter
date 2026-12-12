// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace party {
enum class MeleeMarker { none, onset, preHit, impact, stop, graphSwing, skseSwing };
enum class MeleeHand { unknown, left, right };

struct MeleeSignal {
    MeleeMarker marker{};
    MeleeHand hand{};
};

constexpr bool IsMeleeTag(std::string_view tag, std::string_view lower)
{
    if (tag.size() != lower.size()) return false;
    for (std::size_t i = 0; i < tag.size(); ++i) {
        const char c = tag[i];
        if ((c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != lower[i]) return false;
    }
    return true;
}

// Hand suffixes describe the attacking hand, not a directional power attack.
// Keep the original event in the record, and match only complete known names.
constexpr bool IsNormalMeleeStart(std::string_view tag)
{
    return IsMeleeTag(tag, "attackstart") || IsMeleeTag(tag, "attackstartleft") ||
        IsMeleeTag(tag, "attackstartlefthand") || IsMeleeTag(tag, "attackstartrighthand") ||
        IsMeleeTag(tag, "attackstarth2hleft") || IsMeleeTag(tag, "attackstarth2hright");
}

constexpr bool IsStandingPowerStart(std::string_view tag)
{
    return IsMeleeTag(tag, "attackpowerstartinplace") ||
        IsMeleeTag(tag, "attackpowerstartinplacelefthand") || IsMeleeTag(tag, "attackpowerstartinplacerighthand");
}

constexpr MeleeSignal MeleeGraphSignal(std::string_view tag)
{
    if (IsMeleeTag(tag, "attackstarth2hleft") || IsMeleeTag(tag, "attackstartlefthand"))
        return {MeleeMarker::onset, MeleeHand::left};
    if (IsMeleeTag(tag, "attackstarth2hright") || IsMeleeTag(tag, "attackstartrighthand"))
        return {MeleeMarker::onset, MeleeHand::right};
    if (IsMeleeTag(tag, "attackstart") || IsMeleeTag(tag, "attackpowerstart") ||
        IsMeleeTag(tag, "attackpowerstartinplace") || IsMeleeTag(tag, "attackpowerstartforward") ||
        IsMeleeTag(tag, "attackpowerstartback") || IsMeleeTag(tag, "attackpowerstartleft") ||
        IsMeleeTag(tag, "attackpowerstartright")) return {MeleeMarker::onset};
    if (IsMeleeTag(tag, "prehitframe")) return {MeleeMarker::preHit};
    if (IsMeleeTag(tag, "hitframe")) return {MeleeMarker::impact};
    if (IsMeleeTag(tag, "attackstop")) return {MeleeMarker::stop};
    if (IsMeleeTag(tag, "weaponswing")) return {MeleeMarker::graphSwing, MeleeHand::right};
    if (IsMeleeTag(tag, "weaponleftswing")) return {MeleeMarker::graphSwing, MeleeHand::left};
    return {};
}

constexpr bool MeleeRelease(MeleeSignal signal)
{
    return signal.marker == MeleeMarker::graphSwing || signal.marker == MeleeMarker::skseSwing;
}

constexpr std::string_view MeleeHandName(MeleeHand hand)
{
    return hand == MeleeHand::left ? "left" : hand == MeleeHand::right ? "right" : "unknown";
}

class MeleeAttempts {
public:
    bool Keep(MeleeSignal signal, std::uint64_t time, std::uint64_t seq = 0)
    {
        related = 0;
        if (signal.marker == MeleeMarker::preHit) {
            if (Compatible(earlyHand, signal.hand) && Near(early, time, impactOnly ? twinSource : simultaneous)) return false;
            early = time;
            earlyHand = signal.hand;
            impactOnly = impactSeen = false;
            paired = !pairedRelease && Compatible(releaseHand, signal.hand) && Near(release, time, twinSource);
            if (paired) pairedRelease = true;
            earlySeq = paired ? 0 : seq;
            return !paired;
        }
        auto& sameHand = releases[static_cast<std::size_t>(signal.hand)];
        const bool sameRelease = Near(sameHand.at, time, simultaneous) ||
            (Near(sameHand.at, time, twinSource) && sameHand.marker != signal.marker);
        if (sameRelease) return false;
        sameHand = {time, signal.marker};
        release = time;
        releaseHand = signal.hand;
        pairedRelease = !paired && Compatible(earlyHand, signal.hand) &&
            Near(early, time, impactOnly ? twinSource : preHitWindow);
        if (pairedRelease) {
            paired = true;
            related = earlySeq;
        }
        return !pairedRelease;
    }

    bool KeepImpact(MeleeHand hand, std::uint64_t time, std::uint64_t seq)
    {
        if (Compatible(releaseHand, hand) && Near(release, time, twinSource)) return false;
        early = time;
        earlySeq = seq;
        earlyHand = hand;
        paired = false;
        impactOnly = impactSeen = true;
        return true;
    }

    std::uint64_t Related() const { return related; }
    void ResetPhase()
    {
        early.reset();
        release.reset();
        earlySeq = related = 0;
        paired = pairedRelease = impactOnly = impactSeen = false;
    }
    std::uint64_t Impact(std::uint64_t at)
    {
        if (paired || impactSeen || !Near(early, at, preHitWindow)) return 0;
        impactSeen = true;
        return earlySeq;
    }

private:
    static bool Compatible(MeleeHand a, MeleeHand b)
    {
        return a == b || a == MeleeHand::unknown || b == MeleeHand::unknown;
    }

    static bool Near(std::optional<std::uint64_t> then, std::uint64_t now, std::uint64_t window)
    {
        return then && now >= *then && now - *then <= window;
    }

    static constexpr std::uint64_t simultaneous = 8, twinSource = 35, preHitWindow = 350;
    struct ReleaseStamp {
        std::optional<std::uint64_t> at;
        MeleeMarker marker{};
    };
    std::optional<std::uint64_t> early, release;
    std::array<ReleaseStamp, 3> releases;
    std::uint64_t earlySeq{}, related{};
    MeleeHand earlyHand{}, releaseHand{};
    bool paired{}, pairedRelease{}, impactOnly{}, impactSeen{};
};
}
