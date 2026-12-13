#pragma once

#include <algorithm>
#include <array>

namespace party {
// Inputs are in HUD units and include the cell padding. The last column
// optionally contains a skill label followed by a right-aligned number.
constexpr std::array<float, 6> RankEdges(float width, std::array<float, 5> need,
    unsigned count, unsigned peak, float peakRoom)
{
    float available = width;
    for (unsigned i = 1; i < count; ++i) available -= need[i];
    // On exceptionally narrow layouts or very long localized units, omit a
    // secondary column as a whole instead of showing partial numbers.
    if (available < 56 && count == 5) {
        available += need[4];
        need[4] = 0;
        peak = 0;
    }
    if (available < 56 && count >= 4) {
        available += need[3];
        need[3] = 0;
        peak = 0;
    }
    const float skill = peak ? std::max(0.F, peakRoom - need[peak]) : 0.F;
    const float extra = std::max(0.F, available - need[0] - skill);
    const float pad = std::min(12.F, extra / count);
    if (peak) {
        const float flexible = available - pad * (count - 1);
        // Give each label its natural width if possible. If both need more
        // room, split the available space, transferring any unused portion.
        const float share = flexible * .56F;
        const float memberRoom = std::min(need[0], flexible);
        const float member = std::max(flexible - skill, std::min(share, memberRoom));
        need[peak] += flexible - member;
    }
    std::array<float, 6> edges{};
    edges[count] = width;
    for (unsigned i = count - 1; i > 0; --i)
        edges[i] = edges[i + 1] - need[i] - (need[i] ? pad : 0.F);
    return edges;
}
} // namespace party
