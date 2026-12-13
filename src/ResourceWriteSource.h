// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace party {
inline constexpr std::size_t maxModuleBytes = 1020;
inline bool ValidModuleFilename(std::string_view name)
{
    if (name.size() <= 4 || name.size() > maxModuleBytes || name.find_first_of("/\\:") != std::string_view::npos ||
        std::ranges::any_of(name, [](unsigned char c) { return c < 32; })) return false;
    const auto ext = name.substr(name.size() - 4);
    return ext[0] == '.' && (ext[1] == 'd' || ext[1] == 'D') && (ext[2] == 'l' || ext[2] == 'L') &&
        (ext[3] == 'l' || ext[3] == 'L');
}

inline bool ValidResourceKey(std::string_view key, std::string_view prefix)
{
    if (!key.starts_with(prefix) || key.size() <= prefix.size() || key.size() > 96) return false;
    key.remove_prefix(prefix.size());
    return key.front() != '.' && key.back() != '.' && key.find("..") == std::string_view::npos &&
        key.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") == std::string_view::npos;
}

inline bool IsResourceLabel(std::string_view key)
{
    return ValidResourceKey(key, "resource.module.") || ValidResourceKey(key, "resource.method.");
}

inline bool ValidResourceLabel(std::string_view text)
{
    return !text.empty() && text.size() <= 128 && text.find_first_not_of(' ') != std::string_view::npos &&
        text.find("##") == std::string_view::npos && text.find_first_of("{}") == std::string_view::npos &&
        std::ranges::none_of(text, [](unsigned char c) { return c < 32; });
}

enum class ResourceOrigin { unknown, regeneration, spellCost, spellRefund, spellAbsorption, sprintCost, attackCost, dodgeCost, blockCost, hitRecovery, struckRecovery, healthCost, healthRefund };

struct ResourceCause {
    const char* id;
    const char* evidence;
    bool gain;
};

inline constexpr std::array resourceCauses{
    ResourceCause{"unknown", "unknown", false},
    ResourceCause{"regen", "native_regeneration", true},
    ResourceCause{"spell_cost", "native_cast_payment", false},
    ResourceCause{"spell_refund", "native_cast_refund", true},
    ResourceCause{"spell_absorption", "native_spell_absorption", true},
    ResourceCause{"sprint_cost", "native_sprint_payment", false},
    ResourceCause{"attack_cost", "native_attack_payment", false},
    ResourceCause{"dodge_cost", "native_dodge_payment", false},
    ResourceCause{"block_cost", "native_block_payment", false},
    ResourceCause{"hit_recovery", "verified_module_write", true},
    ResourceCause{"struck_recovery", "verified_module_write", true},
    ResourceCause{"health_cost", "verified_module_write", false},
    ResourceCause{"health_refund", "verified_module_write", true}
};

inline constexpr const ResourceCause& ResourceMeaning(ResourceOrigin origin)
{
    return resourceCauses[static_cast<unsigned>(origin)];
}

inline constexpr bool ResourceDirectionMatches(ResourceOrigin origin, float change)
{
    return origin != ResourceOrigin::unknown && (ResourceMeaning(origin).gain ? change > 0 : change < 0);
}

inline constexpr ResourceOrigin ExternalOrigin(std::string_view av, std::string_view cause)
{
    if (av == "health") {
        if (cause == "health_cost") return ResourceOrigin::healthCost;
        if (cause == "health_refund") return ResourceOrigin::healthRefund;
        if (cause == "spell_cost") return ResourceOrigin::spellCost;
    } else if (av == "magicka") {
        if (cause == "spell_cost") return ResourceOrigin::spellCost;
        if (cause == "spell_refund") return ResourceOrigin::spellRefund;
        if (cause == "spell_absorption") return ResourceOrigin::spellAbsorption;
    } else if (av == "stamina") {
        if (cause == "sprint_cost") return ResourceOrigin::sprintCost;
        if (cause == "attack_cost") return ResourceOrigin::attackCost;
        if (cause == "dodge_cost") return ResourceOrigin::dodgeCost;
        if (cause == "block_cost") return ResourceOrigin::blockCost;
        if (cause == "hit_recovery") return ResourceOrigin::hitRecovery;
        if (cause == "struck_recovery") return ResourceOrigin::struckRecovery;
    }
    return ResourceOrigin::unknown;
}

inline bool IsEstablishedResourceCause(std::string_view cause)
{
    for (unsigned index = 1; index < resourceCauses.size(); ++index) {
        if (cause == resourceCauses[index].id) return true;
    }
    return false;
}

inline constexpr std::uintptr_t resourceCallBefore = 24;
inline constexpr std::size_t resourceCallWindow = 32;

// The sprint cost's sign calculation occupies seven bytes before the actual
// Stamina dispatch. A conventional rel32 helper can replace just those bytes.
inline bool SprintHelperCall(std::span<const std::uint8_t> live, std::span<const std::uint8_t> native)
{
    constexpr std::size_t prefix = 7;
    return live.size() > prefix && live.size() == native.size() &&
        live[0] == 0xE8 && live[5] == 0x90 && live[6] == 0x90 &&
        std::ranges::equal(live.subspan(prefix), native.subspan(prefix));
}
}
