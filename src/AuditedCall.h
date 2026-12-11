#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>

#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

namespace party {
using CallBlock = std::array<std::int64_t, 2>;
inline constexpr std::uintptr_t callBlockSize = sizeof(CallBlock);
inline constexpr std::uintptr_t relativeCallSize = 5;

inline std::optional<std::uintptr_t> RelativeCallTarget(const CallBlock& before, std::uintptr_t site)
{
    const auto offset = site % callBlockSize;
    if (offset + relativeCallSize > callBlockSize) return std::nullopt;
    const auto* bytes = reinterpret_cast<const unsigned char*>(before.data()) + offset;
    if (*bytes != 0xE8) return std::nullopt;
    std::int32_t previous{};
    std::memcpy(&previous, bytes + 1, sizeof(previous));
    return site + relativeCallSize + previous;
}

inline std::optional<CallBlock> RedirectCall(const CallBlock& before, std::uintptr_t site,
    std::uintptr_t original, std::uintptr_t destination)
{
    if (RelativeCallTarget(before, site) != original) return std::nullopt;
    const auto offset = site % callBlockSize;
    const auto next = static_cast<std::int64_t>(site + relativeCallSize);
    const auto displacement = static_cast<std::int64_t>(destination) - next;
    if (displacement < std::numeric_limits<std::int32_t>::min() ||
        displacement > std::numeric_limits<std::int32_t>::max()) return std::nullopt;
    auto after = before;
    const auto relative = static_cast<std::int32_t>(displacement);
    std::memcpy(reinterpret_cast<unsigned char*>(after.data()) + offset + 1, &relative, sizeof(relative));
    return after;
}

#if defined(_MSC_VER) && defined(_M_X64)
inline bool PublishCallBlock(volatile std::int64_t* address, CallBlock before, const CallBlock& after)
{
    alignas(16) auto expected = before;
    return _InterlockedCompareExchange128(address, after[1], after[0], expected.data()) != 0;
}
#endif
}
