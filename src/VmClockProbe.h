// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once
#include "MeterTypes.h"
#include <bit>
#include <cmath>
#include <optional>

namespace party {
// TEMP PM-CLOCK-01. Compare counters without feeding them back into the meter.
// No engine references, no estimates across resets, no per-frame accumulator.
class VmClockProbe {
public:
    struct Sample {
        Time wall{}, meter{};
        unsigned fight{}, flags{};
        std::uint32_t base{}, game{}, menu{}, run{};
        float multiplier{1.F};
        std::uint32_t smooth{}, smoothingSamples{}, pauseCount{};
    };
    struct Row {
        Sample value{};
        const char* reason{};
        Time wall{}, meter{}, poll{};
        std::uint32_t base{}, game{}, menu{}, run{};
        std::int32_t smooth{};
    };
    static constexpr unsigned regularLimit=240, edgeLimit=128;
    bool Full() const { return regular>=regularLimit && edges>=edgeLimit; }
    void Reset() { ready=false; }
    std::optional<Row> Observe(Sample s)
    {
        if (Full()) return {};
        const auto dt = [](std::uint32_t newer, std::uint32_t older) {
            return static_cast<std::uint32_t>(newer-older);
        };
        const auto poll = ready && s.wall>=prev.wall ? s.wall-prev.wall : 0;
        const bool reset = ready && (s.wall<prev.wall || s.meter<prev.meter ||
            dt(s.base,prev.base)>poll+2000 || dt(s.game,prev.game)>poll+2000 ||
            dt(s.menu,prev.menu)>poll+2000 || dt(s.run,prev.run)>poll+2000);
        const bool baseline = !ready || reset;
        const auto reason = !ready ? "start" : reset ? "reset" : poll>=750 ? "gap" :
            s.flags!=prev.flags ? "state" : s.fight!=prev.fight ? "fight" :
            std::abs(s.multiplier-last.multiplier)>.05F && s.wall-last.wall>=500 ? "speed" : nullptr;
        prev=s;
        ready=true;
        if (baseline) last=s;
        const bool edge = reason && edges<edgeLimit;
        if (!edge && (regular>=regularLimit || s.wall-last.wall < (s.fight ? 5000u : 30000u))) return {};
        if (edge) ++edges; else ++regular;
        Row row{s,edge?reason:"sample",s.wall-last.wall,s.meter-last.meter,poll,
            dt(s.base,last.base),dt(s.game,last.game),dt(s.menu,last.menu),dt(s.run,last.run),
            std::bit_cast<std::int32_t>(dt(s.smooth,last.smooth))};
        last=s;
        return row;
    }
private:
    bool ready{};
    unsigned regular{}, edges{};
    Sample prev{}, last{};
};
}
