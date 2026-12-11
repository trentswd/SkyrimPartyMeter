#include "BattleArchive.h"

#ifdef _WIN32
#include <winsqlite/winsqlite3.h>
#else
#include <sqlite3.h>
#endif
#include <zlib.h>

#include <stdexcept>
#include <tuple>

namespace party {
namespace {
// Positive high parts keep repetitive periodic ticks in their own retention budget.
constexpr sqlite3_int64 repeatPartBase = sqlite3_int64{1} << 60;
constexpr unsigned repeatRows = archivedDetailRows / 5;
constexpr unsigned maxDetailBytes = 64 * 1024 * 1024;

void Check(sqlite3* db, int result, int expected = SQLITE_OK)
{
    if (result != expected) throw std::runtime_error(sqlite3_errmsg(db));
}

void Execute(sqlite3* db, const char* sql)
{
    Check(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}

class Transaction {
public:
    explicit Transaction(sqlite3* db) : db(db) { Execute(db, "BEGIN IMMEDIATE"); }
    ~Transaction() { if (db) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); }
    void Commit() { Execute(db, "COMMIT"); db = nullptr; }
private:
    sqlite3* db;
};

struct Finalize { void operator()(sqlite3_stmt* statement) const { sqlite3_finalize(statement); } };
using Statement = std::unique_ptr<sqlite3_stmt, Finalize>;

Statement Prepare(sqlite3* db, const char* sql)
{
    sqlite3_stmt* raw{};
    const auto result = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    Statement statement{raw};
    Check(db, result);
    return statement;
}

void Text(sqlite3* db, sqlite3_stmt* stmt, int index, std::string_view value)
{
    Check(db, sqlite3_bind_text(stmt, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT));
}

const char* ColumnText(sqlite3_stmt* stmt, int index)
{
    const auto* value = sqlite3_column_text(stmt, index);
    if (!value) throw std::runtime_error("Missing archive text field");
    return reinterpret_cast<const char*>(value);
}

std::vector<const Json*> CompactRegeneration(const std::vector<Json>& events, std::deque<Json>& batches)
{
    std::vector<const Json*> ordered;
    ordered.reserve(events.size());
    std::map<std::pair<Id, std::string>, Json*> previous;
    for (const auto& event : events) {
        const auto av = event.value("av", std::string{});
        if (event.value("type", std::string{}) != "settlement" || (av != "magicka" && av != "stamina")) {
            ordered.push_back(&event);
            continue;
        }
        const auto key = std::pair(event.value("target", Id{}), av);
        const bool regen = event.value("cause", std::string{}) == "regen" &&
            event.value("source_evidence", std::string{}) == "native_regeneration" &&
            event.value("delta", 0.0) > 0.0 && event.contains("before") && event.contains("after") &&
            event.contains("requested") && event.contains("measured_delta") && !event.contains("regen_ticks");
        if (!regen) {
            previous.erase(key);
            ordered.push_back(&event);
            continue;
        }
        const auto time = event.at("t").get<Time>();
        auto& batch = previous[key];
        if (!batch || batch->at("t").get<Time>() / 1000 != time / 1000 ||
            batch->at("after") != event.at("before") || batch->value("maximum", 0.0) != event.value("maximum", 0.0)) {
            batch = &batches.emplace_back(event);
            ordered.push_back(batch);
            continue;
        }
        (*batch)["after"] = event.at("after");
        (*batch)["regen_ticks"] = batch->value("regen_ticks", 1u) + 1;
        (*batch)["regen_last_ms"] = time;
        (*batch)["regen_last_seq"] = event.at("seq");
        for (const auto* field : {"delta", "measured_delta", "requested"})
            (*batch)[field] = batch->at(field).get<double>() + event.at(field).get<double>();
    }
    return ordered;
}

struct EncodedDetail {
    std::string text;
    std::size_t rows{};
};

// Keep the largest actual tick per source, target and effect instance each second
// in the ordinary stream. All other ticks remain individual rows in the bounded tail.
std::vector<bool> RepeatedTicks(const std::vector<const Json*>& rows)
{
    using Stream = std::tuple<Time, Id, Id, Id, Id, unsigned, bool>;
    std::map<Stream, std::size_t> peaks;
    std::vector<bool> repeated(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& e = *rows[i];
        if (!e.value("periodic", false) || e.value("av", std::string{}) != "health" ||
            !e.value("effect", 0u) || !e.value("source", 0u) || e.value("source_evidence", std::string{}) != "engine" ||
            e.value("native_source_conflict", false) || e.value("channel", std::string{}) != "effect") continue;
        const double delta = e.at("delta").get<double>();
        auto [entry, first] = peaks.try_emplace(Stream{e.at("t").get<Time>() / 1000, e.at("source").get<Id>(),
            e.at("target").get<Id>(), e.value("spell", 0u), e.at("effect").get<Id>(), e.value("instance", 0u), delta > 0}, i);
        if (first) continue;
        auto& peak = entry->second;
        if (std::abs(delta) > std::abs(rows[peak]->at("delta").get<double>())) {
            repeated[peak] = true;
            peak = i;
        } else repeated[i] = true;
    }
    return repeated;
}

EncodedDetail DetailText(const std::vector<Json>& events, const std::vector<Json>& reconciliation, EncodedDetail* repeats = nullptr)
{
    if (events.empty() && reconciliation.empty()) return {};
    EncodedDetail result;
    const auto encode = [](EncodedDetail& lane, const Json& row) {
        lane.text += row.dump(-1, ' ', false, Json::error_handler_t::replace);
        lane.text += '\n';
        ++lane.rows;
    };
    if (repeats) {
        std::deque<Json> batches;
        const auto rows = CompactRegeneration(events, batches);
        const auto repeated = RepeatedTicks(rows);
        for (std::size_t i = 0; i < rows.size(); ++i) encode(repeated[i] ? *repeats : result, *rows[i]);
        if (repeats->rows) repeats->text += '\n';
    } else {
        for (const auto& row : events) encode(result, row);
    }
    if (result.rows || !reconciliation.empty()) result.text += '\n';
    for (const auto& row : reconciliation) encode(result, row);
    if (result.text.size() > maxDetailBytes || (repeats && repeats->text.size() > maxDetailBytes)) throw std::runtime_error("Archive detail batch exceeds size limit");
    return result;
}
}

void BattleArchive::Close::operator()(sqlite3* handle) const { sqlite3_close(handle); }

BattleArchive::BattleArchive(const std::filesystem::path& path, bool write)
{
    const auto name = path.u8string();
    sqlite3* handle{};
    const auto flags = write ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY;
    const auto code = sqlite3_open_v2(reinterpret_cast<const char*>(name.c_str()), &handle, flags, nullptr);
    db.reset(handle);
    if (!handle) throw std::runtime_error("SQLite could not allocate a connection");
    Check(handle, code);
    Check(handle, sqlite3_busy_timeout(handle, write ? 1200 : 50));
    if (write) {
        Execute(handle, "PRAGMA foreign_keys=ON; PRAGMA auto_vacuum=INCREMENTAL; PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
            "PRAGMA journal_size_limit=524288;"
            "CREATE TABLE IF NOT EXISTS fights(session TEXT NOT NULL, fight INTEGER NOT NULL, updated INTEGER NOT NULL,"
            " summary TEXT NOT NULL, detail BLOB, raw_size INTEGER, UNIQUE(session,fight));"
            "CREATE INDEX IF NOT EXISTS fights_updated ON fights(updated DESC);"
            "CREATE TABLE IF NOT EXISTS fight_chunks(session TEXT NOT NULL, fight INTEGER NOT NULL, part INTEGER NOT NULL,"
            " rows INTEGER NOT NULL, detail BLOB NOT NULL, raw_size INTEGER NOT NULL, PRIMARY KEY(session,fight,part),"
            " FOREIGN KEY(session,fight) REFERENCES fights(session,fight) ON DELETE CASCADE) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS resource_chunks(session TEXT NOT NULL, fight INTEGER NOT NULL, part INTEGER NOT NULL,"
            " rows INTEGER NOT NULL, detail BLOB NOT NULL, raw_size INTEGER NOT NULL, PRIMARY KEY(session,fight,part),"
            " FOREIGN KEY(session,fight) REFERENCES fights(session,fight) ON DELETE CASCADE) WITHOUT ROWID;");
    }
    const auto schema = Prepare(handle, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='fight_chunks'");
    const auto schemaResult = sqlite3_step(schema.get());
    if (schemaResult != SQLITE_ROW) Check(handle, schemaResult, SQLITE_DONE);
    hasChunks = schemaResult == SQLITE_ROW;
    const auto external = Prepare(handle, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='resource_chunks'");
    const auto externalResult = sqlite3_step(external.get());
    if (externalResult != SQLITE_ROW) Check(handle, externalResult, SQLITE_DONE);
    hasExternalWrites = externalResult == SQLITE_ROW;
}

void BattleArchive::Save(std::string_view session, std::int64_t updated, const Json& summary, const ArchivedDetail& detail,
    std::uint64_t part)
{
    struct Chunk {
        std::vector<Bytef> encoded;
        std::size_t rawSize{};
    };
    const auto compress = [](const std::string& raw) -> Chunk {
        if (raw.empty()) return {};
        auto size = compressBound(static_cast<uLong>(raw.size()));
        Chunk chunk{std::vector<Bytef>(size), raw.size()};
        if (compress2(chunk.encoded.data(), &size, reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size()), 3) != Z_OK)
            throw std::runtime_error("Unable to compress archive details");
        chunk.encoded.resize(size);
        return chunk;
    };
    EncodedDetail repeated;
    const auto eventRows = DetailText(detail.events, detail.reconciliation, &repeated);
    const auto repeatedChunk = compress(repeated.text);
    const auto meleeRows = DetailText(detail.melee, {});
    const auto raw = compress(eventRows.text);
    const auto melee = compress(meleeRows.text);
    std::vector<Json> externalRows;
    for (const auto& row : detail.events) {
        if (row.contains("resource_write_module") && row.value("cause", std::string{}) == "unknown" && row.value("credit_target", 0u)) {
            Json compact = Json::object();
            for (const auto* key : {"type","seq","t","channel","av","cause","source_evidence","source","target","credit_target",
                "before","after","delta","requested","maximum","resource_write_module"}) {
                if (const auto value = row.find(key); value != row.end()) compact[key] = *value;
            }
            if (row.contains("measured_delta") && row.at("measured_delta") != row.at("delta"))
                compact["measured_delta"] = row.at("measured_delta");
            externalRows.push_back(std::move(compact));
        }
    }
    const auto external = compress(DetailText(externalRows, {}).text);
    Transaction transaction(db.get());
    const auto fight = summary.at("id").get<unsigned>();
    const auto bindFight = [&](sqlite3_stmt* stmt) {
        Text(db.get(), stmt, 1, session);
        Check(db.get(), sqlite3_bind_int64(stmt, 2, fight));
    };
    auto stmt = Prepare(db.get(), "INSERT INTO fights(session,fight,updated,summary) VALUES(?,?,?,?)"
        " ON CONFLICT(session,fight) DO UPDATE SET updated=excluded.updated,summary=excluded.summary"
        " WHERE excluded.updated>=fights.updated");
    bindFight(stmt.get());
    Check(db.get(), sqlite3_bind_int64(stmt.get(), 3, updated));
    Text(db.get(), stmt.get(), 4, summary.dump(-1, ' ', false, Json::error_handler_t::replace));
    Check(db.get(), sqlite3_step(stmt.get()), SQLITE_DONE);
    const auto save = [&](const Chunk& chunk, sqlite3_int64 key, std::size_t count) {
        if (chunk.encoded.empty()) return;
        // Negative parts share the existing transaction and detail-retention policy.
        // Count each stream separately so unrelated battle events cannot evict punch records.
        auto insert = Prepare(db.get(), "INSERT OR IGNORE INTO fight_chunks(session,fight,part,rows,detail,raw_size) VALUES(?,?,?,?,?,?)");
        bindFight(insert.get());
        Check(db.get(), sqlite3_bind_int64(insert.get(), 3, key));
        Check(db.get(), sqlite3_bind_int64(insert.get(), 4, count));
        Check(db.get(), sqlite3_bind_blob(insert.get(), 5, chunk.encoded.data(), static_cast<int>(chunk.encoded.size()), SQLITE_STATIC));
        Check(db.get(), sqlite3_bind_int64(insert.get(), 6, chunk.rawSize));
        Check(db.get(), sqlite3_step(insert.get()), SQLITE_DONE);
    };
    const auto index = static_cast<sqlite3_int64>(part);
    save(raw, index, eventRows.rows);
    save(repeatedChunk, repeatPartBase + index, repeated.rows);
    save(melee, -index, meleeRows.rows);
    const auto trimLane = [&](sqlite3_int64 low, sqlite3_int64 high, unsigned limit, bool descending) {
        std::string sql = "DELETE FROM fight_chunks WHERE session=?1 AND fight=?2 AND part IN ("
            "SELECT part FROM (SELECT part,SUM(rows) OVER (ORDER BY part ";
        sql += descending ? "DESC" : "ASC";
        sql += ")-rows AS newer FROM fight_chunks WHERE session=?1 AND fight=?2 AND part BETWEEN ?3 AND ?4) WHERE newer>=?5)";
        auto trim = Prepare(db.get(), sql.c_str());
        bindFight(trim.get());
        Check(db.get(), sqlite3_bind_int64(trim.get(), 3, low));
        Check(db.get(), sqlite3_bind_int64(trim.get(), 4, high));
        Check(db.get(), sqlite3_bind_int(trim.get(), 5, limit));
        Check(db.get(), sqlite3_step(trim.get()), SQLITE_DONE);
    };
    if (meleeRows.rows) trimLane(-repeatPartBase, -1, archivedMeleeRows, false);
    if (repeated.rows) trimLane(repeatPartBase, 2 * repeatPartBase, repeatRows, true);
    if (eventRows.rows || repeated.rows) {
        auto used = Prepare(db.get(), "SELECT min(COALESCE(sum(rows),0),?3) FROM fight_chunks WHERE session=?1 AND fight=?2 AND part>=?4");
        bindFight(used.get());
        Check(db.get(), sqlite3_bind_int(used.get(), 3, repeatRows));
        Check(db.get(), sqlite3_bind_int64(used.get(), 4, repeatPartBase));
        Check(db.get(), sqlite3_step(used.get()), SQLITE_ROW);
        trimLane(0, repeatPartBase - 1, archivedDetailRows - sqlite3_column_int(used.get(), 0), true);
    }
    if (!external.encoded.empty()) {
        auto insert = Prepare(db.get(), "INSERT OR IGNORE INTO resource_chunks(session,fight,part,rows,detail,raw_size) VALUES(?,?,?,?,?,?)");
        bindFight(insert.get());
        Check(db.get(), sqlite3_bind_int64(insert.get(), 3, part));
        Check(db.get(), sqlite3_bind_int64(insert.get(), 4, externalRows.size()));
        Check(db.get(), sqlite3_bind_blob(insert.get(), 5, external.encoded.data(),
            static_cast<int>(external.encoded.size()), SQLITE_STATIC));
        Check(db.get(), sqlite3_bind_int64(insert.get(), 6, external.rawSize));
        Check(db.get(), sqlite3_step(insert.get()), SQLITE_DONE);
        const auto trim = Prepare(db.get(), "DELETE FROM resource_chunks WHERE session=?1 AND fight=?2 AND part IN ("
            " SELECT part FROM (SELECT part,SUM(rows) OVER (ORDER BY part DESC)-rows AS newer"
            " FROM resource_chunks WHERE session=?1 AND fight=?2) WHERE newer>=?)");
        bindFight(trim.get());
        Check(db.get(), sqlite3_bind_int(trim.get(), 3, archivedExternalWriteRows));
        Check(db.get(), sqlite3_step(trim.get()), SQLITE_DONE);
    }
    transaction.Commit();
}

void BattleArchive::Prune(ArchiveLimits limits)
{
    const auto trim = [&](const char* sql, unsigned limit) {
        auto stmt = Prepare(db.get(), sql);
        Check(db.get(), sqlite3_bind_int64(stmt.get(), 1, limit));
        Check(db.get(), sqlite3_step(stmt.get()), SQLITE_DONE);
        return sqlite3_changes(db.get()) != 0;
    };
    Transaction transaction(db.get());
    const auto removed = trim("DELETE FROM fights WHERE rowid IN (SELECT rowid FROM fights ORDER BY updated DESC,rowid DESC LIMIT -1 OFFSET ?)",
        limits.summaries);
    const auto expired = Prepare(db.get(), "SELECT rowid, session, fight FROM fights f WHERE detail IS NOT NULL OR EXISTS"
        " (SELECT 1 FROM fight_chunks c WHERE c.session=f.session AND c.fight=f.fight)"
        " OR EXISTS(SELECT 1 FROM resource_chunks c WHERE c.session=f.session AND c.fight=f.fight)"
        " ORDER BY updated DESC,rowid DESC LIMIT -1 OFFSET ?");
    Check(db.get(), sqlite3_bind_int64(expired.get(), 1, limits.detailed));
    std::vector<std::tuple<sqlite3_int64, std::string, sqlite3_int64>> old;
    int code;
    while ((code = sqlite3_step(expired.get())) == SQLITE_ROW)
        old.emplace_back(sqlite3_column_int64(expired.get(), 0), ColumnText(expired.get(), 1), sqlite3_column_int64(expired.get(), 2));
    Check(db.get(), code, SQLITE_DONE);
    if (!old.empty()) {
        auto chunks = Prepare(db.get(), "DELETE FROM fight_chunks WHERE session=? AND fight=?");
        auto resources = Prepare(db.get(), "DELETE FROM resource_chunks WHERE session=? AND fight=?");
        auto legacy = Prepare(db.get(), "UPDATE fights SET detail=NULL,raw_size=NULL WHERE rowid=? AND detail IS NOT NULL");
        for (const auto& [row, session, fight] : old) {
            Text(db.get(), chunks.get(), 1, session);
            Check(db.get(), sqlite3_bind_int64(chunks.get(), 2, fight));
            Check(db.get(), sqlite3_step(chunks.get()), SQLITE_DONE);
            Check(db.get(), sqlite3_reset(chunks.get()));
            Text(db.get(), resources.get(), 1, session);
            Check(db.get(), sqlite3_bind_int64(resources.get(), 2, fight));
            Check(db.get(), sqlite3_step(resources.get()), SQLITE_DONE);
            Check(db.get(), sqlite3_reset(resources.get()));
            Check(db.get(), sqlite3_bind_int64(legacy.get(), 1, row));
            Check(db.get(), sqlite3_step(legacy.get()), SQLITE_DONE);
            Check(db.get(), sqlite3_reset(legacy.get()));
        }
    }
    transaction.Commit();
    if (removed || !old.empty()) Execute(db.get(), "PRAGMA incremental_vacuum(64)");
}

std::vector<ArchivedSession> BattleArchive::Sessions() const
{
    const auto stmt = Prepare(db.get(), "SELECT session, MAX(updated) AS stamp FROM fights GROUP BY session ORDER BY stamp DESC, session DESC");
    std::vector<ArchivedSession> result;
    int code;
    while ((code = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        result.push_back({ColumnText(stmt.get(), 0), sqlite3_column_int64(stmt.get(), 1)});
    }
    Check(db.get(), code, SQLITE_DONE);
    return result;
}

std::vector<ArchivedFight> BattleArchive::Fights(std::string_view session, unsigned after, unsigned limit) const
{
    std::string query = "SELECT summary, detail IS NOT NULL";
    if (hasChunks) query += " OR EXISTS(SELECT 1 FROM fight_chunks c WHERE c.session=f.session AND c.fight=f.fight)";
    if (hasExternalWrites) query += " OR EXISTS(SELECT 1 FROM resource_chunks c WHERE c.session=f.session AND c.fight=f.fight)";
    query += " FROM fights f WHERE session=? AND fight>? ORDER BY fight LIMIT ?";
    const auto stmt = Prepare(db.get(), query.c_str());
    Text(db.get(), stmt.get(), 1, session);
    Check(db.get(), sqlite3_bind_int64(stmt.get(), 2, after));
    Check(db.get(), sqlite3_bind_int64(stmt.get(), 3, limit));
    std::vector<ArchivedFight> result;
    int code;
    while ((code = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        auto encounter = Encounter::FromSummary(Json::parse(ColumnText(stmt.get(), 0)));
        if (encounter.reason.empty()) encounter.reason = "checkpoint";
        result.push_back({std::move(encounter), sqlite3_column_int(stmt.get(), 1) != 0});
    }
    Check(db.get(), code, SQLITE_DONE);
    return result;
}

std::optional<ArchivedDetail> BattleArchive::Detail(std::string_view session, unsigned fight) const
{
    std::string query = "SELECT detail,raw_size,0 AS part,0 AS lane FROM fights WHERE session=?1 AND fight=?2 AND detail IS NOT NULL";
    if (hasChunks) query += " UNION ALL SELECT detail,raw_size,part,0 FROM fight_chunks WHERE session=?1 AND fight=?2";
    if (hasExternalWrites) query += " UNION ALL SELECT detail,raw_size,part,1 FROM resource_chunks WHERE session=?1 AND fight=?2";
    query += " ORDER BY lane,part";
    const auto stmt = Prepare(db.get(), query.c_str());
    Text(db.get(), stmt.get(), 1, session);
    Check(db.get(), sqlite3_bind_int64(stmt.get(), 2, fight));
    ArchivedDetail result;
    bool separateTicks{};
    int code;
    while ((code = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        const auto bytes = sqlite3_column_int64(stmt.get(), 1);
        if (bytes <= 0 || bytes > maxDetailBytes) throw std::runtime_error("Invalid uncompressed archive size");
        std::string text(static_cast<std::size_t>(bytes), '\0');
        auto length = static_cast<uLongf>(text.size());
        const auto* data = static_cast<const Bytef*>(sqlite3_column_blob(stmt.get(), 0));
        const auto compressed = sqlite3_column_bytes(stmt.get(), 0);
        if (!data || uncompress(reinterpret_cast<Bytef*>(text.data()), &length, data, compressed) != Z_OK || length != text.size()) {
            throw std::runtime_error("Damaged archive details");
        }
        separateTicks |= sqlite3_column_int64(stmt.get(), 2) >= repeatPartBase;
        auto* rows = sqlite3_column_int(stmt.get(), 3) ? &result.externalWrites :
            sqlite3_column_int64(stmt.get(), 2) < 0 ? &result.melee : &result.events;
        std::string_view rest(text);
        while (!rest.empty()) {
            const auto end = rest.find('\n');
            if (end == std::string_view::npos) throw std::runtime_error("Incomplete archived event");
            if (end) rows->push_back(Json::parse(rest.substr(0, end)));
            else rows = &result.reconciliation;
            rest.remove_prefix(end + 1);
        }
    }
    Check(db.get(), code, SQLITE_DONE);
    if (result.events.empty() && result.reconciliation.empty() && result.melee.empty() && result.externalWrites.empty()) return std::nullopt;
    OrderDetails(result.events, separateTicks);
    OrderDetails(result.melee, true);
    return result;
}
}
