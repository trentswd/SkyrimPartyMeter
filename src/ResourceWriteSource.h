// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace party {
enum class ResourceOrigin { unknown, regeneration, spellCost, spellRefund, spellAbsorption, sprintCost, attackCost, dodgeCost, blockCost, hitRecovery, struckRecovery };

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
    ResourceCause{"struck_recovery", "verified_module_write", true}
};

inline constexpr const ResourceCause& ResourceMeaning(ResourceOrigin origin)
{
    return resourceCauses[static_cast<unsigned>(origin)];
}

inline constexpr bool ResourceDirectionMatches(ResourceOrigin origin, float change)
{
    return origin != ResourceOrigin::unknown && (ResourceMeaning(origin).gain ? change > 0 : change < 0);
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
