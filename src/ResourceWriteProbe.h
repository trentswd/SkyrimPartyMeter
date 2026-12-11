// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>

namespace party {
class ResourceWriteProbe {
public:
    struct Site {
        std::uintptr_t caller{};
        std::uint32_t target{}, effect{};
        unsigned route{};
        auto operator<=>(const Site&) const = default;
    };

    struct Sample {
        unsigned count{};
        double total{};
        bool last{};
    };

    struct Totals {
        unsigned count{};
        double gain{}, loss{};
        std::uint64_t first{}, last{};

        void Add(float delta, std::uint64_t time)
        {
            if (!count++) first = time;
            last = time;
            if (delta > 0) gain += delta;
            else loss -= delta;
        }
    };

    struct Window {
        Totals total, otherSites;
        std::array<std::pair<Site, Totals>, 4> top{};
    };

    static constexpr std::array sampleLimits{64u, 96u, 96u}; // Health, Magicka, Stamina
    static constexpr unsigned sampleLimit = sampleLimits[0] + sampleLimits[1] + sampleLimits[2];
    static constexpr std::size_t siteLimit = 32;

    std::optional<Sample> Observe(Site site, unsigned value, float requested, float delta, std::uint64_t time)
    {
        auto& resource = resources[value];
        resource.total.Add(delta, time);
        auto found = resource.sites.find(site);
        if (found == resource.sites.end()) {
            if (resource.sites.size() == siteLimit) {
                resource.otherSites.Add(delta, time);
                return std::nullopt;
            }
            found = resource.sites.try_emplace(site).first;
        }
        auto& entry = found->second;
        entry.window.Add(delta, time);
        if (resource.written == sampleLimits[value]) return std::nullopt;

        const auto magnitude = std::isfinite(requested) && requested != 0 ? std::abs(requested) : std::abs(delta);
        const unsigned band = magnitude < 1 ? 0 : magnitude < 16 ? 1 : magnitude < 64 ? 2 : 3;
        auto& group = entry.samples[band + (delta > 0 ? 4u : 0u)];
        group.total += delta;
        if (++group.count > 3 && !std::has_single_bit(group.count)) return std::nullopt;
        return Sample{group.count, group.total, ++resource.written == sampleLimits[value]};
    }

    Window TakeWindow(unsigned value)
    {
        auto& resource = resources[value];
        Window window{std::exchange(resource.total, {}), std::exchange(resource.otherSites, {})};
        const auto magnitude = [](const auto& site) { return site.second.gain + site.second.loss; };
        for (auto& [site, state] : resource.sites) {
            if (state.window.gain + state.window.loss > magnitude(window.top.back())) {
                window.top.back() = {site, state.window};
                std::ranges::stable_sort(window.top, std::greater{}, magnitude);
            }
            state.window = {};
        }
        return window;
    }

    void ClearSites()
    {
        for (auto& resource : resources) resource.sites.clear();
    }

private:
    struct Group {
        unsigned count{};
        double total{};
    };

    struct SiteState {
        Totals window;
        std::array<Group, 8> samples{};
    };
    struct Resource {
        std::map<Site, SiteState> sites;
        Totals total, otherSites;
        unsigned written{};
    };
    std::array<Resource, sampleLimits.size()> resources;
};
}
