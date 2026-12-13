// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once
#include "MeterTypes.h"
#include <cmath>
#include <map>
#include <optional>

namespace party {
// TEMP PM-GAP-01. Diagnostic only, no attribution or encounter state.
// Compare two successive observations, never infer damage from the difference.
class HealthGapProbe {
public:
    struct Write {
        Time time{};
        std::uint64_t seq{};
        double before{}, after{}, maximum{};
    };
    static constexpr unsigned limit = 24;
    void Reset() { last.clear(); encounter = 0; }
    void Forget(Id id) { last.erase(id); }
    bool Full() const { return samples >= limit; }
    std::optional<Write> Observe(unsigned fight, Id id, Write row)
    {
        if (fight != encounter) { Reset(); encounter = fight; }
        if (!id || !fight || Full()) return {};
        if (!std::isfinite(row.before) || !std::isfinite(row.after) ||
            !std::isfinite(row.maximum) || row.maximum<=0) {
            Forget(id);
            return {};
        }
        const auto previous = last.find(id);
        const Write prior = previous == last.end() ? Write{} : previous->second;
        if (row.after<=0) Forget(id);
        else if (previous != last.end() || last.size()<256) last[id] = row;
        if (!prior.seq || row.seq<=prior.seq || row.time<prior.time || row.time-prior.time>2000 ||
            std::abs(prior.maximum-row.maximum)>.05 || std::abs(row.before-prior.after)<=.05) return {};
        ++samples;
        return prior;
    }
private:
    unsigned encounter{}, samples{};
    std::map<Id,Write> last;
};
}
