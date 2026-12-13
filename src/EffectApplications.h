#pragma once

#include "Meter.h"
#include "SourceEvidence.h"

namespace party {
// An application can explain one write per AV. Native casters, recurring ticks,
// conflicted writers and two simultaneous applications are never guesses.
class EffectApplications {
    struct Application {
        SourceHint hint;
        bool hostile;
    };
    struct Write {
        Time time;
        Id target, effect;
        unsigned av;
    };
    std::deque<Application> applications;
    std::deque<Write> writes;
    static unsigned Resource(const Json& row)
    {
        const auto& av = row.at("av").get_ref<const std::string&>();
        return av == "health" ? 0u : av == "magicka" ? 1u : 2u;
    }
public:
    void Push(const Json& row)
    {
        if (row.value("kind",std::string{}) == "effect_application") {
            applications.push_back({{row.at("t"),row.at("seq"),row.at("source"),row.at("target"),row.at("effect"),
                row.value("caster_ref",0u),row.value("carrier_form",0u)},row.value("hostile",false)});
        } else if (row.value("channel",std::string{}) == "effect" && row.contains("av") && row.value("effect",0u)) {
            writes.push_back({row.at("t"),row.at("target"),row.at("effect"),Resource(row)});
        }
    }

    void Resolve(Json& row) const
    {
        if (!row.erase("application_candidate")) return;
        const auto t = row.at("t").get<Time>();
        const auto target = row.at("target").get<Id>(), effect = row.at("effect").get<Id>();
        const Application* owner{};
        for (const auto& app : applications) {
            if (app.hint.target != target || app.hint.effect != effect || !Near(app.hint.time,t,100)) continue;
            if (owner || !app.hint.source) { row["application_match"] = "ambiguous"; return; }
            owner = &app;
        }
        if (!owner) return;
        const auto av = Resource(row);
        const auto count = std::ranges::count_if(writes,[&](const Write& w) {
            return w.target == target && w.effect == effect && w.av == av && Near(w.time,owner->hint.time,100);
        });
        if (count != 1) { row["application_match"] = "ambiguous"; return; }
        row["source"] = owner->hint.source;
        row["source_evidence"] = "unique_effect_application";
        row["source_hint_seq"] = owner->hint.sequence;
        row["relation"] = owner->hostile ? "hostile" : "known_actor";
        if (av && row.value("hostile_effect",false) && row.at("delta") < 0 && owner->hint.source != target)
            row["cause"] = "drain";
        if (owner->hint.carrier) {
            row["application_caster_ref"] = owner->hint.reference;
            row["application_carrier_form"] = owner->hint.carrier;
        }
    }
    void Forget(Id actor)
    {
        std::erase_if(applications, [actor](const Application& a) {
            return a.hint.source == actor || a.hint.target == actor;
        });
        std::erase_if(writes, [actor](const Write& w) { return w.target == actor; });
    }
    void Prune(Time oldest)
    {
        while (!writes.empty() && oldest > writes.front().time && oldest-writes.front().time > 200) writes.pop_front();
        while (!applications.empty() && oldest > applications.front().hint.time && oldest-applications.front().hint.time > 200)
            applications.pop_front();
    }
};
}
