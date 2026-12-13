// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include <Windows.h>
#include <cstdint>

namespace party {
// Only for pointer-sized, aligned vtable entries already approved by the runtime audit.
// Some mod stacks leave the image data page executable. Never strip execute permission
// from such a shared page or add it to a non-executable page.
enum class SlotAccess { reject, writable, readOnly, executeRead };
inline constexpr SlotAccess CaptureSlotAccess(DWORD protection)
{
    if (protection & PAGE_GUARD) return SlotAccess::reject;
    switch (protection & 0xff) {
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY: return SlotAccess::writable;
    case PAGE_READONLY: return SlotAccess::readOnly;
    case PAGE_EXECUTE_READ: return SlotAccess::executeRead;
    default: return SlotAccess::reject;
    }
}

struct SlotResult {
    bool installed{};
    const char* reason{"not_validated"};
    DWORD protection{}, error{}, restoreError{};
};

template<class Publish>
SlotResult ReplaceCaptureSlot(std::uintptr_t base, std::uintptr_t slot, void* expected, void* replacement, Publish publish)
{
    if (!base || !slot || slot % alignof(void*) || !expected || !replacement || expected == replacement)
        return {false, "invalid_slot"};
    auto* data = reinterpret_cast<void**>(slot);
    MEMORY_BASIC_INFORMATION page{};
    if (!VirtualQuery(data, &page, sizeof(page))) return {false, "query", 0, GetLastError()};
    const auto flags = page.Protect;
    if (page.State != MEM_COMMIT || page.Type != MEM_IMAGE || reinterpret_cast<std::uintptr_t>(page.AllocationBase) != base)
        return {false, "image", flags};
    const auto access = CaptureSlotAccess(flags);
    if (access == SlotAccess::reject) return {false, "protection", flags};
    if (*data != expected) return {false, "owner_changed", flags};
    DWORD original{};
    const bool adjust = access != SlotAccess::writable;
    if (adjust) {
        const DWORD temporary = access == SlotAccess::executeRead ? PAGE_EXECUTE_WRITECOPY : PAGE_READWRITE;
        if (!VirtualProtect(data, sizeof(*data), temporary, &original))
            return {false, "protect", flags, GetLastError()};
    }
    publish();
    const bool ok = InterlockedCompareExchangePointer(data, replacement, expected) == expected;
    DWORD unused{};
    const auto restoreError = adjust && !VirtualProtect(data, sizeof(*data), original, &unused) ? GetLastError() : 0UL;
    return {ok, ok ? "installed" : "owner_raced", flags, 0, restoreError};
}
}
