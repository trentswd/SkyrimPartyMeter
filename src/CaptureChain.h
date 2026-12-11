#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace party {
inline constexpr unsigned captureSeatCount = 11;
enum class CaptureOwner { horde, harbinger, stb, floatingDamage };

struct CaptureModule {
    const wchar_t* file;
    const char* label;
    std::uint32_t timestamp, imageSize;
};

inline constexpr std::array captureModules{
    CaptureModule{L"Horde.dll", "Horde", 0x6AE1F9B7, 0xE0000},
    CaptureModule{L"APMF.dll", "Harbinger", 0x6B145155, 0x408000},
    CaptureModule{L"STB_Widgets.dll", "STB Widgets", 0x6A98208F, 0x11E000},
    CaptureModule{L"Modern_Floating_Damage.dll", "Modern Floating Damage", 0x6B114B32, 0x193000}
};

struct CaptureHop {
    std::size_t seat;
    CaptureOwner owner;
    std::uintptr_t entry, savedOriginal;
    std::size_t length;
    std::uint64_t fingerprint;
};

// Observed slot owners, with each forwarding function and the storage it uses
// for its downstream call audited against the installed PE.
inline constexpr std::array captureHops{
    CaptureHop{0, CaptureOwner::horde, 0x1DE60, 0xD6D68, 0x54, 0x317A8E3A54FAA2C7},
    CaptureHop{1, CaptureOwner::horde, 0x1DEC0, 0xD6D70, 0x54, 0x296596D7B4BD1CEF},
    CaptureHop{2, CaptureOwner::harbinger, 0xE34E0, 0x3C8B50, 0x57, 0x60E93FB3E291816F},
    CaptureHop{3, CaptureOwner::stb, 0x2D0B0, 0x110478, 0x34, 0x5E80F065081B2C92},
    CaptureHop{4, CaptureOwner::stb, 0x2CDB0, 0x110470, 0x4F, 0x3D636C827FE464EC},
    CaptureHop{5, CaptureOwner::stb, 0x2CE00, 0x110468, 0x62, 0x9D0575919A3343BB},
    CaptureHop{6, CaptureOwner::stb, 0x2CE70, 0x110460, 0x62, 0x3297BF0D8ECE9B02},
    CaptureHop{4, CaptureOwner::floatingDamage, 0x2C160, 0x17CF48, 0x292, 0x08A706896298FD87},
    CaptureHop{5, CaptureOwner::floatingDamage, 0x2BEE0, 0x17CF50, 0x274, 0x63E6BE6F64C5CE17}
};

constexpr std::uint64_t CaptureFingerprint(std::span<const std::uint8_t> code)
{
    std::uint64_t hash = 0xCBF29CE484222325;
    for (const auto byte : code) hash = (hash ^ byte) * 0x100000001B3;
    return hash;
}

struct CaptureChain {
    const CaptureHop* first{};
    const CaptureHop* second{};
};

// Inspect returns a saved original only when the address matches this exact
// module build and forwarding function. STB and MFD can load in either order.
template <class Inspect>
std::optional<CaptureChain> ResolveCaptureChain(std::size_t seat, std::uintptr_t address, std::uintptr_t native, Inspect inspect)
{
    if (address == native) return CaptureChain{};
    for (const auto& first : captureHops) {
        if (first.seat != seat) continue;
        const auto downstream = inspect(first, address);
        if (!downstream) continue;
        if (*downstream == native) return CaptureChain{&first};
        for (const auto& second : captureHops) {
            if (second.seat != seat || first.owner == second.owner) continue;
            if (inspect(second, *downstream) == native) return CaptureChain{&first, &second};
        }
    }
    return std::nullopt;
}
}
