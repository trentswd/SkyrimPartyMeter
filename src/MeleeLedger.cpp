// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#include "MeleeLedger.h"

#include <algorithm>
#include <string_view>

namespace party {
namespace {
constexpr MeleeLedger::Tick lead = 65, releaseTail = 210, earlyTail = 430;
constexpr MeleeLedger::Tick lookAhead = 360;

unsigned Hand(std::string_view hand)
{
    return hand == "left" ? 1 : hand == "right" ? 2 : 0;
}

std::string_view HandName(unsigned hand)
{
    return hand == 1 ? "left" : hand == 2 ? "right" : "unknown";
}
}

void MeleeLedger::Attempt(const Json& row, ActorId credit)
{
    const auto at = row.at("t").get<Tick>();
    auto& punch = streams[row.at("source").get<ActorId>()].punches.emplace_back();
    punch.row = row;
    punch.row["type"] = "melee_punch";
    punch.row["credit_source"] = credit;
    punch.uncertain = gapUntil && at <= gapUntil;
    if (row.value("released", false)) punch.release = at;
}

void MeleeLedger::Release(const Json& row)
{
    const auto found = streams.find(row.at("source").get<ActorId>());
    if (found == streams.end()) return;
    const auto match = std::ranges::find_if(found->second.punches, [&](const Punch& punch) {
        return punch.row.at("seq") == row.at("attempt_seq");
    });
    if (match == found->second.punches.end()) return;
    const auto evidence = row.value("release_evidence", "weapon_swing");
    const auto hand = Hand(row.value("attack_hand", "unknown"));
    const auto currentHand = Hand(match->row.value("attack_hand", "unknown"));
    if (hand && currentHand && hand != currentHand) return;
    if (match->release && (evidence == "HitFrame" || match->row.value("release_evidence", "") != "HitFrame")) return;
    match->release = row.at("t").get<Tick>();
    if (hand) match->row["attack_hand"] = HandName(hand);
    match->row["release_seq"] = row.at("seq");
    match->row["release_evidence"] = evidence;
}

void MeleeLedger::End(const Json& row)
{
    const auto found = streams.find(row.at("source").get<ActorId>());
    if (found == streams.end()) return;
    for (auto& punch : found->second.punches) {
        if (punch.row.at("seq") != row.at("attempt_seq") || !punch.row.contains("onset_event") || punch.end) continue;
        const auto at = row.at("t").get<Tick>();
        const auto start = punch.row.at("t").get<Tick>();
        if (at < start || at - punch.row.value("onset_t", start) > 1200) return;
        punch.end = at;
        punch.row["end_t"] = at;
        punch.row["end_seq"] = row.at("seq");
        return;
    }
}

void MeleeLedger::Observe(const Json& row, ActorId credit, bool contact)
{
    auto& stream = streams[row.at("source").get<ActorId>()];
    const auto at = row.at("t").get<Tick>();
    stream.collisions.push_back({at, row.at("seq").get<Tick>(), row.at("target").get<ActorId>(),
        row.value("combat_target", 0u), credit, contact ? 0 : -row.at("delta").get<double>(),
        row.value("victim_distance", -1.0), Hand(row.value("hit_hand", "")), contact, row.value("blocked", false),
        gapUntil && at <= gapUntil, row.value("attack_event", std::string{})});
}

void MeleeLedger::Gap(Tick time)
{
    gapUntil = time + earlyTail + lookAhead;
    for (auto& [actor, stream] : streams) {
        for (auto& punch : stream.punches) punch.uncertain = true;
        for (auto& collision : stream.collisions) collision.gap = true;
    }
}

void MeleeLedger::Bind(Punch& punch, const Collision& collision, const char* evidence)
{
    auto [it, inserted] = punch.victims.try_emplace(collision.target);
    auto& victim = it->second;
    if (inserted) {
        victim = {{"target", collision.target}, {"blocked", false}, {"damage", 0.0}, {"damage_writes", 0}};
        if (collision.distance >= 0) victim["distance"] = collision.distance;
    }
    if (collision.blocked) victim["blocked"] = true;
    if (evidence) victim["binding_evidence"] = evidence;
    if (collision.contact) {
        if (!victim.contains("contact_seq")) victim["contact_seq"] = collision.seq;
    } else {
        if (!victim.contains("write_seq")) victim["write_seq"] = collision.seq;
        victim["damage"] = victim.at("damage").get<double>() + collision.damage;
        victim["damage_writes"] = victim.at("damage_writes").get<unsigned>() + 1;
    }
    punch.hands |= collision.hand;
}

void MeleeLedger::Resolve(ActorId actor, ActorStream& stream, const Collision& collision, std::vector<Json>& ready)
{
    std::vector<Punch*> candidates, timingConflicts;
    Punch* late{};
    for (auto& punch : stream.punches) {
        const auto start = punch.row.at("t").get<Tick>();
        const auto anchor = punch.release.value_or(start);
        const auto tail = punch.release ? releaseTail : earlyTail;
        const bool enclosed = punch.release && punch.end && collision.at > anchor + releaseTail &&
            collision.at <= std::min(*punch.end, anchor + earlyTail) && !collision.attack.empty() &&
            punch.row.value("onset_event", std::string{}) == collision.attack;
        if (!enclosed && (collision.at + lead < anchor || collision.at > anchor + tail)) {
            if (punch.release && collision.at + lead >= start && collision.at <= start + earlyTail)
                timingConflicts.push_back(&punch);
            continue;
        }
        const auto hand = Hand(punch.row.value("attack_hand", ""));
        if (hand && collision.hand && hand != collision.hand) timingConflicts.push_back(&punch);
        else {
            candidates.push_back(&punch);
            if (enclosed) late = &punch;
        }
    }
    if (!collision.gap && !candidates.empty()) {
        if (candidates.size() == 1 && (!late || timingConflicts.empty())) {
            Bind(*candidates.front(), collision, late ? "closed_animation_phase" : nullptr);
            return;
        }
        // An older pre-hit marker is weaker evidence than a confirmed release
        // of the succeeding punch. Keep collisions between confirmed releases ambiguous.
        const auto released = std::ranges::find_if(candidates, [](const Punch* punch) { return punch->release.has_value(); });
        if (released != candidates.end() && *(*released)->release <= collision.at) {
            auto* confirmed = *released;
            const auto start = confirmed->row.at("t").get<Tick>();
            const bool olderPreHits = std::ranges::all_of(candidates, [&](const Punch* other) {
                return other == confirmed || (!other->release && other->row.at("t").get<Tick>() < start);
            });
            if (olderPreHits && !late) {
                Bind(*confirmed, collision, "confirmed_release_over_earlier_pre_hit");
                return;
            }
        }
    }
    if (late) candidates.insert(candidates.end(), timingConflicts.begin(), timingConflicts.end());
    auto& competing = candidates.empty() ? timingConflicts : candidates;
    auto sequences = Json::array();
    for (auto* punch : competing) {
        punch->uncertain = true;
        sequences.push_back(punch->row.at("seq"));
    }
    Json row{{"type", "melee_unassigned"}, {"source", actor}, {"credit_source", collision.credit},
        {"t", collision.at}, {"seq", collision.seq}, {"target", collision.target}, {"aim", collision.aim},
        {"hit_hand", HandName(collision.hand)}, {"kind", collision.contact ? "contact" : "write"}, {"damage", collision.damage},
        {"blocked", collision.blocked}, {"candidate_punches", std::move(sequences)},
        {"reason", collision.gap ? "capture_gap" :
            candidates.size() > 1 ? "overlap" : competing.empty() ? "no_attempt" : "marker_conflict"}};
    if (!collision.attack.empty()) row["attack_event"] = collision.attack;
    if (competing.size() == 1 && competing.front()->release && collision.at >= *competing.front()->release)
        row["release_offset_ms"] = collision.at - *competing.front()->release;
    ready.push_back(std::move(row));
}

std::vector<MeleeLedger::Json> MeleeLedger::Drain(Tick now, bool finish)
{
    std::vector<Json> ready;
    for (auto it = streams.begin(); it != streams.end();) {
        auto& [actor, stream] = *it;
        while (!stream.collisions.empty()) {
            const auto& collision = stream.collisions.front();
            if (!finish && now <= collision.at + lookAhead) break;
            Resolve(actor, stream, collision, ready);
            stream.collisions.pop_front();
        }
        while (!stream.punches.empty()) {
            auto& punch = stream.punches.front();
            const auto earlyEnd = punch.row.at("t").get<Tick>() + earlyTail;
            const auto lateTail = punch.row.contains("onset_event") ? earlyTail : releaseTail;
            const auto deadline = punch.release ? std::max(*punch.release + lateTail, earlyEnd) : earlyEnd;
            const bool elapsed = now > deadline + lookAhead;
            // Leave room for a late pairing of a pre-hit marker with its release.
            if (!finish && !elapsed) break;
            auto victims = Json::array();
            bool damage = false, blocked = false;
            for (auto& [target, victim] : punch.victims) {
                damage |= victim.at("damage").get<double>() > 0;
                blocked |= victim.at("blocked").get<bool>();
                victims.push_back(std::move(victim));
            }
            const char* outcome = "unresolved";
            if (damage) outcome = "damage";
            else if (blocked) outcome = "blocked";
            else if (!victims.empty()) outcome = "contact";
            else if (elapsed && punch.release && !punch.uncertain && punch.row.value("contact_coverage", false)) outcome = "miss";
            // This is the completed punch, not the earlier pre-hit snapshot.
            punch.row["released"] = punch.release.has_value();
            if (punch.release) punch.row["release_t"] = *punch.release;
            if (Hand(punch.row.value("attack_hand", "")) == 0 && (punch.hands == 1 || punch.hands == 2)) {
                punch.row["attack_hand"] = HandName(punch.hands);
                punch.row["hand_evidence"] = "hit_data";
            }
            punch.row["victims"] = std::move(victims);
            punch.row["result"] = outcome;
            punch.row["blocked"] = blocked;
            if (punch.uncertain) punch.row["incomplete"] = true;
            ready.push_back(std::move(punch.row));
            stream.punches.pop_front();
        }
        if (stream.punches.empty() && stream.collisions.empty()) it = streams.erase(it);
        else ++it;
    }
    if (finish) gapUntil = 0;
    return ready;
}
}
