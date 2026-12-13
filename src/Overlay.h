#pragma once

#include <filesystem>

namespace party {
class Meter;
struct HudSnapshot;
struct BindingIndex;
struct ArchiveLimits;
void ConfigureOverlay(std::filesystem::path journalFolder, void (*requestBindings)() = nullptr);
void PublishBindings(BindingIndex index);
bool RegisterOverlay(void (*hud)(), void (*settings)(), void (*history)());
bool OverlayShown();
ArchiveLimits StorageLimits();
void AdvanceJournalHistory();
void CancelOverlayInput();
bool DrawOverlay(const HudSnapshot& snapshot, bool nativeMenuOpen);
void DrawSettings(const Meter& live);
void DrawHistory(const Meter& meter, unsigned activeSeats);
}
