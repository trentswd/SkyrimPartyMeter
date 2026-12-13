// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include "ResourceWriteSource.h"
#include <nlohmann/json.hpp>

namespace party {
// This layer consumes evidence from the capture adapter, never raw addresses from a language pack.
inline bool WriterSiteMatches(std::string_view site, std::string_view module)
{
    if (!site.starts_with(module)) return false;
    site.remove_prefix(module.size());
    if (!site.starts_with("+0x")) return false;
    site.remove_prefix(3);
    const auto valid = [](std::string_view hex) {
        return !hex.empty() && hex.size() <= 8 && hex.find_first_not_of("0123456789abcdefABCDEF") == hex.npos;
    };
    const auto split = site.find("<-0x");
    return valid(site.substr(0, split)) && (split == site.npos || valid(site.substr(split + 4)));
}

// Player or NPC resource costs have no hit, spell instance or independent restoration witness.
inline bool BareHealthChange(const nlohmann::json& row)
{
    return row.value("channel", std::string{}) == "actor_value" &&
        row.value("measurement", std::string{}) == "actor_value_delta" &&
        !row.value("source", 0u) && !row.value("engine_source", 0u) && !row.value("effect", 0u) &&
        !row.value("spell", 0u) && !row.value("hit_seq", 0u) && !row.value("health_write_source", 0u) &&
        !row.value("restoration_write_source", 0u) && !row.value("weapon", 0u) &&
        !row.value("instance", 0u) && !row.contains("hit_binding") && !row.value("native_source_conflict", false);
}

// Called after script matching. The module is a writer, not necessarily the original caster.
// A method key is display metadata only. It can never establish a payment by itself.
inline void ResolveWriter(nlohmann::json& row, bool bareDebit)
{
    const auto module = row.find("resource_write_module");
    const auto candidate = row.find("resource_method");
    const bool pending = candidate != row.end();
    const bool health = row.at("av") == "health";
    const bool unknown = row.value("cause", std::string{"unknown"}) == "unknown";
    const bool classified = !pending && !unknown && row.value("source_evidence", std::string{}) == "verified_module_write";
    const bool validModule = module != row.end() && module->is_string() &&
        ValidModuleFilename(module->get_ref<const std::string&>());
    const bool debit = health && row.at("delta").get<double>() < 0;
    const bool eligible = validModule && (!debit || bareDebit || (classified && row.value("health_change_only", false)));
    bool verified = false;
    if (eligible && (classified || (pending && unknown && health && candidate->is_string()))) {
        const auto& cause = pending ? *candidate : row.at("cause");
        const auto origin = ExternalOrigin(row.at("av").get_ref<const std::string&>(), cause.get_ref<const std::string&>());
        const auto site = row.find("resource_write_site");
        const bool bare = !health || bareDebit || BareHealthChange(row);
        verified = bare && !row.value("native_source_conflict", false) && site != row.end() && site->is_string() &&
            WriterSiteMatches(site->get_ref<const std::string&>(), module->get_ref<const std::string&>()) &&
            ResourceDirectionMatches(origin, row.value("requested", 0.F)) &&
            ResourceDirectionMatches(origin, row.at("delta").get<float>());
        if (verified && pending) {
            row["cause"] = ResourceMeaning(origin).id;
            row["source_evidence"] = "verified_module_write";
        }
    }
    if (pending) row.erase("resource_method");
    if (!verified) {
        if (!eligible || (!unknown && !classified)) row.erase("resource_write_module");
        row.erase("resource_write_site");
        row.erase("resource_method_key");
        if (classified) {
            row["cause"] = "unknown";
            row["source_evidence"] = "unknown";
        }
    } else if (const auto key = row.find("resource_method_key"); key != row.end() &&
        (!key->is_string() || !ValidResourceKey(key->get_ref<const std::string&>(), "resource.method."))) {
        row.erase(key);
    }
}
}
