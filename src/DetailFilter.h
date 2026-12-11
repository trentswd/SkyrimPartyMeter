#pragma once

#include "Meter.h"

#include <string_view>

namespace party {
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
    if (mode < 2 ? delta >= 0 : delta < 0 || row.value("cause", std::string{}) != "heal") return false;
    if (actor && *actor != (incoming ? SettlementSource(row) : row.value("target", 0u))) return false;
    if (skill.empty()) return true;
    const auto key = row.value("skill_key", std::string{});
    return key.empty() ? !legacyName.empty() && row.value("skill", std::string{}) == legacyName : key == skill;
}
}
