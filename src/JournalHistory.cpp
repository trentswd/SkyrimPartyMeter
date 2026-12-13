#include "JournalHistory.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <tuple>

namespace party {
bool JournalHistory::Refresh()
{
    files.clear();
    if (folder.empty()) return true;
    std::error_code error;
    std::filesystem::directory_iterator it(folder, error);
    if (error == std::errc::no_such_file_or_directory) return true;
    for (const std::filesystem::directory_iterator end; !error && it != end; it.increment(error)) {
        const auto& path = it->path();
        const auto name = path.filename();
        if (name == active || path.extension() != ".ndjson") continue;
        std::error_code recordError;
        if (!std::filesystem::is_regular_file(it->symlink_status(recordError))) continue;
        const auto modified = it->last_write_time(recordError);
        if (!recordError) files.push_back({name, modified, {}});
    }
    if (error) return false;
    bool archiveOk = true;
    if (std::filesystem::is_regular_file(ArchivePath(), error)) {
        try {
            const auto fileNow = std::filesystem::file_time_type::clock::now();
            const auto wallNow = std::chrono::system_clock::now();
            for (const auto& session : BattleArchive(ArchivePath()).Sessions()) {
                const std::chrono::sys_time<std::chrono::milliseconds> date{std::chrono::milliseconds(session.updated)};
                files.push_back({std::filesystem::path(session.id),
                    fileNow + std::chrono::duration_cast<std::filesystem::file_time_type::duration>(date - wallNow), session.id});
            }
        } catch (const std::exception&) { archiveOk = false; }
    }
    std::ranges::sort(files, [](const auto& a, const auto& b) {
        return std::tie(a.modified, a.filename) > std::tie(b.modified, b.filename);
    });
    return archiveOk;
}

void JournalHistory::Reset()
{
    stream = std::ifstream{};
    meter.reset();
    archivedDetails.clear();
    archiveSession.clear();
    archiveReader.reset();
    archiveCursor = 0;
    openedDetail = 0;
    detailPage = 0;
    detailPages = 1;
    state = JournalState::idle;
    lines = 0;
}

void JournalHistory::Select(std::size_t index)
{
    Reset();
    if (index >= files.size()) return;
    if (!files[index].archiveSession.empty()) {
        archiveSession = files[index].archiveSession;
        state = JournalState::loading;
        return;
    }
    const auto& name = files[index].filename;
    const auto path = folder / name;
    std::error_code error;
    if (name == active || !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) {
        state = JournalState::openFailed;
        return;
    }
    stream.open(path, std::ios::binary);
    if (!stream) {
        state = JournalState::openFailed;
        return;
    }
    meter = std::make_unique<Meter>(std::numeric_limits<std::size_t>::max());
    state = JournalState::loading;
}

void JournalHistory::Pump(std::size_t lineLimit)
{
    if (state != JournalState::loading) return;
    if (!archiveSession.empty()) {
        try {
            if (!archiveReader) {
                archiveReader = std::make_unique<BattleArchive>(ArchivePath());
                meter = std::make_unique<Meter>(std::numeric_limits<std::size_t>::max());
            }
            const auto budget = static_cast<unsigned>(std::min<std::size_t>(lineLimit, 32));
            if (!budget) return;
            auto rows = archiveReader->Fights(archiveSession, archiveCursor, budget);
            for (auto& fight : rows) {
                if (fight.hasDetail) archivedDetails.insert(fight.encounter.id);
                archiveCursor = fight.encounter.id;
                meter->Restore(std::move(fight.encounter));
                ++lines;
            }
            if (rows.size() < budget) {
                archiveReader.reset();
                state = JournalState::complete;
            }
        } catch (const std::exception&) {
            archiveReader.reset();
            state = lines ? JournalState::damaged : JournalState::openFailed;
        }
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3);
    std::string line;
    for (std::size_t n = 0; n < lineLimit; ++n) {
        if (!std::getline(stream, line)) {
            state = stream.eof() ? JournalState::complete : JournalState::damaged;
            stream.close();
            meter->Finish("session_ended");
            return;
        }
        ++lines;
        try {
            if (!line.empty()) meter->Ingest(Json::parse(line));
        } catch (const Json::exception&) {
            state = JournalState::damaged;
            stream.close();
            meter->Finish("session_ended");
            return;
        } catch (const std::invalid_argument&) {
            state = JournalState::damaged;
            stream.close();
            meter->Finish("session_ended");
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline) return;
    }
}

void JournalHistory::SetArchiveDetail(unsigned encounter, ArchivedDetail detail)
{
    if (!meter || archiveSession.empty()) return;
    if (auto* previous = meter->SavedEncounter(openedDetail)) {
        previous->events = std::vector<Json>{};
        previous->layers.clear();
        previous->reconciliation = std::vector<Json>{};
        previous->meleeDetails = std::vector<Json>{};
    }
    if (auto* selected = meter->SavedEncounter(encounter)) {
        selected->events = std::move(detail.events);
        selected->layers = std::move(detail.layers);
        selected->reconciliation = std::move(detail.reconciliation);
        selected->meleeDetails = std::move(detail.melee);
        openedDetail = encounter;
        detailPage = detail.page;
        detailPages = detail.pages;
    }
}
}
