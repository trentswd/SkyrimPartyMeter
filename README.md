# Skyrim Party Meter

An in-game combat meter for Skyrim Special Edition. It shows damage dealt, damage taken, healing and resource changes for the player and their followers. Select a party member to see their skill breakdown, or open a saved encounter in the SKSE menu.

## Build

Use an x64 Developer PowerShell for Visual Studio 2022 with the C++ toolset and Windows SDK installed. Add CMake 3.26 or newer, Ninja and vcpkg to your PATH.

Run these commands from the repository root.

```powershell
vcpkg install --triplet x64-windows-static-md
.\tools\build_source_distribution.ps1
```

The DLL is written to `build/SkyrimPartyMeter.dll`. Copy it to `Data/SKSE/Plugins/` and copy `src/resource-modules.json` to `Data/SKSE/Plugins/SkyrimPartyMeter/`. Copy the two JSON files from `locales/` to `Data/SKSE/Plugins/SkyrimPartyMeter/locales/`.
