#pragma once

#include "MeterTypes.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <utility>

namespace party {
struct SourceHint {
    Time time{};
    std::uint64_t sequence{};
    Id source{}, target{}, effect{};
    Id reference{}, carrier{};
};

// Multiple engine fields may describe the same source. A disagreement stays
// visible and cannot be resolved by an application event from a time window.
struct NativeActorEvidence {
    Id actor{};
    bool conflict{};
    Id other{};

    void Observe(Id source)
    {
        if (!source) return;
        if (!actor) actor = source;
        else if (actor != source) { conflict = true; other = source; }
    }
};

struct RestorationWitness {
    NativeActorEvidence source;
    float amount{};

    void Observe(Id actor, float delta)
    {
        if (!actor || !std::isfinite(delta) || delta <= 0) return;
        source.Observe(actor);
        amount += delta;
    }

    void Merge(const RestorationWitness& other)
    {
        Observe(other.source.actor, other.amount);
        source.Observe(other.source.other);
        source.conflict |= other.source.conflict;
    }

    bool Matches(Id actor, float delta) const
    {
        return actor && source.actor == actor && !source.conflict && delta > 0 &&
            std::abs(amount - delta) <= 0.0001F;
    }

    bool Disagrees(Id actor) const
    {
        return source.conflict || (actor && source.actor && source.actor != actor);
    }
};

struct SourceAttribution {
    Id actor{};
    const char* evidence{"unknown"};
    bool conflict{};
};

inline SourceAttribution AttributeSource(Id caster, NativeActorEvidence write, const SourceHint* application, bool complete = true)
{
    const bool conflict = write.conflict || (caster && write.actor && write.actor != caster);
    if (conflict) return {0, "native_source_conflict", true};
    if (caster) return {caster, "engine", false};
    if (write.actor) return complete ? SourceAttribution{write.actor, "native_health_source", false} : SourceAttribution{};
    if (application && application->source) return {application->source, "unique_effect_application", false};
    return {};
}

inline bool Near(Time first, Time second, Time window)
{
    return std::max(first, second) - std::min(first, second) <= window;
}

inline SourceAttribution AttributeInstance(SourceAttribution native, Id writer, Id owner)
{
    if (!owner || native.conflict) return native;
    if ((native.actor && native.actor != owner) || (writer && writer != owner)) return {0, "native_source_conflict", true};
    return native.actor ? native : SourceAttribution{owner, "active_effect_instance", false};
}

enum class EffectValueEvidence { runtimeNumeric, configuredNumeric, magnitudeDisabled, magnitudeMissing, otherActorValue };

inline EffectValueEvidence AssessEffectValue(bool declaresValue, bool runtimeValueMatches, bool magnitudeDisabled,
    float configured, float active)
{
    // A ValueModifier can receive an effective actor value and magnitude
    // from the engine even when both look absent in the authored spell.
    if (runtimeValueMatches && std::isfinite(active) && active != 0) return EffectValueEvidence::runtimeNumeric;
    if (magnitudeDisabled) return EffectValueEvidence::magnitudeDisabled;
    if (!std::isfinite(configured) || !std::isfinite(active) || (configured == 0 && active == 0))
        return EffectValueEvidence::magnitudeMissing;
    return declaresValue ? EffectValueEvidence::configuredNumeric : EffectValueEvidence::otherActorValue;
}

inline bool SupportsNumericEffect(EffectValueEvidence evidence)
{
    return evidence == EffectValueEvidence::runtimeNumeric || evidence == EffectValueEvidence::configuredNumeric;
}

inline bool HasRestorativeEvidence(EffectValueEvidence definition, const RestorationWitness& write, Id actor, float delta)
{
    return !(delta > 0 && write.Disagrees(actor)) &&
        (SupportsNumericEffect(definition) || write.Matches(actor, delta));
}

inline bool RestoringEffect(bool corroborated, bool hostile, bool absorb, Id nativeCaster, Id attributedCaster, Id target,
    float requested, float delta)
{
    if (!corroborated || !(requested >= 0 && delta >= 0) || (!requested && !delta)) return false;
    if (absorb) return nativeCaster && nativeCaster == target && attributedCaster == target;
    return !hostile;
}

inline float NativeClippedLoss(float before, float after, float applied)
{
    if (!(before > 0 && std::abs(after) <= 0.0001F)) return 0;
    return std::max(0.0F, after - before - applied);
}

inline float PositiveHealthChange(float before, float after)
{
    return std::max(0.0F, after) - std::max(0.0F, before);
}

inline float EffectiveHealthDelta(float measured, float bounded)
{
    return std::clamp(bounded, std::min(0.0F, measured), std::max(0.0F, measured));
}

inline float AccountNestedChange(float actual, float alreadyCounted, bool fold, float* parent)
{
    if (parent && std::isfinite(actual)) *parent += fold ? alreadyCounted : actual;
    return actual - alreadyCounted;
}

class SourceEvidence {
public:
    void Clear()
    {
        applications.clear();
        attacks.clear();
        instances.clear();
        slots.clear();
    }

    // Some active effects have no engine ID. Compare object identity only on
    // the drain thread. Never dereference it or persist an address in a report.
    std::uint64_t EffectGeneration(std::uintptr_t slot, float age, std::uint64_t sequence)
    {
        if (slots.size() >= 8192 && !slots.contains(slot)) slots.clear();
        auto& [previous, first] = slots[slot];
        if (!first || age < previous) first = sequence;
        previous = age;
        return first;
    }

    void Forget(Id actor)
    {
        const auto linked = [actor](const SourceHint& h) { return h.source == actor || h.target == actor; };
        std::erase_if(applications, linked);
        std::erase_if(attacks, linked);
        std::erase_if(instances, [&](const auto& item) { return linked(item.second.first); });
    }

    void InstanceEvent(Id target, std::uint16_t id, bool applied, SourceHint owner)
    {
        if (!target || !id) return;
        const auto key = std::pair{target, id};
        if (applied) {
            auto [it, first] = instances.try_emplace(key, owner, 1u);
            if (!first) {
                ++it->second.second;
                it->second.first.source = 0;
                // An overlapping ID cannot establish continuity across an
                // elapsedSeconds reset, even if both effects share a caster.
                it->second.first.sequence = 0;
            }
        } else if (auto it = instances.find(key); it != instances.end() && !--it->second.second) {
            instances.erase(it);
        }
    }

    const SourceHint* Instance(Id target, std::uint16_t id) const
    {
        const auto it = instances.find({target, id});
        return it == instances.end() ? nullptr : &it->second.first;
    }

    void Prune(Time now)
    {
        while (!applications.empty() && now > applications.front().time && now - applications.front().time > 6500) applications.pop_front();
        while (!attacks.empty() && now > attacks.front().time && now - attacks.front().time > 6500) attacks.pop_front();
    }

    void Apply(SourceHint hint)
    {
        applications.push_back(hint);
        if (applications.size() > 2048) applications.pop_front();
    }

    void Attack(SourceHint hint)
    {
        attacks.push_back(hint);
        if (attacks.size() > 256) attacks.pop_front();
    }

    const SourceHint* Application(Id target, Id effect, Time time, Time window) const
    {
        if (!effect) return nullptr;
        const SourceHint* found{};
        for (const auto& hint : applications) {
            if (hint.target != target || hint.effect != effect || !Near(hint.time, time, window)) continue;
            if (found || !hint.source) return nullptr;
            found = &hint;
        }
        return found;
    }

    const SourceHint* LauncherAttack(Id caster, Id rootSpell, Id launcherEffect, Time impact) const
    {
        if (!caster || !rootSpell || !launcherEffect) return nullptr;
        const SourceHint* launcher{};
        for (const auto& hint : applications) {
            if (hint.effect != launcherEffect || hint.source != caster || hint.target != caster ||
                impact < hint.time || impact - hint.time > 6000) continue;
            if (launcher) return nullptr;
            launcher = &hint;
        }
        if (!launcher) return nullptr;
        const SourceHint* found{};
        for (const auto& hit : attacks) {
            if (hit.source != caster || hit.effect != rootSpell || hit.time > impact ||
                !Near(hit.time, launcher->time, 150)) continue;
            if (found) return nullptr;
            found = &hit;
        }
        return found;
    }

private:
    std::map<std::uintptr_t, std::pair<float, std::uint64_t>> slots;
    std::map<std::pair<Id, std::uint16_t>, std::pair<SourceHint, unsigned>> instances;
    std::deque<SourceHint> applications, attacks;
};
}
