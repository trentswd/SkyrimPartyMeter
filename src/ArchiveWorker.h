#pragma once

#include "BattleArchive.h"

#include <Windows.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace party {
// One native worker serializes and writes the archive, independently of capture.
// Its lifetime follows the resident SKSE DLL and the game process.
class ArchiveWorker {
public:
    static ArchiveWorker* Start(std::filesystem::path database, std::string session);
    ~ArchiveWorker();
    void Collect(Meter& meter, Time now, ArchiveLimits limits, bool force = false);
    bool WaitUntilIdle();
    bool CommitFinal(Meter& meter, Time now, ArchiveLimits limits);
    bool Failed() const { return failed.load(); }

private:
    struct Job {
        Json summary;
        ArchivedDetail detail;
        std::int64_t date{};
        ArchiveLimits limits;
        std::uint64_t part{};
    };
    ArchiveWorker(std::filesystem::path database, std::string session);
    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK);
    bool Enqueue(Job job);
    void Write() noexcept;

    std::filesystem::path database;
    std::string session;
    PTP_WORK work{};
    std::mutex mutex;
    std::condition_variable idle;
    std::deque<Job> pending;
    bool scheduled{};
    std::atomic_bool failed{};
    std::atomic_uint committedFight{};
    // Only accessed by the serialized writer. A new work submission can continue the same fight.
    unsigned prunedFight{};
    bool prunedWithDetail{};
    unsigned lastFinished{}, lastCurrent{};
    Time nextCheckpoint{};
    std::size_t savedEvents{}, savedReconciliation{};
    std::uint64_t nextPart{1};
    std::optional<ArchiveLimits> previousLimits;
};
}
