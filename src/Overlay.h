#pragma once

#include <filesystem>

namespace party {
class Meter;
struct HudSnapshot;
struct BindingIndex;
struct ArchiveLimits;
void ConfigureOverlay(std::filesystem::path journalFolder, void (*requestBindings)() = nullptr);
void PublishBindings(BindingIndex index);
bool RegisterOverlay(void (*hud)(), void (*menu)());
bool OverlayShown();
ArchiveLimits StorageLimits();
void AdvanceJournalHistory();
void CancelOverlayInput();
bool DrawOverlay(const HudSnapshot& snapshot, bool nativeMenuOpen);
void DrawMenu(const Meter& meter, unsigned activeSeats);
}
