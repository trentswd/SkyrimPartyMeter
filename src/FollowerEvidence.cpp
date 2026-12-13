#include "FollowerEvidence.h"
#include "ResourceWriteSource.h"
#include "Localization.h"
#include "SourceEvidence.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <span>

namespace party {
namespace {
constexpr double tolerance = 0.02;
constexpr double providerTolerance = 0.001;
constexpr Time providerWindow = 25;
constexpr Time launchWindow = 6500;

template <class T>
bool Parse(std::string_view field, T& output)
{
    if (field.empty()) return false;
    const auto* end = field.data() + field.size();
    const auto result = std::from_chars(field.data(), end, output);
    return result.ec == std::errc{} && result.ptr == end;
}

bool FormId(std::string_view field, Id& output)
{
    std::int32_t value{};
    if (!Parse(field, value)) return false;
    output = static_cast<Id>(value);
    return true;
}

template <std::size_t N>
bool Split(std::string_view payload, std::array<std::string_view, N>& fields)
{
    for (std::size_t i = 0; i < N; ++i) {
        const auto end = payload.find('|');
        if ((i + 1 == N) != (end == std::string_view::npos)) return false;
        fields[i] = payload.substr(0, end);
        if (fields[i].empty()) return false;
        if (end != std::string_view::npos) payload.remove_prefix(end + 1);
    }
    return fields[0] == "1";
}

bool Close(double a, double b, double margin = tolerance)
{
    return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= margin;
}

std::string_view PapyrusToken(std::string_view token, std::span<const std::string_view> choices)
{
    // The VM interns strings case-insensitively and can retain another script's spelling.
    for (const auto choice : choices) {
        if (std::ranges::equal(token, choice, [](char actual, char lower) {
            return (actual >= 'A' && actual <= 'Z' ? actual + ('a' - 'A') : actual) == lower;
        })) return choice;
    }
    return {};
}
}

Json DecodeFollowerEvent(ScriptEvent event, Id sender, std::string_view payload, float number)
{
    if (!sender || !std::isfinite(number)) return {};
    if (event == ScriptEvent::resourceWrite) {
        std::array<std::string_view, 9> fields{};
        Id target{}, spell{}, effect{};
        double before{}, after{};
        if (!Split(payload, fields) || !FormId(fields[2], target) || !target ||
            !FormId(fields[4], spell) || !FormId(fields[5], effect) || (!spell && !effect) ||
            !Parse(fields[6], before) || !Parse(fields[7], after) ||
            number == 0 || !Close(after - before, number, providerTolerance) || (after > before) != (number > 0) ||
            (fields[8] != "0" && fields[8] != "1")) return {};
        static constexpr std::array<std::string_view, 3> causes{"heal", "restore", "spell_cost"};
        static constexpr std::array<std::string_view, 3> resources{"health", "magicka", "stamina"};
        const auto cause = PapyrusToken(fields[1], causes);
        const auto av = PapyrusToken(fields[3], resources);
        const bool valid = (cause == "heal" && av == "health" && number > 0) ||
            (cause == "restore" && (av == "magicka" || av == "stamina") && number > 0) ||
            (cause == "spell_cost" && av == "magicka" && number < 0 && sender == target && spell && !effect);
        if (!valid) return {};
        return {{"kind", "script_resource"}, {"source", sender}, {"target", target}, {"av", av},
            {"before", before}, {"after", after}, {"measured_delta", number}, {"resource_write_cause", cause},
            {"skill_spell", spell}, {"listener_effect", effect}, {"periodic", fields[8] == "1"}};
    }
    if (event == ScriptEvent::resource) {
        std::array<std::string_view, 6> fields{};
        Id target{};
        double before{}, after{};
        if (!Split(payload, fields) || !FormId(fields[2], target) || !target ||
            !Parse(fields[4], before) || !Parse(fields[5], after) ||
            number == 0 || !Close(after - before, number) || (after > before) != (number > 0)) return {};
        static constexpr std::array<std::string_view, 3> skills{"benor_fist_drain", "marcus_heal_other_self", "marcus_healing_hands_self"};
        static constexpr std::array<std::string_view, 3> resources{"health", "magicka", "stamina"};
        const auto key = PapyrusToken(fields[1], skills);
        const auto resource = PapyrusToken(fields[3], resources);
        if (key.empty() || resource.empty()) return {};
        const bool health = resource == "health";
        if (key == "benor_fist_drain") {
            if (number > 0 ? target != sender : health || target == sender) return {};
        } else {
            if (!health || target != sender || number <= 0) return {};
        }
        return {{"kind", "script_resource"}, {"source", sender}, {"target", target}, {"script_skill", key},
            {"av", resource},
            {"before", before}, {"after", after}, {"measured_delta", number}};
    }

    std::array<std::string_view, 7> fields{};
    Id launcher{}, root{}, impact{}, enemy{};
    unsigned shot{};
    if (number != 0 || !Split(payload, fields) || !FormId(fields[2], launcher) || !launcher ||
        !FormId(fields[3], root) || !root || !FormId(fields[4], impact) || !impact ||
        !Parse(fields[5], shot) || shot > 10 || !FormId(fields[6], enemy)) return {};
    static constexpr std::array<std::string_view, 3> phases{"begin", "shot_request", "end"};
    const auto phase = PapyrusToken(fields[1], phases);
    const bool valid = (phase == "begin" && !shot && !enemy) ||
        (phase == "shot_request" && shot && enemy) || (phase == "end" && !enemy);
    if (!valid) return {};
    return {{"kind", "script_splatter"}, {"source", sender}, {"phase", phase}, {"launcher_ref", launcher},
        {"root_spell", root}, {"impact_spell", impact}, {"shot", shot}, {"enemy_hint", enemy}};
}

FollowerEvidence::Change FollowerEvidence::ReadChange(const Json& record)
{
    return {record.at("t").get<Time>(), record.at("seq").get<std::uint64_t>(), record.at("target").get<Id>(),
        record.at("av").get<std::string>(), record.at("before").get<double>(), record.at("after").get<double>(),
        record.at("measured_delta").get<double>()};
}

bool FollowerEvidence::Matches(const ResourceHint& hint, const ChangeRecord& record)
{
    const auto& left = hint.value;
    const auto& right = record.value;
    const auto window = hint.cause.empty() ? matchWindow : providerWindow;
    const auto margin = hint.cause.empty() ? tolerance : providerTolerance;
    return left.sequence > right.sequence && left.time >= right.time && left.time - right.time <= window &&
        left.target == right.target && left.av == right.av && right.delta != 0 &&
        (left.delta > 0) == (right.delta > 0) && Close(left.delta, right.delta, margin) &&
        Close(left.before, right.before, margin) && Close(left.after, right.after, margin);
}

const FollowerEvidence::ResourceHint* FollowerEvidence::HintFor(const ChangeRecord& record) const
{
    const ResourceHint* match{};
    for (const auto& hint : hints) {
        if (hint.value.time > record.value.time + matchWindow) break;
        if (!Matches(hint, record)) continue;
        if (match) return nullptr;
        match = &hint;
    }
    return match;
}

const FollowerEvidence::ChangeRecord* FollowerEvidence::ChangeFor(const ResourceHint& hint) const
{
    const ChangeRecord* match{};
    for (const auto& change : changes) {
        if (change.value.time > hint.value.time) break;
        if (!Matches(hint, change)) continue;
        if (match) return nullptr;
        match = &change;
    }
    return match;
}

bool FollowerEvidence::Push(Json record)
{
    const auto stamp = record.find("t");
    if (stamp == record.end() || !stamp->is_number_integer() ||
        (!stamp->is_number_unsigned() && stamp->get<std::int64_t>() < 0)) return false;
    const auto time = stamp->get<Time>();
    const auto& type = record.at("type");
    if (type == "form_deleted") {
        const auto id = record.at("target").get<Id>();
        // A new occupant may use the same runtime ID within this very batch.
        // Keep the old rows in FIFO order, but close their inference windows.
        for (auto& item : pending) {
            auto& row = item.row;
            if (item.passive || (row.value("source", 0u) != id && row.value("target", 0u) != id)) continue;
            if (row.value("hit_binding", std::string{}) == "native_write") weapons.Resolve(row);
            else { row.erase("application_candidate"); row.erase("weapon_candidate"); }
            if (row.value("kind", std::string{}) == "script_resource") row["match_status"] = "lifetime_ended";
            item.passive = true;
        }
        applications.Forget(id);
        weapons.Forget(id);
        std::erase_if(changes, [id](const auto& c){ return c.source == id || c.engineSource == id || c.value.target == id; });
        std::erase_if(hints, [id](const auto& h){ return h.source == id || h.value.target == id; });
        std::erase_if(launches, [id](const auto& l){ return l.source == id || l.launcher == id; });
        scriptLaunchers.erase(id);
    }
    // A confirmed native regeneration tick cannot be a weapon or script candidate.
    // Keep it in FIFO order so later observations cannot overtake it.
    const auto cause = record.value("cause", std::string{});
    const auto channel = record.value("channel", std::string{});
    if (type == "settlement" && cause == "regen" && channel == "actor_value" &&
        record.value("source_evidence", std::string{}) == "native_regeneration" &&
        !record.contains("application_candidate") && !record.contains("weapon_candidate")) {
        pending.push_back({std::move(record), time, matchWindow, true});
        return true;
    }
    const auto kind = record.value("kind", std::string{});
    if (type == "settlement" && record.contains("measured_delta") && record.contains("before") && record.contains("after") &&
        !IsEstablishedResourceCause(cause)) {
        changes.push_back({ReadChange(record), record.value("source", 0u), record.value("engine_source", 0u),
            channel == "actor_value", record.value("native_source_conflict", false)});
    } else if (kind == "script_resource") {
        hints.push_back({ReadChange(record), record.at("source").get<Id>(), record.value("skill_spell", 0u),
            record.value("listener_effect", 0u), record.value("script_skill", std::string{}), record.at("skill_text"),
            record.value("resource_write_cause", std::string{}), record.value("periodic", false)});
    } else if (kind == "script_splatter") {
        const auto sender = record.at("source").get<Id>();
        scriptLaunchers.insert(sender);
        launches.push_back({record.at("t").get<Time>(), record.at("seq").get<std::uint64_t>(), sender,
            record.at("launcher_ref").get<Id>(), record.at("root_spell").get<Id>(), record.at("impact_spell").get<Id>(),
            record.at("phase").get<std::string>()});
    }
    applications.Push(record);
    weapons.Push(record);
    const bool extended = record.value("application_candidate", false) || record.value("weapon_candidate", false) ||
        (channel == "effect" && record.value("spell", 0u));
    pending.push_back({std::move(record), time, extended ? WeaponEvidence::horizon : matchWindow, false});
    return true;
}

void FollowerEvidence::LinkLaunch(Json& row) const
{
    const auto caster = row.value("source", 0u), root = row.value("parent_spell", 0u);
    if (!caster || !root || !scriptLaunchers.contains(caster)) return;
    const auto impact = row.at("spell").get<Id>();
    const auto time = row.at("t").get<Time>();
    const LaunchHint* candidate{};
    for (const auto& start : launches) {
        if (start.time > time) break;
        if (start.phase != "begin" || start.source != caster || start.root != root ||
            start.impact != impact || time - start.time > launchWindow) continue;
        bool requested = false;
        for (const auto& event : launches) {
            if (event.time > time) break;
            if (event.sequence <= start.sequence || event.source != caster || event.launcher != start.launcher ||
                event.root != root || event.impact != impact) continue;
            // Ending the launcher stops requests. Its in-flight projectiles
            // can still land, so it stays eligible within the launch window.
            if (event.phase != "shot_request") break;
            requested = true;
        }
        if (!requested) continue;
        if (candidate) {
            candidate = nullptr;
            break;
        }
        candidate = &start;
    }
    if (!candidate || !Near(row.value("related_attack_time", time), candidate->time, 350)) {
        for (const auto* key : {"related_attack_seq", "related_attack_time", "related_attack_target", "related_action_text", "chain_evidence"}) {
            row.erase(key);
        }
    }
    if (!candidate) return;
    row["launcher_ref"] = candidate->launcher;
    row["launcher_hint_seq"] = candidate->sequence;
    row["chain_evidence"] = "script_unique_launcher";
}

void FollowerEvidence::Resolve(Json& row) const
{
    if (row.value("kind", std::string{}) == "script_resource") {
        const auto seq = row.at("seq").get<std::uint64_t>();
        const auto hint = std::ranges::find_if(hints, [&](const auto& candidate) { return candidate.value.sequence == seq; });
        if (hint == hints.end()) return;
        const auto* change = ChangeFor(*hint);
        if (!change || HintFor(*change) != &*hint) {
            row["match_status"] = std::ranges::any_of(changes, [&](const auto& candidate) { return Matches(*hint, candidate); })
                ? "ambiguous" : "unmatched";
        } else {
            const bool conflict = change->conflict || (change->source && change->source != hint->source) ||
                (change->engineSource && change->engineSource != hint->source);
            row["match_status"] = conflict ? "native_conflict" : change->direct ? "matched" : "native_settlement";
            row["settlement_seq"] = change->value.sequence;
        }
        return;
    }
    if (row.at("type") != "settlement") return;
    LinkLaunch(row);
    if (hints.empty() || row.value("channel", std::string{}) != "actor_value") return;
    const auto seq = row.at("seq").get<std::uint64_t>();
    const auto change = std::ranges::find_if(changes, [&](const auto& candidate) { return candidate.value.sequence == seq; });
    if (change == changes.end()) return;
    const auto* hint = HintFor(*change);
    if (!hint || change->conflict || ChangeFor(*hint) != &*change || (change->source && change->source != hint->source) ||
        (change->engineSource && change->engineSource != hint->source)) return;
    const bool explicitWrite = !hint->cause.empty();
    if (explicitWrite && row.value("cause", std::string{}) != "unknown") return;
    row["source"] = hint->source;
    if (!change->source) row["source_evidence"] = explicitWrite ? "external_resource_match" : "script_resource_match";
    row["source_hint_seq"] = hint->value.sequence;
    row["spell"] = hint->spell;
    if (explicitWrite) {
        row["effect"] = hint->listener;
    } else {
        row["script_skill"] = hint->skill;
        row["script_listener_effect"] = hint->listener;
    }
    row["skill_text"] = row["ability_text"] = hint->text;
    row["skill"] = row["ability"] = Locales().Resolve(hint->text);
    const bool health = change->value.av == "health";
    row["cause"] = explicitWrite ? hint->cause : health ? "heal" : change->value.delta < 0 ? "drain" : "restore";
    row["periodic"] = explicitWrite ? hint->periodic : hint->skill == "marcus_healing_hands_self";
    if (explicitWrite && health && row.value("maximum", 0.0) > 0 &&
        Close(change->value.after, row.at("maximum").get<double>(), providerTolerance)) {
        row["excess"] = std::max(0.0, row.value("requested", change->value.delta) - change->value.delta);
    }
    row["relation"] = hint->source != change->value.target && change->value.delta < 0 ? "hostile" : "known_actor";
    for (const auto* key : {"candidate_source", "candidate_spell", "candidate_spell_name", "candidate_hint_seq"}) row.erase(key);
}

void FollowerEvidence::Flush(Time now, const std::function<void(Json&)>& emit, bool complete, bool reliable)
{
    while (!pending.empty()) {
        auto& first = pending.front();
        const auto time = first.time;
        if (!complete && (time > now || now - time <= first.window)) break;
        const bool passive = first.passive;
        auto entry = std::move(first.row);
        pending.pop_front();
        if (passive) {
            emit(entry);
            continue;
        }
        if (reliable) {
            applications.Resolve(entry);
            weapons.Resolve(entry);
            Resolve(entry);
        }
        else if (entry.value("kind", std::string{}) == "script_resource") entry["match_status"] = "capture_gap";
        else if (entry.value("hit_binding",std::string{}) == "native_write") weapons.Resolve(entry);
        else { entry.erase("weapon_candidate"); entry.erase("application_candidate"); }
        emit(entry);
    }
    const auto earliest = pending.empty() ? now : pending.front().time;
    applications.Prune(earliest);
    weapons.Prune(earliest);
    const auto expired = [earliest](Time time, Time window) { return earliest > time && earliest - time > window; };
    while (!changes.empty() && expired(changes.front().value.time, 2 * matchWindow)) changes.pop_front();
    while (!hints.empty() && expired(hints.front().value.time, 2 * matchWindow)) hints.pop_front();
    while (!launches.empty() && expired(launches.front().time, launchWindow)) launches.pop_front();
}

void FollowerEvidence::Clear()
{
    applications = {};
    weapons = {};
    pending.clear();
    changes.clear();
    hints.clear();
    launches.clear();
    scriptLaunchers.clear();
}
}
