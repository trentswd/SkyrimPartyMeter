// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>

namespace party {
// Vanilla Journal_SystemTab::QuitToDesktop on SE and current Steam. Only
// accept a straight-line setter of this process's Main::quitGame. Any
// forwarding stub, replacement or other menu implementation is left alone.
inline std::uintptr_t QuitFlagOwner(std::span<const std::uint8_t> code, std::uintptr_t address)
{
    if (code.size() < 12 || code[0] != 0x48 || code[1] != 0x8B || code[2] != 0x05 ||
        code[7] != 0xC6 || code[8] != 0x40 || code[9] != 0x10 || code[10] != 1 || code[11] != 0xC3)
        return 0;
    std::int32_t offset{};
    std::memcpy(&offset, code.data() + 3, sizeof(offset));
    return address + 7 + offset;
}

// Per-menu delegate data only. Never patch code or chain an unknown handler.
template<class Callback, class Validate>
bool BindJournalExit(Callback& slot, Callback wrapper, std::atomic<Callback>& original, Validate validate)
{
    std::atomic_ref<Callback> binding(slot);
    auto current = binding.load();
    if (current == wrapper) return original.load() != nullptr;
    if (!current || !validate(current)) return false;
    Callback empty{};
    if (!original.compare_exchange_strong(empty, current) && empty != current) return false;
    return binding.compare_exchange_strong(current, wrapper);
}
}
