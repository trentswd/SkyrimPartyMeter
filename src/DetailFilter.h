#pragma once

#include "Meter.h"

#include <cmath>
#include <string_view>

namespace party {
struct EventIndex {
    struct Layer {
        double amount{};
        Time first{}, last{};
        std::size_t lastRow{};
    };
    std::map<std::uint64_t, Layer> layers;
    std::optional<Time> cutoff;
    std::size_t size{};
    std::array<std::uint64_t, 2> edges{};
    std::vector<std::size_t> rows;
    double total{};
};

template<class Match>
void RefreshEventIndex(EventIndex& index, const Encounter& fight, Match match, bool healing = false, bool groupLayers = false)
{
    if (fight.events.empty()) {
        index = {};
        return;
    }
    // An empty combat poll can close recovery without changing the event list.
    const auto cutoff = healing && fight.recoveryClosed ? std::optional<Time>{fight.end} : std::nullopt;
    if (index.cutoff != cutoff) {
        index.size = 0;
        index.cutoff = cutoff;
    }
    const std::array edges{fight.events.front().value("seq", std::uint64_t{}),
        fight.events.back().value("seq", std::uint64_t{})};
    if (index.size == fight.events.size() && index.edges == edges) return;
    const bool appended = index.size && index.size < fight.events.size() && index.edges[0] == edges[0] &&
        fight.events[index.size - 1].value("seq", std::uint64_t{}) == index.edges[1];
    const auto start = appended ? index.size : 0;
    if (!appended) {
        index.rows.clear();
        index.layers.clear();
        index.total = 0;
    }
    index.size = fight.events.size();
    index.edges = edges;
    for (auto i = start; i < fight.events.size(); ++i) {
        const auto& record = fight.events[i];
        if (cutoff && record.value("t", Time{}) > *cutoff) continue;
        if (!match(record)) continue;
        const auto amount = std::abs(record.value("delta", 0.0));
        if (const auto id = groupLayers ? record.value("effect_run", std::uint64_t{}) : 0) {
            // Completed histories show the whole application on its first page only.
            // Raw inspection remains local to the selected checkpoint window.
            if (auto full = fight.layers.find(id); full != fight.layers.end() && !fight.reason.empty()) {
                if (id != record.value("seq", std::uint64_t{})) continue;
                index.layers.emplace(id, EventIndex::Layer{full->second.amount, 0, full->second.span, i});
                index.total += full->second.amount;
                index.rows.push_back(i);
                continue;
            }
            index.total += amount;
            const auto elapsed = record.value("effect_span_ms", Time{});
            auto [it, added] = index.layers.try_emplace(id, EventIndex::Layer{0, elapsed, elapsed, i});
            auto& layer = it->second;
            layer.amount += amount;
            layer.last = elapsed;
            layer.lastRow = i;
            if (!added) continue;
        } else index.total += amount;
        index.rows.push_back(i);
    }
}

// The archived row carries both actual actors and the party members credited in the summary.
inline Id SettlementSource(const Json& row)
{
    return row.value("native_source_conflict", false) ? 0u : row.value("source", 0u);
}

inline bool MatchesDetail(const Json& row, Id member, unsigned mode, std::optional<Id> actor,
    std::string_view skill, std::string_view legacyName)
{
    const bool incoming = mode == 1 || mode == 3;
    if (row.value("type", std::string{}) != "settlement" || row.value("av", std::string{}) != "health" ||
        row.value(incoming ? "credit_target" : "credit_source", 0u) != member) return false;
    const auto delta = row.value("delta", 0.0);
    if (mode < 2 && row.value("health_change_only", false)) return false;
    if (mode == 0 && row.value("self_damage", false)) return false;
    if (mode < 2 ? delta >= 0 : delta < 0 || row.value("cause", std::string{}) != "heal") return false;
    if (actor && *actor != (incoming ? SettlementSource(row) : row.value("target", 0u))) return false;
    if (skill.empty()) return true;
    const auto key = row.value("skill_key", std::string{});
    return key.empty() ? !legacyName.empty() && row.value("skill", std::string{}) == legacyName : key == skill;
}
}
