#pragma once

#include "Localization.h"
#include "MeleeAttempt.h"
#include "Meter.h"
#include "SourceEvidence.h"

namespace party {
inline Json AttackLabel(std::string_view tag, bool power, bool bash, bool ranged)
{
    if (bash) return TextRef("combat.action.bash");
    if (ranged) return TextRef("combat.action.ranged");
    if (tag.starts_with("BFCO") || tag.starts_with("bfco")) return TextRef("combat.action.bfco", {tag});
    if (!power) return TextRef(IsNormalMeleeStart(tag) ? "combat.action.normal" : "combat.action.melee");
    if (IsStandingPowerStart(tag)) return TextRef("combat.action.power.standing");
    if (IsMeleeTag(tag, "attackpowerstartforward")) return TextRef("combat.action.power.forward");
    if (IsMeleeTag(tag, "attackpowerstartbackward") || IsMeleeTag(tag, "attackpowerstartback"))
        return TextRef("combat.action.power.backward");
    if (IsMeleeTag(tag, "attackpowerstartleft")) return TextRef("combat.action.power.left");
    if (IsMeleeTag(tag, "attackpowerstartright")) return TextRef("combat.action.power.right");
    return TextRef("combat.action.power.unknown");
}

class WeaponEvidence {
    static constexpr Time window = 100;
    struct Witness {
        Time time;
        std::uint64_t seq;
        Id source, target, weapon, attackSpell;
        bool native, ranged, power, bash, exact;
        std::string tag, name;
    };
    std::deque<Witness> hints, writes;
    SourceEvidence chains;

    static bool Same(const Witness& a, const Witness& b)
    {
        return a.source == b.source && a.target == b.target && Near(a.time, b.time, window);
    }

    const Witness* Match(const Witness& write) const
    {
        if (write.exact) return &write;
        const Witness* contact{}, *event{};
        for (const auto& hint : hints) {
            if (!Same(hint, write)) continue;
            auto& slot = hint.native ? contact : event;
            if (slot) return nullptr;
            slot = &hint;
        }
        if (contact && event && contact->weapon && event->weapon && contact->weapon != event->weapon) return nullptr;
        const auto* match = contact ? contact : event;
        if (!match) return nullptr;
        for (const auto& other : writes) {
            if (other.seq != write.seq && (Same(other, *match) || (event && Same(other, *event)))) return nullptr;
        }
        return match;
    }

public:
    static constexpr Time horizon = window * 3;
    void Push(const Json& row)
    {
        const auto kind = row.value("kind", std::string{});
        if (kind == "effect_application" && row.value("launcher_application",false)) {
            chains.Apply({row.at("t"),row.at("seq"),row.at("source"),row.at("target"),row.at("effect")});
            return;
        }
        const bool native = row.at("type") == "contact";
        if (native && !row.value("weapon_contact",true)) return;
        const bool write = row.value("weapon_candidate", false);
        if (!native && !write && kind != "weapon_hit") return;
        auto& stream = write ? writes : hints;
        stream.push_back({row.at("t"),row.at("seq"),row.at("source"),row.at("target"),row.value("form", 0u),
            row.value("attack_spell", 0u),native,row.value("ranged",false),row.value("power",false),
            row.value("bash",false),row.value("hit_binding",std::string{}) == "native_write",row.value("attack_event",std::string{}),row.value("weapon_name",std::string{})});
    }

    void Resolve(Json& row)
    {
        // TESHitEvent can survive a missing native contact. Keep this evidence
        // without fabricating a physical hit, critical roll or damage amount.
        if (row.at("type") == "hint" && row.value("kind", std::string{}) == "weapon_hit") {
            const auto event = std::ranges::find(hints, row.at("seq").get<std::uint64_t>(), &Witness::seq);
            if (event != hints.end() && !event->native && event->weapon &&
                std::ranges::none_of(hints, [&](const Witness& hit) {
                    return hit.native && Same(hit, *event) && (!hit.weapon || hit.weapon == event->weapon);
                })) row["missing_contact"] = true;
            return;
        }
        if (row.at("type") != "settlement") return;
        if (row.erase("weapon_candidate")) {
            const auto it = std::ranges::find(writes, row.at("seq").get<std::uint64_t>(), &Witness::seq);
            const auto* hit = it != writes.end() ? Match(*it) : nullptr;
            if (!hit) {
                row["hit_match"] = "missing_or_ambiguous";
                if (row.contains("attack_event")) row["observed_attack_event"] = std::move(row["attack_event"]);
                row.erase("attack_event");
                if (row.value("attack_spell",0u)) row["observed_attack_spell"] = row["attack_spell"];
                row.erase("attack_spell");
                return;
            }
            const auto tag = hit->tag.empty() ? it->tag : hit->tag;
            const auto action = AttackLabel(tag, hit->power, hit->bash, hit->ranged);
            const auto skill = hit->name.empty() ? action : TextRef("combat.skill.weapon", {action,hit->name});
            row["action_text"] = row["ability_text"] = action;
            row["action"] = row["ability"] = Locales().Resolve(action);
            row["skill_text"] = skill;
            row["skill"] = Locales().Resolve(skill);
            if (!hit->exact) row["hit_seq"] = hit->seq;
            row["hit_match"] = hit->exact ? "native_write" : hit->native ? "unique_native_contact" : "unique_hit_event";
            row["weapon"] = hit->weapon;
            row["attack_event"] = hit->ranged ? "" : tag;
            const auto spell = hit->attackSpell ? hit->attackSpell : it->attackSpell;
            row["attack_spell"] = hit->ranged ? 0u : spell;
            if (spell && !hit->ranged && !hit->bash && hit->power && IsStandingPowerStart(tag))
                chains.Attack({it->time,it->seq,it->source,it->target,spell});
        } else if (const auto spell = row.value("spell",0u)) {
            const auto t = row.at("t").get<Time>();
            const Witness* parent{};
            for (const auto& write : writes) {
                if (write.source != row.at("source") || write.target != row.at("target") || !Near(write.time,t,window)) continue;
                const auto* hit = Match(write);
                if (!hit || hit->ranged || (hit->attackSpell ? hit->attackSpell : write.attackSpell) != spell) continue;
                if (parent) { parent = nullptr; break; }
                parent = &write;
            }
            if (parent) row["trigger_seq"] = parent->seq;
            if (auto launcher = row.find("launcher_effect"); launcher != row.end()) {
                const auto* attack = chains.LauncherAttack(row.at("source"),row.at("parent_spell"),*launcher,t);
                row.erase(launcher);
                if (attack) {
                    row["related_attack_seq"] = attack->sequence;
                    row["related_attack_time"] = attack->time;
                    row["related_attack_target"] = attack->target;
                    row["related_action_text"] = TextRef("combat.action.power.standing");
                    row["chain_evidence"] = "unique_launcher_window";
                }
            }
        }
    }

    void Forget(Id actor)
    {
        const auto linked = [actor](const Witness& w) { return w.source == actor || w.target == actor; };
        std::erase_if(hints, linked);
        std::erase_if(writes, linked);
        chains.Forget(actor);
    }

    void Prune(Time oldest)
    {
        const auto prune = [&](auto& list) {
            while (!list.empty() && oldest > list.front().time && oldest-list.front().time > horizon) list.pop_front();
        };
        prune(writes);
        prune(hints);
        chains.Prune(oldest);
    }
};
}
