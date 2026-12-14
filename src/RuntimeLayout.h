// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once
#include <array>
#include <cstdint>
#include <cstddef>
#include <string_view>

namespace party::layout {
struct Section {
    std::uint32_t start{}, length{};
    constexpr bool operator==(const Section&) const = default;
};
struct Image {
    std::uint32_t timestamp{}, size{};
    Section code, constants, data, unwind, reloc;
};
struct Profile {
    std::uint32_t fullSize;
    Image core;
    bool se;
};
// Only the final optional section differs. All engine ranges are from
// the same reference images as RuntimeAudit.inl (virtual sizes, not file sizes).
inline constexpr Profile profiles[] = {
    {0x3708000, {0x5dcae282,0x36db000,{0x1000,0x15078ec},{0x1509000,0x8a64aa},
        {0x1db0000,0x16e79c0},{0x3498000,0x156edc},{0x3688000,0x5217c}},true},
    {0x3870000, {0x65a5f4d5,0x383d000,{0x1000,0x174d938},{0x174f000,0x88308a},
        {0x1fd3000,0x161e680},{0x35f2000,0x15fcc0},{0x37e8000,0x54c1c}},false},
    {0x3929000, {0x6a8c7046,0x38ef000,{0x1000,0x17c64e8},{0x17c8000,0x8ad254},
        {0x2076000,0x1625088},{0x369c000,0x1662d8},{0x3899000,0x5592c}},false}
};

inline const Profile* Alternative(std::uint32_t timestamp, std::uint32_t fullSize, const Image& image)
{
    for (const auto& profile : profiles) {
        const auto& core = profile.core;
        if (timestamp == core.timestamp && fullSize == profile.fullSize &&
            image.timestamp == timestamp && image.size == core.size &&
            image.code == core.code && image.constants == core.constants &&
            image.data == core.data && image.unwind == core.unwind && image.reloc == core.reloc)
            return &profile;
    }
    return nullptr;
}

struct Mapping { std::uint32_t se, ae, slot; };
inline constexpr Mapping tables[] = {
    {261397,207886,0x104}, {261916,208040,0x104}, {261402,207896,6}, {261921,208050,6},
    {258043,206143,32}, {257681,205876,32}, {257874,206014,32}, {257544,205801,32},
    {257549,205803,32}, {546854,206092,32}, {258039,206141,32}
};
struct Check {
    const char* reason{};
    std::size_t index{};
    explicit operator bool() const { return reason == nullptr; }
};

// Resolve by Address Library ID and require agreement with the audited ABI.
// Function extents come from live x64 runtime function entries. All checks
// finish before any slot is touched, including when another plugin owns it.
template <class Audit, class Lookup, class Extent>
Check Verify(const Profile& profile, const Audit& audit, Lookup lookup, Extent extent)
{
    const bool se = profile.se;
    constexpr std::array<unsigned,11> seLengths{46,46,30,30,839,27,839,839,839,839,83};
    constexpr std::array<unsigned,11> aeLengths{46,46,30,30,834,29,834,834,834,834,87};
    for (std::size_t i = 0; i < std::size(tables); ++i) {
        const auto& t = tables[i];
        const auto& site = audit.sites[i];
        const auto offset = t.slot * 8u;
        if (site.slot < offset || lookup(se ? t.se : t.ae,site.slot - offset) != site.slot - offset)
            return {"vtable_id",i};
        if (extent(site.target) != (se ? seLengths : aeLengths)[i]) return {"native_extent",i};
    }
    const auto& c = audit.calls;
    const std::array functions{c.hitHandler,c.contactTarget,c.physicalTarget,c.healthSetup,c.healthTarget};
    constexpr std::array<unsigned,5> ids{38586,39987,37335,38468,38470};
    const std::array lengths{se ? 0xf97u : 0x11cdu,se ? 0x9bu : 0xa4u,0x52u,0x26u,0x10cu};
    for (std::size_t i = 0; i < functions.size(); ++i) {
        // On SE only the outer HitData handler has a shared mapping here.
        if (!se || !i) {
            const auto add = i == 3 ? 0x194u : 0u;
            if (functions[i] < add || lookup(se ? 37633u : ids[i],functions[i]-add) != functions[i]-add)
                return {"function_id",i};
        }
        if (extent(functions[i]) != lengths[i]) return {"function_extent",i};
    }
    return {};
}
}
