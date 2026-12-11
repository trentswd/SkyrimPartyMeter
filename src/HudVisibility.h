#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace party {
// These screens can remain interactive when an unpaused-menu mod removes the pause flag.
inline constexpr std::array<std::string_view, 23> nativeHudBlockingMenus{
    "Journal Menu", "Dialogue Menu", "TweenMenu", "InventoryMenu", "MagicMenu", "MapMenu",
    "StatsMenu", "FavoritesMenu", "ContainerMenu", "BarterMenu", "GiftMenu", "Crafting Menu",
    "Book Menu", "Lockpicking Menu", "Sleep/Wait Menu", "Training Menu", "RaceSex Menu", "LevelUp Menu",
    "Main Menu", "Loading Menu", "Console", "MessageBoxMenu", "Mod Manager Menu"
};

inline bool IsHudBlockingMenu(std::string_view name)
{
    return std::ranges::find(nativeHudBlockingMenus, name) != nativeHudBlockingMenus.end();
}

template <class IsOpen>
bool HideHudForNativeUi(bool paused, bool foregroundMenu, IsOpen isOpen)
{
    return paused || foregroundMenu || std::ranges::any_of(nativeHudBlockingMenus, isOpen);
}
}
