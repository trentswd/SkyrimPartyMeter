#include "ArchiveWorker.h"

#include <chrono>

namespace party {
ArchiveWorker::ArchiveWorker(std::filesystem::path database, std::string session) :
    database(std::move(database)), session(std::move(session)) {}

ArchiveWorker::~ArchiveWorker()
{
    if (work) {
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
    }
}

ArchiveWorker* ArchiveWorker::Start(std::filesystem::path database, std::string session)
{
    auto writer = std::unique_ptr<ArchiveWorker>(new ArchiveWorker(std::move(database), std::move(session)));
    writer->work = CreateThreadpoolWork(Run, writer.get(), nullptr);
    return writer->work ? writer.release() : nullptr;
}

bool ArchiveWorker::Enqueue(Job job)
{
    std::scoped_lock lock(mutex);
    if (pending.size() >= 64) {
        failed.store(true);
        return false;
    }
    pending.push_back(std::move(job));
    if (!scheduled) {
        scheduled = true;
        SubmitThreadpoolWork(work);
    }
    return true;
}

void ArchiveWorker::Collect(Meter& meter, Time now, ArchiveLimits limits, bool force)
{
    constexpr Time checkpointInterval = 2000;
    constexpr std::size_t checkpointRows = 1024;
    const auto date = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (previousLimits != limits) {
        if (!Enqueue({{}, {}, date, limits})) return;
        previousLimits = limits;
    }
    const auto checkpoint = [&](Encounter& fight) {
        ArchivedDetail detail;
        if (limits.detailed) {
            const auto events = fight.id == lastCurrent ? savedEvents : 0;
            const auto reconciliation = fight.id == lastCurrent ? savedReconciliation : 0;
            detail.events.assign(fight.events.begin() + events, fight.events.end());
            detail.reconciliation.assign(fight.reconciliation.begin() + reconciliation, fight.reconciliation.end());
            detail.melee = fight.meleeDetails;
            if (!fight.reason.empty()) detail.layers = fight.layers;
        }
        auto summary = fight.Report(false);
        if (fight.reason.empty()) {
            summary["reason"] = "checkpoint";
            summary["checkpoint_ms"] = now;
        }
        if (!Enqueue({std::move(summary), std::move(detail), date, limits, nextPart})) return false;
        fight.meleeDetails.clear();
        ++nextPart;
        return true;
    };
    for (const auto& saved : meter.History()) {
        if (saved.id <= lastFinished) continue;
        auto* fight = meter.SavedEncounter(saved.id);
        if (!checkpoint(*fight)) return;
        std::vector<Json>().swap(fight->events);
        fight->layers.clear();
        std::vector<Json>().swap(fight->reconciliation);
        lastFinished = saved.id;
    }
    auto* current = meter.ActiveEncounter();
    if (!current || !current->combatEvidence) return;
    const bool first = lastCurrent != current->id;
    const auto pendingRows = current->events.size() + current->reconciliation.size() + current->meleeDetails.size() -
        (first ? 0 : savedEvents + savedReconciliation);
    if (!(force || first || now >= nextCheckpoint || pendingRows >= checkpointRows) || !checkpoint(*current)) return;
    lastCurrent = current->id;
    nextCheckpoint = now + checkpointInterval;
    const auto keepRecent = [&](std::vector<Json>& rows) {
        const auto keep = limits.detailed ? checkpointRows : 0;
        if (rows.size() > keep) rows.erase(rows.begin(), rows.end() - keep);
        return rows.size();
    };
    savedEvents = keepRecent(current->events);
    savedReconciliation = keepRecent(current->reconciliation);
}

void CALLBACK ArchiveWorker::Run(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK)
{
    static_cast<ArchiveWorker*>(context)->Write();
}

bool ArchiveWorker::WaitUntilIdle()
{
    std::unique_lock lock(mutex);
    return idle.wait_for(lock, std::chrono::seconds(2), [&] { return !scheduled; });
}

bool ArchiveWorker::CommitFinal(Meter& meter, Time now, ArchiveLimits limits)
{
    // The boundary must have drained the matching window before we enqueue.
    // All queued checkpoints and the final write share the same FIFO.
    if (meter.Current()) return false;
    const auto expected = meter.History().empty() ? 0u : meter.History().back().id;
    Collect(meter, now, limits, true);
    return WaitUntilIdle() && !Failed() && committedFight.load() >= expected;
}

void ArchiveWorker::Write() noexcept
{
    std::optional<BattleArchive> archive;
    for (;;) {
        Job job;
        {
            std::scoped_lock lock(mutex);
            if (pending.empty()) {
                scheduled = false;
                idle.notify_all();
                return;
            }
            job = std::move(pending.front());
            pending.pop_front();
        }
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            try {
                if (!archive) archive.emplace(database, true);
                if (job.summary.is_null()) {
                    // A retention change can remove the current fight's existing detail.
                    archive->Prune(job.limits);
                    prunedFight = 0;
                    prunedWithDetail = false;
                } else {
                    archive->Save(session, job.date, job.summary, job.detail, job.part);
                    const auto id = job.summary.at("id").get<unsigned>();
                    if (job.summary.at("reason") != "checkpoint") committedFight.store(id);
                    const bool detail = !job.detail.events.empty() || !job.detail.reconciliation.empty() || !job.detail.melee.empty();
                    // Additional chunks of an existing fight do not consume more retention slots.
                    if (id != prunedFight || (detail && !prunedWithDetail) || job.summary.at("reason") != "checkpoint") {
                        archive->Prune(job.limits);
                        prunedFight = id;
                        prunedWithDetail = detail;
                    }
                }
                break;
            } catch (const std::exception&) {
                archive.reset();
                if (attempt == 1) failed.store(true);
            }
        }
    }
}
}
