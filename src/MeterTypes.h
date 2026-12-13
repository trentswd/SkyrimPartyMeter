// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include <cstdint>

namespace party {
// A menu can be open without pausing, or the world can freeze with no menu.
// Treat simultaneous reasons as a union, including nested timer pauses.
struct CombatPause {
    bool ui{}, loading{}, frozen{};
    unsigned timerCount{};
    constexpr bool Active() const { return ui || loading || frozen || timerCount != 0; }
};

using Id = std::uint32_t;
using Time = std::uint64_t;
}
