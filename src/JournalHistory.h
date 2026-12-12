#pragma once

#include "BattleArchive.h"

#include <filesystem>
#include <fstream>
#include <memory>

namespace party {
struct SavedJournal {
    std::filesystem::path filename;
    std::filesystem::file_time_type modified;
    std::string archiveSession;
};

enum class JournalState { idle, loading, complete, openFailed, damaged };

class JournalHistory {
public:
    void Configure(std::filesystem::path directory) { folder = std::move(directory); }
    void SetLiveJournal(std::filesystem::path file) { active = file.filename(); }
    bool Refresh();
    void Select(std::size_t index);
    void Reset();
    void Pump(std::size_t lineLimit = 512);
    const std::vector<SavedJournal>& Files() const { return files; }
    const Meter* Loaded() const { return state == JournalState::loading ? nullptr : meter.get(); }
    JournalState State() const { return state; }
    std::size_t LinesRead() const { return lines; }
    bool HasArchivedDetail(unsigned encounter) const { return archivedDetails.contains(encounter); }
    std::string_view ArchiveSession() const { return archiveSession; }
    std::filesystem::path ArchivePath() const { return folder / battleArchiveName; }
    bool DetailOpen(unsigned encounter) const { return openedDetail && openedDetail == encounter; }
    std::size_t DetailPage() const { return detailPage; }
    std::size_t DetailPages() const { return detailPages; }
    void SetArchiveDetail(unsigned encounter, ArchivedDetail detail);

private:
    std::filesystem::path folder, active;
    std::vector<SavedJournal> files;
    std::ifstream stream;
    std::unique_ptr<Meter> meter;
    std::set<unsigned> archivedDetails;
    std::string archiveSession;
    std::unique_ptr<BattleArchive> archiveReader;
    unsigned archiveCursor{};
    unsigned openedDetail{};
    std::size_t detailPage{}, detailPages{1};
    JournalState state{JournalState::idle};
    std::size_t lines{};
};
}
