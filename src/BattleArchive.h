#pragma once

#include "Meter.h"

#include <filesystem>
#include <memory>
#include <string_view>

struct sqlite3;

namespace party {
inline constexpr auto battleArchiveName = "Battles.sqlite3";
// History reads whole checkpoints up to this target. Disk retention is measured in fights.
inline constexpr unsigned detailPageRows = 4096;

struct ArchiveLimits {
    unsigned summaries{500}, detailed{20};
    bool operator==(const ArchiveLimits&) const = default;
};

struct ArchivedSession {
    std::string id;
    std::int64_t updated{};
};

struct ArchivedDetail {
    std::vector<Json> events, reconciliation, melee, externalWrites;
    std::size_t page{}, pages{1};
    LayerTotals layers;
};

struct ArchivedFight {
    Encounter encounter;
    bool hasDetail{};
};

class BattleArchive {
public:
    explicit BattleArchive(const std::filesystem::path& path, bool write = false);
    void Save(std::string_view session, std::int64_t updated, const Json& summary, const ArchivedDetail& detail,
        std::uint64_t part = 1);
    void Prune(ArchiveLimits limits);
    std::vector<ArchivedSession> Sessions() const;
    std::vector<ArchivedFight> Fights(std::string_view session, unsigned after = 0, unsigned limit = 2000) const;
    // Without a page, offline export reads all streams. The menu only needs an event window.
    std::optional<ArchivedDetail> Detail(std::string_view session, unsigned fight,
        std::optional<std::size_t> page = std::nullopt) const;

private:
    struct Close { void operator()(sqlite3*) const; };
    std::unique_ptr<sqlite3, Close> db;
    bool hasChunks{}, hasExternalWrites{};
};
}
