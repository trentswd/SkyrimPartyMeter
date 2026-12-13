#include "Meter.h"
#include "Localization.h"
#include "ResourceWriter.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <type_traits>
#include <utility>

namespace party {
namespace {
constexpr std::array resourceNames{"health", "magicka", "stamina"};

Actor ReadActor(const Json& value)
{
    return { value.at("id").get<Id>(), value.value("name", std::string{}), value.value("owner", 0u),
        value.value("level", 0u), value.value("max_health", 0.0), value.value("boss", false),
        value.value("runtime_id", 0u) };
}

Json WriteActor(const Actor& actor)
{
    Json result = { {"id", actor.id}, {"name", actor.name}, {"owner", actor.owner}, {"level", actor.level},
        {"max_health", actor.maxHealth}, {"boss", actor.boss} };
    if (actor.runtimeId) result["runtime_id"] = actor.runtimeId;
    return result;
}

Json ActorText(const Actor& actor)
{
    if (!actor.name.empty()) return actor.name;
    return TextRef("combat.actor.unnamed", {actor.RuntimeId()});
}

// A bare AV debit proves a loss of Health, but supplies no hit, actor or effect.
bool IsUnverifiedHealthDebit(const Json& row)
{
    return row.at("av") == "health" && row.at("delta").get<double>() < 0 &&
        row.value("cause", std::string{}) == "unknown" && BareHealthChange(row);
}

bool UnboundZero(const Json& row)
{
    const auto hp = row.value("before", 0.0);
    return hp > 0 && row.value("after", 1.0) == 0 && std::abs(row.value("delta", 0.0) + hp) < .001 &&
        std::abs(row.value("requested", 0.0) + hp) < .001 && row.value("excess", 0.0) == 0 &&
        row.value("channel", std::string{}) == "health" &&
        row.value("measurement", std::string{}) == "native_health_write_delta" &&
        row.value("cause", std::string{}) == "unknown" && !row.value("native_source_conflict", false) &&
        !row.value("source", 0u) && !row.value("engine_source", 0u) && !row.value("health_write_source", 0u) &&
        !row.value("hit_seq", 0u) && !row.value("spell", 0u) && !row.value("effect", 0u) &&
        !row.value("weapon", 0u) && !row.value("instance", 0u) && !row.contains("hit_binding") &&
        !row.value("projectile", 0u) && !row.value("trigger_seq", std::uint64_t{}) &&
        !row.value("source_hint_seq", std::uint64_t{}) && !row.contains("resource_write_module") &&
        row.value("relation", std::string{}) != "hostile";
}

std::string SkillKey(const Json& event)
{
    if (const auto group = event.value("group_effect", 0u)) return "effect/" + std::to_string(group);
    const auto spell = event.value("spell", 0u);
    const auto effect = event.value("effect", 0u);
    const auto weapon = event.value("weapon", 0u);
    const auto prefix = std::to_string(spell) + '/' + std::to_string(effect) + '/' + std::to_string(weapon) + '/';
    if (spell || effect) return prefix;
    const auto nameText = event.value("skill_text", Json{});
    const auto actionText = event.value("action_text", Json{});
    const auto skillName = nameText.is_object() ? nameText.dump() : event.value("skill", std::string{});
    const auto action = actionText.is_object() ? actionText.dump() : event.value("action", std::string{});
    const auto actionId = event.value("action_id", 0u);
    return prefix + std::to_string(actionId) + '/' + action + '/' + skillName;
}

void SkillTotal(Member& member, const Json& event, std::string_view category, const std::string& identity, double amount,
    PeriodicLedger& ledger, const PeriodicLedger::Change& update)
{
    const auto key = std::string(category) + '/' + identity;
    auto& skill = member.skills[key];
    // Repeated ticks normally share the same label. Keep one copy per skill
    // and add recipient context only when displaying or saving a summary.
    if (const auto name = event.find("skill"); name != event.end())
        skill.name = name->get_ref<const std::string&>();
    else skill.name.clear();
    if (const auto text = event.find("skill_text"); text != event.end()) {
        if (skill.nameText != *text) skill.nameText = *text;
    } else skill.nameText = nullptr;
    if (skill.name.empty() && skill.nameText.is_null()) skill.nameText = TextRef("combat.skill.unknown");
    if (category == "healing" || category == "received") {
        const auto source = event.value("source", Id{});
        skill.recipients |= !source ? 3u : source == event.at("target").get<Id>() ? 1u : 2u;
    }
    skill.total += amount;
    if (update.run) {
        skill.applications += update.first;
        skill.durationMs += update.added;
        skill.minimum = ledger.Minimum(member.actor.id, key, update);
        amount = update.total;
    } else if (!skill.minimum || amount < *skill.minimum) skill.minimum = amount;
    if (amount > skill.maximum) {
        skill.maximum = amount;
        skill.maximumName = event.value("ability", std::string{});
        skill.maximumNameText = event.value("ability_text", Json{});
        if (skill.maximumName.empty() && !event.value("spell", 0u) && !event.value("effect", 0u)) {
            skill.maximumName = event.value("action", std::string{});
            if (skill.maximumNameText.is_null()) skill.maximumNameText = event.value("action_text", Json{});
        }
        if (skill.maximumName.empty() && skill.maximumNameText.is_null()) {
            skill.maximumName = skill.name;
            skill.maximumNameText = skill.nameText;
        }
    }
    if ((category == "damage" || category == "taken") &&
        event.value("hit_binding", std::string{}) == "native_write" && event.contains("critical")) {
        ++skill.physicalHits;
        skill.criticalHits += event.at("critical").get<bool>();
    }
    if (update.run) return;
    if (event.value("periodic", false)) ++skill.ticks;
    else ++skill.hits;
}

}

PeriodicLedger::Change PeriodicLedger::Observe(const Json& row, Id source, Id target, Id from, Id to, double amount)
{
    if (!row.value("periodic", false) || row.value("channel", std::string{}) != "effect" ||
        row.contains("script_skill") || row.value("source_hint_seq", std::uint64_t{}) ||
        row.value("native_source_conflict", false)) return {};
    const auto effect = row.value("effect", Id{});
    const auto instance = row.value("instance", 0u);
    const auto generation = row.value("effect_generation", std::uint64_t{});
    if (!effect || (!instance && !generation)) return {};
    const auto time = row.at("t").get<Time>();
    const auto stamp = row.value("effect_age_ms", time);
    const auto seq = row.at("seq").get<std::uint64_t>();
    // Absorb can have the same caster and recipient but different holders.
    const bool heal = row.value("cause", std::string{}) == "heal";
    auto& state = runs[{source, target, from, to, row.value("effect_holder", target), row.value("spell", Id{}),
        effect, instance, instance ? 0 : generation, heal ? 1u : 0u}];
    // The first value write may precede the application notification.
    // Concentration effects can restart elapsedSeconds several times within
    // one application. Only bridge a reset with the same witnessed generation.
    const bool reset = stamp < state.lastAge;
    const bool first = !state.run || (reset && !(instance && generation && generation == state.generation)) ||
        (generation && state.generation && generation != state.generation);
    if (first) state = {generation, seq, stamp, time};
    if (generation) state.generation = generation;
    const Time added = first ? 0 : reset ? time - std::min(time, state.lastTime) : stamp - state.lastAge;
    state.span += added;
    const Change change{state.run, state.span, added, state.total, state.total + amount, first};
    state.total = change.total;
    state.lastAge = stamp;
    state.lastTime = time;
    return change;
}

double PeriodicLedger::Minimum(Id member, const std::string& key, const Change& update)
{
    // Replace the previous partial total, including when several layers are tied.
    auto& amounts = totals[member][key];
    if (!update.first) {
        if (auto it = amounts.find(update.previous); it != amounts.end()) {
            auto item = amounts.extract(it);
            item.value() = update.total;
            amounts.insert(std::move(item));
            return *amounts.begin();
        }
    }
    amounts.insert(update.total);
    return *amounts.begin();
}

Json Skill::DisplayText() const
{
    if (recipients != 1u && recipients != 2u) return nameText;
    const auto label = nameText.is_null() ? Json(name) : nameText;
    return recipients == 1u ? TextRef("combat.skill.heal_self", {label}) :
        TextRef("combat.skill.heal_other", {label});
}

void OrderDetails(std::vector<Json>& rows, bool outOfOrder)
{
    if (outOfOrder || std::ranges::any_of(rows, [](const Json& row) { return row.contains("opening_recovered"); }))
        std::ranges::stable_sort(rows, {}, [](const Json& row) { return row.value("seq", std::uint64_t{}); });
}

Member::BoundHits Member::BoundDamageHits() const
{
    BoundHits result;
    for (const auto& [key, skill] : skills) {
        if (!key.starts_with("damage/")) continue;
        result.hits += skill.physicalHits;
        result.critical += skill.criticalHits;
    }
    return result;
}

Json Encounter::Report(bool detail) const
{
    Json memberRows = Json::array(), enemyRows = Json::array();
    for (const auto& [memberId, member] : members) {
        Json skills = Json::array();
        for (const auto& [key, skill] : member.skills) {
            auto label = skill.DisplayText();
            const auto display = Locales().Resolve(label, skill.name);
            skills.push_back({{"key", key}, {"name", display},
                {"name_text", std::move(label)}, {"total", skill.total}, {"max", skill.maximum},
                {"max_name", Locales().Resolve(skill.maximumNameText, skill.maximumName)},
                {"max_name_text", skill.maximumNameText}, {"hits", skill.hits}, {"ticks", skill.ticks},
                {"physical_hits",skill.physicalHits},{"critical_hits",skill.criticalHits}});
            if (skill.minimum) skills.back()["min"] = *skill.minimum;
            if (skill.applications) {
                skills.back()["applications"] = skill.applications;
                skills.back()["duration_ms"] = skill.durationMs;
            }
        }
        const auto bound = member.BoundDamageHits();
        memberRows.push_back({{"actor", WriteActor(member.actor)}, {"damage", member.damage}, {"taken", member.taken},
            {"healing", member.healing}, {"received", member.received}, {"overkill", member.overkill},
            {"overheal", member.overheal}, {"friendly", member.friendly}, {"unknown_loss", member.unknownLoss},
            {"unknown_gain", member.unknownGain}, {"skills", std::move(skills)}, {"resources", member.resources},
            {"contacts", member.contacts}, {"critical", member.critical}, {"blocked", member.blocked}, {"sneak", member.sneak},
            {"bound_hits", bound.hits}, {"bound_critical", bound.critical},
            {"swings",member.swings},{"releases",member.releases},
            {"resisted_physical",member.resistedPhysical},{"resisted_typed",member.resistedTyped},{"reflected",member.reflected},
            {"damage_by_target", member.damageByTarget}, {"taken_by_source",member.takenBySource},
            {"healing_by_target",member.healingByTarget},{"received_by_source",member.receivedBySource},{"timeline", member.timeline}, {"active_seconds", member.activeSeconds},
            {"peak_second", member.peakSecond}});
        if (member.selfDamage) memberRows.back()["self_damage"] = member.selfDamage;
        if (!member.melee.empty()) memberRows.back()["melee"] = member.melee;
        if (!member.unknownWriters.empty()) memberRows.back()["unknown_writers"] = member.unknownWriters;
        if (!member.verifiedWriters.empty()) memberRows.back()["verified_writers"] = member.verifiedWriters;
        if (!member.writerMethods.empty()) memberRows.back()["writer_methods"] = member.writerMethods;
    }
    for (const auto& [enemyId, actor] : enemies) enemyRows.push_back(WriteActor(actor));
    Json report{{"id", id}, {"title", Title()}, {"title_text", TitleText()}, {"start_ms", start}, {"end_ms", end},
        {"reason", reason}, {"members", std::move(memberRows)}, {"enemies", std::move(enemyRows)}};
    if (lastEffectiveHeal > end) report["healing_end_ms"] = lastEffectiveHeal;
    if (recoveryClosed) report["recovery_cutoff_ms"] = end;
    if (zeroSeen) {
        report["summon_zeros"] = {{"seen",zeroSeen},{"outside_party",zeroOutside},
            {"in_scope",zeroSeen-zeroOutside},{"in_detail",zeroDetailed}};
        if (!excludedZeros.empty()) report["summon_zeros"]["outside_samples"] = excludedZeros;
    }
    if (!splitEvidence.is_null()) report["split_evidence"] = splitEvidence;
    report["deaths"] = deaths;
    report["unknown_enemy_damage"] = unknownEnemyDamage;
    report["other_actors"] = Json::array();
    for (const auto& [actorId, actor] : otherActors) report["other_actors"].push_back(WriteActor(actor));
    if (disputedDamage > 0) report["disputed_damage"] = disputedDamage;
    if (detail) {
        auto ordered = events;
        OrderDetails(ordered);
        report["events"] = std::move(ordered);
        report["reconciliation"] = reconciliation;
        if (!meleeDetails.empty()) {
            auto orderedMelee = meleeDetails;
            OrderDetails(orderedMelee, true);
            report["melee_details"] = std::move(orderedMelee);
        }
    }
    return report;
}

Encounter Encounter::FromSummary(const Json& report)
{
    Encounter result;
    result.id = report.at("id").get<unsigned>();
    result.start = report.at("start_ms").get<Time>();
    result.end = report.at("end_ms").get<Time>();
    result.lastEffectiveHeal = report.value("healing_end_ms", Time{});
    result.recoveryClosed = report.contains("recovery_cutoff_ms");
    result.reason = report.at("reason").get<std::string>();
    result.splitEvidence = report.value("split_evidence", Json{});
    result.unknownEnemyDamage = report.value("unknown_enemy_damage",decltype(result.unknownEnemyDamage){});
    for (const auto& row : report.value("other_actors",Json::array())) {
        const auto actor = ReadActor(row);
        result.otherActors.emplace(actor.id,actor);
    }
    result.deaths = report.value("deaths", std::vector<Json>{});
    if (const auto zeros = report.find("summon_zeros"); zeros != report.end()) {
        result.zeroSeen = zeros->value("seen", 0u);
        result.zeroOutside = zeros->value("outside_party", 0u);
        result.zeroDetailed = zeros->value("in_detail", 0u);
        result.excludedZeros = zeros->value("outside_samples", std::vector<Json>{});
    }
    result.disputedDamage = report.value("disputed_damage", 0.0);
    for (const auto& value : report.at("enemies")) {
        auto actor = ReadActor(value);
        result.enemies.emplace(actor.id, std::move(actor));
    }
    for (const auto& value : report.at("members")) {
        Member member{.actor = ReadActor(value.at("actor")), .damage = value.at("damage").get<double>(),
            .taken = value.at("taken").get<double>(), .healing = value.at("healing").get<double>(),
            .received = value.at("received").get<double>(), .overkill = value.at("overkill").get<double>(),
            .overheal = value.at("overheal").get<double>(), .friendly = value.at("friendly").get<double>(),
            .unknownLoss = value.at("unknown_loss").get<double>(), .unknownGain = value.at("unknown_gain").get<double>()};
        member.selfDamage = value.value("self_damage", 0.0);
        member.swings = value.value("swings",0u);
        member.releases = value.value("releases",0u);
        member.melee = value.value("melee", decltype(member.melee){});
        member.contacts = value.value("contacts", 0u);
        member.critical = value.value("critical", 0u);
        member.blocked = value.value("blocked", 0u);
        member.sneak = value.value("sneak", 0u);
        member.resistedPhysical = value.value("resisted_physical",0.0);
        member.resistedTyped = value.value("resisted_typed",0.0);
        member.reflected = value.value("reflected",0.0);
        member.damageByTarget = value.value("damage_by_target", decltype(member.damageByTarget){});
        member.timeline = value.value("timeline", decltype(member.timeline){});
        member.takenBySource = value.value("taken_by_source", decltype(member.takenBySource){});
        member.healingByTarget = value.value("healing_by_target", decltype(member.healingByTarget){});
        member.receivedBySource = value.value("received_by_source", decltype(member.receivedBySource){});
        member.activeSeconds = value.value("active_seconds", 0u);
        member.peakSecond = value.value("peak_second", 0.0);
        member.resources = value.at("resources").get<decltype(member.resources)>();
        member.unknownWriters = value.value("unknown_writers", decltype(member.unknownWriters){});
        member.verifiedWriters = value.value("verified_writers", Member::Writers{});
        member.writerMethods = value.value("writer_methods", decltype(member.writerMethods){});
        for (const auto& row : value.at("skills")) {
            member.skills.emplace(row.at("key").get<std::string>(), Skill{
                row.at("name").get<std::string>(), row.at("max_name").get<std::string>(),
                row.at("name_text"), row.at("max_name_text"), row.at("total").get<double>(),
                row.at("max").get<double>(), row.at("hits").get<unsigned>(), row.at("ticks").get<unsigned>(),
                row.value("physical_hits",0u), row.value("critical_hits",0u),
                row.contains("min") && row.at("min").is_number() ?
                    std::optional{row.at("min").get<double>()} : std::nullopt,
                0u, row.value("applications", 0u), row.value("duration_ms", Time{})});
        }
        result.members.emplace(member.actor.id, std::move(member));
    }
    return result;
}

std::string Encounter::Title() const
{
    return Locales().Resolve(TitleText());
}

double Encounter::RateSeconds(bool healing) const
{
    const auto rateEnd = healing ? std::max(lastEffectiveHeal, end) : end;
    return static_cast<double>(std::max(start, rateEnd) - start) / 1000.0;
}

Json Encounter::TitleText() const
{
    if (enemies.empty()) return TextRef("combat.encounter.unknown");
    const auto strongest = std::ranges::max_element(enemies, {}, [](const auto& item) {
        const auto& actor = item.second;
        return std::tuple(actor.boss, actor.level, actor.maxHealth, UINT32_MAX - actor.id);
    });
    auto actor = ActorText(strongest->second);
    if (enemies.size() > 1) return TextRef("combat.encounter.multiple", {actor});
    return actor;
}

Member& Meter::EnsureMember(const Actor& actor, bool refresh)
{
    auto [it, added] = current->members.try_emplace(actor.id);
    auto& member = it->second;
    if (added) member.melee.emplace("attempts", 0u);
    if (added || refresh) member.actor = actor;
    return member;
}

void Meter::Engage()
{
    if (current) return;
    current.emplace();
    current->id = nextId++;
    current->start = now;
    current->end = now;
    lastHostile = now;
    for (const auto& [id, actor] : roster) EnsureMember(actor);
}

namespace {
template<class Map>
void Remember(Map& shadow, const Map& live, const typename Map::key_type& key)
{
    if (shadow.contains(key)) return;
    const auto it = live.find(key);
    if (it != live.end()) shadow.emplace(key, it->second);
    else shadow.try_emplace(key);
}

template<class Map>
void SwapTouched(Map& shadow, Map& live)
{
    for (auto& [key, value] : shadow) {
        auto& slot = live[key];
        std::swap(slot, value);
        if constexpr (std::is_same_v<typename Map::mapped_type, Skill>) {
            if (!slot.Count()) live.erase(key);
        } else if constexpr (std::is_same_v<typename Map::mapped_type, double>) {
            if (slot == 0) live.erase(key);
        } else if (slot.empty()) live.erase(key);
    }
}

void SwapRecovery(Member& state, Member& m)
{
    std::swap(state.healing, m.healing);
    std::swap(state.received, m.received);
    std::swap(state.overheal, m.overheal);
    std::swap(state.unknownGain, m.unknownGain);
    SwapTouched(state.healingByTarget, m.healingByTarget);
    SwapTouched(state.receivedBySource, m.receivedBySource);
    SwapTouched(state.skills, m.skills);
    SwapTouched(state.resources, m.resources);
    SwapTouched(state.unknownWriters, m.unknownWriters);
    SwapTouched(state.verifiedWriters, m.verifiedWriters);
    SwapTouched(state.writerMethods, m.writerMethods);
}
}

void Meter::SyncRecovery(bool hide)
{
    const bool confirmed = recoveryAnchor < current->end;
    if (confirmed) hide = false;
    if (recoveryHidden != hide) {
        for (auto& [id, state] : recovery) {
            auto it = current->members.find(id);
            if (it != current->members.end()) SwapRecovery(state, it->second);
        }
    }
    recoveryHidden = hide;
    current->recoveryClosed = hide;
    if (hide) current->lastEffectiveHeal = std::min(current->end, current->lastEffectiveHeal);
    if (confirmed) {
        recovery.clear();
        beforeRecovery.clear();
        recoveryAnchor = current->end;
    }
}

Member& Meter::TrackRecovery(Member& member)
{
    auto [it, added] = recovery.try_emplace(member.actor.id);
    auto& state = it->second;
    if (added) {
        state.actor.id = member.actor.id;
        state.healing = member.healing;
        state.received = member.received;
        state.overheal = member.overheal;
        state.unknownGain = member.unknownGain;
    }
    return state;
}

void Meter::Finish(std::string reason)
{
    periodic = {};
    if (reason != "quiet") {
        opening.clear();
        openingContacts.clear();
        // A quiet split can occur inside Sample after the next roster arrived.
        // Summon identity belongs to the live reference, not to a fight. Reuse
        // and load boundaries independently invalidate these proofs.
        observedSummons.clear();
        summonOwnerHandles.clear();
        summonTimers.clear();
    }
    casterHandles.clear();
    bleedout.clear();
    resourceSamples.clear();
    lethalAt.clear();
    summonEndedAt.clear();
    summonContactAt.clear();
    enemyLastSeen.clear();
    DrainMelee(true);
    if (!current) return;
    if (reason == "quiet") current->end = std::max(lastHostile, current->lastSettlement);
    // A forced boundary while a recent live edge still exists is not a quiet timeout.
    const bool closeRecovery = reason == "quiet" || !engagedUntil || now > engagedUntil;
    SyncRecovery(closeRecovery);
    if (recoveryHidden) {
        for (const auto& [id, original] : beforeRecovery) {
            if (original) current->layers[id] = *original;
            else current->layers.erase(id);
        }
    }
    beforeRecovery.clear();
    recovery.clear();
    recoveryHidden = false;
    recoveryAnchor = 0;
    if (!current->combatEvidence) {
        ++diagnostics["unconfirmed_encounter"];
        current.reset();
        return;
    }
    current->reason = std::move(reason);
    current->recentHealth.clear();
    Restore(std::move(*current));
    current.reset();
}

void Meter::Restore(Encounter encounter)
{
    history.push_back(std::move(encounter));
    if (history.size() > historyLimit) history.erase(history.begin());
}

Encounter* Meter::SavedEncounter(unsigned id)
{
    const auto match = std::ranges::find(history, id, &Encounter::id);
    return match == history.end() ? nullptr : &*match;
}

bool Meter::LargeEngagement() const
{
    return current && current->combatEvidence && current->enemies.size() >= 8;
}

void Meter::CheckResumedEnemies(const auto& enemies)
{
    if (!current || enemies.empty() || enemyLastSeen.empty() || now <= engagedUntil) return;
    const auto gap = now - lastHostile;
    // Entire waves can change between consecutive spawns in a large fight.
    if (gap < (LargeEngagement() ? 2 * differentEnemyGrace : differentEnemyGrace)) return;
    // A long encounter can contain enemies that left the engagement well before the lull.
    unsigned known = 0, recent = 0;
    for (Id id : enemies) {
        const auto it = enemyLastSeen.find(id);
        if (it == enemyLastSeen.end()) continue;
        ++known;
        if (lastHostile - it->second <= differentEnemyGrace) ++recent;
    }
    if (LargeEngagement() && known && known * 2 >= enemies.size()) return;
    if (known && (gap < 2 * differentEnemyGrace || recent * 2 >= enemies.size())) return;
    current->splitEvidence = {{"gap_ms", gap}, {"resuming_enemies", enemies.size()},
        {"previously_seen", known}, {"recently_engaged", recent}};
    Finish("quiet");
}

Id Meter::Credit(Id id) const
{
    std::vector<Id> visited;
    while (id) {
        if (roster.contains(id)) return id;
        const auto found = actors.find(id);
        if (found == actors.end() || !found->second.owner) break;
        if (roster.contains(found->second.owner)) return found->second.owner;
        if (std::ranges::find(visited, id) != visited.end()) break;
        visited.push_back(id);
        id = found->second.owner;
    }
    return 0;
}

void Meter::AddEnemy(Id id)
{
    if (!id || Credit(id)) return;
    enemyLastSeen[id] = now;
    if (current->enemies.contains(id)) return;
    Actor fallback{};
    fallback.id = id;
    current->enemies.emplace(id, actors.contains(id) ? actors.at(id) : fallback);
    RecoverOpening(id);
    for (auto it = openingContacts.begin(); it != openingContacts.end();) {
        if (it->enemy != id) {
            ++it;
            continue;
        }
        auto& contact = it->record;
        current->start = std::min(current->start, contact.at("t").get<Time>());
        contact["opening_recovered"] = true;
        AccountContact(contact);
        it = openingContacts.erase(it);
    }
}

void Meter::RecoverOpening(Id target, Id opponent)
{
    if (opening.empty()) return;
    const auto credit = Credit(target);
    for (auto it = opening.begin(); it != opening.end();) {
        auto& settled = it->record;
        Id src{}, dst = credit;
        if (it->participant) {
            // Only an exact hostile edge can confirm a deferred scene check.
            // Do not transfer a summon's hit if ownership changed meanwhile.
            if (it->participant != target || it->enemy != opponent || it->credit != credit || Credit(opponent)) {
                ++it;
                continue;
            }
            if (settled.at("source") == target) { src = credit; dst = 0; }
            settled["relation"] = "hostile";
            settled["relation_evidence"] = "delayed_hostile_pair";
        } else if (settled.at("target") != target || it->party != (credit != 0)) { ++it; continue; }
        current->start = std::min(current->start, settled.at("t").get<Time>());
        settled["opening_recovered"] = true;
        Account(settled, src, dst);
        it = opening.erase(it);
        ++diagnostics["opening_recovered"];
    }
}

void Meter::QueueOpening(const Json& record, bool party, Id participant, Id enemy, Id credit)
{
    if (opening.size() == 256) { opening.pop_front(); ++diagnostics["opening_overflow"]; }
    opening.push_back({record, party, participant, enemy, credit});
}

Id Meter::ReportId(Id runtime) const
{
    if (runtime < 0xFF000000u || aliases.empty()) return runtime;
    const auto it = aliases.find(runtime);
    return it == aliases.end() ? runtime : it->second;
}

bool Meter::NeedsIdentitySample(Id runtime, Id base, Id handle) const
{
    const auto it = identities.find(runtime);
    return it == identities.end() || it->second.deleted || (base && it->second.base != base) ||
        (handle && it->second.handle != handle);
}

void Meter::EndIdentity(Id key)
{
    if (key < 0xFF000000u) return;
    const auto actor = actors.find(key);
    if (actor == actors.end()) return;
    const auto raw = actor->second.RuntimeId();
    if (ReportId(raw) != key) return;
    if (auto it = identities.find(raw); it != identities.end()) it->second.ended = true;
}

void Meter::ObserveIdentities(const Json& sample)
{
    for (const auto& row : sample.at("actors")) {
        const auto id = row.at("id").get<Id>();
        if (id < 0xFF000000u) continue;
        const auto base = row.value("base_id", 0u), handle = row.value("ref_handle", 0u);
        auto [it, fresh] = identities.try_emplace(id);
        auto& old = it->second;
        const bool summoned = row.value("summoned", false) || row.value("summon_caster", 0u);
        const bool changedHandle = old.handle && handle && old.handle != handle;
        // A refreshed handle or an ordinary resurrection alone is not identity evidence.
        const bool newSummon = old.summoned && old.ended && summoned && changedHandle &&
            row.value("alive", false);
        // Form deletion is stronger evidence than a death or a changed handle.
        // Ignore an unloaded observation until the replacement is actually visible.
        const bool recreated = old.deleted && !row.value("identity_only", false) &&
            row.value("alive", false) && handle && (!old.handle || changedHandle);
        const bool replaced = recreated || newSummon || (old.base && base && old.base != base &&
            (!old.handle || !handle || changedHandle));
        const bool collision = fresh && id > nextAlias && id != 0xFFFFFFFFu;
        if (replaced || collision) {
            const auto prior = ReportId(id);
            while (nextAlias >= 0xFF000000u && (identities.contains(nextAlias) ||
                actors.contains(nextAlias) || (current && current->enemies.contains(nextAlias)))) --nextAlias;
            if (nextAlias < 0xFF000000u) { ++diagnostics["identity_exhausted"]; continue; }
            aliases[id] = nextAlias--;
            if (replaced) {
                bleedout.erase(prior);
                roster.erase(prior);
                engaged.erase(prior);
                enemyLastSeen.erase(prior);
                resourceSamples.erase(prior);
                observedSummons.erase(prior);
                summonOwnerHandles.erase(prior);
                summonTimers.erase(prior);
                summonEndedAt.erase(prior);
                summonContactAt.erase(prior);
                lethalAt.erase(prior);
                ++diagnostics["dynamic_ref_reused"];
            }
            old = {};
        }
        if (base) old.base = base;
        // A partial observation must not consume the handle transition before
        // we can verify that a new live summon occupies the same runtime ID.
        if (handle && !old.deleted && !(old.handle && old.summoned && (row.value("identity_only", false) ||
            (row.contains("alive") && !row.at("alive").get<bool>()))))
            old.handle = handle;
        old.summoned |= summoned;
        if (row.value("alive", false)) old.ended = false;
        else if (row.contains("alive")) old.ended = true;
    }
}

// Translate at the report boundary. Previously checkpointed pages keep their original keys.
const Json& Meter::ResolveActors(const Json& input, Json& storage) const
{
    if (aliases.empty()) return input;
    const auto& kind = input.at("type").get_ref<const std::string&>();
    // Samples and snapshots resolve each ID when read, without copying whole arrays.
    if (kind == "sample" || kind == "snapshot" || kind == "clock" || kind == "diagnostic") return input;
    for (const std::string_view field : {"source","target","combat_target","onset_target","engine_source",
             "health_write_source","other_health_write_source","instance_source","effect_holder","candidate_source"}) {
        const auto it = input.find(field);
        if (it == input.end() || !it->is_number_integer()) continue;
        const auto raw = it->get<Id>(), key = ReportId(raw);
        if (key == raw) continue;
        if (storage.is_null()) storage = input;
        storage.at(field) = key;
        if (field == "source") storage["runtime_source"] = raw;
        if (field == "target") storage["runtime_target"] = raw;
    }
    return storage.is_null() ? input : storage;
}

void Meter::Sample(const Json& record)
{
    const bool partial = record.value("partial", false);
    if (!partial) roster.clear();
    for (const auto& value : record.at("actors")) {
        auto actor = ReadActor(value);
        if (!actor.id) continue;
        if (const auto key = ReportId(actor.id); key != actor.id) {
            actor.runtimeId = actor.id;
            actor.id = key;
        }
        actor.owner = ReportId(actor.owner);
        // ObserveIdentities has already separated reused dynamic IDs. A missing
        // scene says nothing about the last known stats or the actor's death.
        const bool identityOnly = value.value("identity_only", false);
        if (!identityOnly && value.value("bleedout", false)) bleedout[actor.id] = now;
        if (identityOnly) {
            if (const auto old = actors.find(actor.id); old != actors.end()) {
                if (!old->second.name.empty()) actor.name = old->second.name;
                actor.level = old->second.level;
                actor.maxHealth = old->second.maxHealth;
                actor.boss = old->second.boss;
            }
        }
        const auto caster = ReportId(value.value("summon_caster", Id{}));
        const bool summoned = value.value("summoned", false) || (caster && caster != actor.id) ||
            (identityOnly && observedSummons.contains(actor.id));
        const auto command = summoned ? ReportId(value.value("command_owner", Id{})) : Id{};
        const bool conflict = value.value("summon_caster_conflict", false) ||
            (command && (command == actor.id || (actor.owner && actor.owner != command) || (caster && caster != command))) ||
            (caster && (caster == actor.id || (actor.owner && actor.owner != caster)));
        if (conflict) actor.owner = 0;
        else if (caster) actor.owner = caster;
        else if (command) actor.owner = command;
        const auto ended = ReportId(value.value("ended_caster", 0u));
        const auto handle = value.value("ref_handle", Id{});
        // Missing process data during teardown must not erase a witnessed link.
        // A runtime ID alone cannot identify the same summoned actor.
        if (const auto previous = actors.find(actor.id); !actor.owner && !conflict &&
            previous != actors.end() && previous->second.owner) {
            const auto proof = summonOwnerHandles.find(actor.id);
            const bool sameHandle = handle && proof != summonOwnerHandles.end() && proof->second == handle;
            const bool sameEnd = ended && previous->second.owner == ended &&
                (!handle || proof == summonOwnerHandles.end() || sameHandle);
            if (sameEnd || (!ended && sameHandle && (summoned || !value.value("alive", true))))
                actor.owner = previous->second.owner;
        }
        if (actor.owner && summoned && handle && !ended)
            summonOwnerHandles[actor.id] = handle;
        else if (!summonOwnerHandles.empty())
            summonOwnerHandles.erase(actor.id);
        if (summoned && handle && (actor.owner || conflict)) RememberCaster(handle, actor.id, actor.owner);
        if (summoned || observedSummons.contains(actor.id)) {
            if (handle && actor.owner && !conflict && (caster == actor.owner || ended == actor.owner) &&
                value.contains("summon_remaining_ms"))
                summonTimers[actor.id] = {actor.owner, handle, now, value.at("summon_remaining_ms").get<Time>()};
            else if (auto it = summonTimers.find(actor.id); it != summonTimers.end() &&
                (conflict || caster || handle != it->second.handle || actor.owner != it->second.owner))
                summonTimers.erase(it);
        }
        actors.insert_or_assign(actor.id, actor);
        if (summoned) observedSummons.insert(actor.id);
        if (caster || conflict) summonEndedAt.erase(actor.id);
        if (ended && !caster && !conflict && actor.owner == ended && observedSummons.contains(actor.id))
            summonEndedAt.try_emplace(actor.id, now);
        if (actor.owner || conflict || observedSummons.contains(actor.id)) {
            roster.erase(actor.id);
            // An incomplete poll cannot erase the owner of past settlements.
            if (current && actor.owner) {
                const auto it = current->members.find(actor.id);
                if (it != current->members.end() || current->otherActors.contains(actor.id))
                    current->otherActors.insert_or_assign(actor.id, actor);
                if (it != current->members.end()) {
                    // Keep any historical activity from before ownership was established.
                    const Member& m = it->second;
                    if (m.skills.empty() && m.resources.empty() && !m.overkill && !m.contacts &&
                        !m.swings && !m.releases && std::ranges::none_of(m.melee,
                            [](const auto& item) { return item.second != 0; }))
                        current->members.erase(it);
                }
            }
        } else if (value.value("party", false)) {
            roster.insert_or_assign(actor.id, actor);
            if (partial && current) EnsureMember(actor, true);
        }
        if (current) {
            const auto enemy = current->enemies.find(actor.id);
            if (enemy != current->enemies.end()) enemy->second = actor;
        }
    }
    if (partial) return;
    engaged.clear();
    for (const auto& edge : record.at("engaged")) {
        const auto enemy = ReportId(edge.at(1).get<Id>());
        if (enemy && Credit(ReportId(edge.at(0).get<Id>())) && !Credit(enemy)) engaged.insert(enemy);
    }
    CheckResumedEnemies(engaged);
    if (current) {
        for (const auto& [id, actor] : roster) EnsureMember(actor, true);
    }
    if (!engaged.empty()) {
        Engage();
        lastHostile = now;
        engagedUntil = now + 1000;
        current->end = now;
        for (const auto enemy : engaged) AddEnemy(enemy);
        if (!opening.empty()) {
            for (const auto& edge : record.at("engaged")) {
                const auto participant = ReportId(edge.at(0).get<Id>());
                const auto opponent = ReportId(edge.at(1).get<Id>());
                if (Credit(participant) && engaged.contains(opponent)) RecoverOpening(participant, opponent);
            }
        }
    } else {
        engagedUntil = 0;
    }
    if (current) SyncRecovery(engaged.empty());
}

void Meter::Reconcile(const Json& record)
{
    constexpr double tolerance = 0.05;
    constexpr Time maximumInterval = 1000;
    if (!current) return;
    if (now - snapshotTime > maximumInterval) resourceSamples.clear();
    std::map<Id, std::array<ResourceSample, 3>> next;
    for (const auto& actor : record.at("actors")) {
        const auto id = ReportId(actor.at("id").get<Id>());
        if (!current->members.contains(id) && !current->enemies.contains(id)) continue;
        const auto& values = actor.at("values");
        const auto& maxima = actor.at("maxima");
        if (values.size() != resourceNames.size() || maxima.size() != resourceNames.size()) continue;
        const auto [entry, inserted] = next.try_emplace(id);
        if (!inserted) continue;
        const auto old = resourceSamples.find(id);
        for (std::size_t i = 0; i < resourceNames.size(); ++i) {
            const auto value = values.at(i).get<double>(), maximum = maxima.at(i).get<double>();
            entry->second[i] = {value, maximum, 0.0, !std::isfinite(value) || !std::isfinite(maximum)};
            if (old == resourceSamples.end() || entry->second[i].reset) continue;
            const auto& prior = old->second[i];
            if (prior.reset || std::abs(maximum - prior.maximum) > tolerance) continue;
            const auto observed = value - prior.value;
            const auto difference = observed - prior.measured;
            if (std::abs(difference) <= tolerance) continue;
            ++diagnostics["reconciliation_gap"];
            if (current->reconciliation.size() < detailLimit) {
                current->reconciliation.push_back({{"t", now}, {"from_ms", snapshotTime}, {"target", id},
                    {"av", resourceNames[i]}, {"before", prior.value}, {"after", value},
                    {"observed", observed}, {"accounted", prior.measured}, {"difference", difference}});
            } else ++diagnostics["detail_limit"];
        }
    }
    resourceSamples.swap(next);
    snapshotTime = now;
}

void Meter::IngestSettlement(const Json& row)
{
    const bool debit = IsUnverifiedHealthDebit(row);
    const bool writer = row.contains("resource_write_module") || row.contains("resource_method") ||
        row.contains("resource_method_key");
    const auto target = row.at("target").get<Id>();
    const bool zero = current && row.at("av") == "health" && observedSummons.contains(target) && UnboundZero(row);
    if (!debit && !writer && !zero) return Settle(row);
    auto measured = row;
    if (writer) ResolveWriter(measured, debit);
    if (debit) measured["health_change_only"] = true;
    if (zero && row.at("seq").get<std::uint64_t>() > lastSequence) {
        const auto owner = actors.at(target).owner;
        const auto recent = [&](const auto& times, Id id) {
            const auto it = times.find(id);
            return it != times.end() && now >= it->second && now - it->second <= 250;
        };
        const bool ended = recent(summonEndedAt, target);
        const bool ownerDown = owner && recent(lethalAt, owner);
        const bool contact = recent(summonContactAt, target);
        // One roster interval plus scheduling slack. A timer is supporting
        // evidence only: time scaling and forced dispels can look identical.
        bool nearExpiry = false;
        if (auto it = summonTimers.find(target); it != summonTimers.end()) {
            const auto timer = it->second;
            summonTimers.erase(it);
            if (owner && owner == timer.owner && now >= timer.sampled && now - timer.sampled <= 750) {
                const auto age = now - timer.sampled;
                measured["summon_remaining_ms"] = timer.remaining;
                measured["summon_sample_age_ms"] = age;
                nearExpiry = timer.remaining <= age + 100 && age <= timer.remaining + 150;
            }
        }
        if (ended) measured["summon_dispel_flag"] = true;
        if (ownerDown) measured["summon_owner_down"] = true;
        if (nearExpiry) measured["summon_near_expiry"] = true;
        const auto evidence = contact ? "summon_zero_contact" :
            nearExpiry && !ownerDown ? "summon_near_expiry" : ended ? "summon_effect_dispelled" :
            ownerDown ? "summon_owner_down" : "summon_zero_unconfirmed";
        measured["summon_zero_evidence"] = evidence;
        ++diagnostics[evidence];
        ++current->zeroSeen;
        // An exact anonymous reset on a known summon is not evidence of a hit.
        // Preserve uncertain resets separately without asserting a cause or owner.
        if (!contact) {
            measured["health_change_only"] = true;
            measured["cause"] = "summon_zero";
        }
    }
    Settle(measured);
}

void Meter::Settle(const Json& record)
{
    const auto sequence = record.at("seq").get<std::uint64_t>();
    if (!sequence || sequence <= lastSequence) {
        ++diagnostics["duplicate_or_out_of_order"];
        return;
    }
    lastSequence = sequence;
    if (record.value("hit_match", std::string{}) == "missing_or_ambiguous") ++diagnostics["hit_hint_missing_or_ambiguous"];
    const bool conflict = record.value("native_source_conflict", false);
    const auto source = conflict ? 0u : record.value("source", 0u), target = record.at("target").get<Id>();
    const auto src = Credit(source), dst = Credit(target);
    const auto delta = record.at("delta").get<double>();
    const auto av = record.at("av").get<std::string>();
    if (!target || !std::isfinite(delta) || (av != "health" && av != "magicka" && av != "stamina")) {
        ++diagnostics["invalid_settlement"];
        return;
    }
    if (const auto baseline = resourceSamples.find(target); baseline != resourceSamples.end()) {
        const auto index = std::ranges::find(resourceNames, av) - resourceNames.begin();
        auto& resource = baseline->second[index];
        const auto measured = record.value("measured_delta", delta);
        if (std::isfinite(measured)) resource.measured += measured;
        else resource.reset = true;
    }
    const bool unknownOnEnemy = !source && current && current->enemies.contains(target);
    const bool healthOnly = record.value("health_change_only", false);
    // Open or split the fight before recording a lethal first hit. The old
    // fight's cleanup otherwise loses this owner's death and the new lifetime.
    const bool hostile = record.value("relation", std::string{}) == "hostile" && (src != 0) != (dst != 0);
    if (hostile && delta < 0) {
        const auto enemy = src ? target : source;
        CheckResumedEnemies(std::array{enemy});
        Engage();
        AddEnemy(enemy);
        RecoverOpening(src ? source : target, enemy);
        lastHostile = now;
    }
    if (current && av == "health") {
        if (delta > 0 && record.value("after", 0.0) > 0) lethalAt.erase(target);
        if (delta < 0 && record.value("before", 0.0) > 0 && record.value("after", 1.0) <= 0) {
            if (!healthOnly) lethalAt[target] = now;
            if (!healthOnly || record.contains("summon_zero_evidence")) EndIdentity(target);
        }
    }
    const bool disputedParty = conflict && current && (Credit(record.value("engine_source", 0u)) ||
        Credit(record.value("health_write_source", 0u)) || Credit(record.value("other_health_write_source", 0u)) ||
        Credit(record.value("instance_source", 0u)));
    if (!src && !dst && !unknownOnEnemy && !disputedParty) {
        // A perk can run as a hostile target's own effect. Retain the actual
        // health write for reconciliation, without attributing it to the party,
        // extending the fight, or duplicating summon resets and capacity changes.
        if (current && !healthOnly && av == "health" && delta != 0 && source &&
            current->enemies.contains(target) && record.contains("before") && record.contains("after")) {
            ++diagnostics["enemy_external_health"];
            if (current->events.size() < detailLimit) {
                auto evidence = record;
                evidence["type"] = "observation";
                evidence["kind"] = "enemy_external_health";
                current->events.push_back(std::move(evidence));
            } else if (detailLimit) ++diagnostics["detail_limit"];
            return;
        }
        if (current && record.contains("summon_zero_evidence")) {
            ++current->zeroOutside;
            if (current->excludedZeros.size() < 8)
                current->excludedZeros.push_back({{"seq",sequence},{"t",now},{"target",target},
                    {"runtime_id",actors.at(target).RuntimeId()},{"owner",actors.at(target).owner},
                    {"delta",delta},{"evidence",record.at("summon_zero_evidence")}});
            ++diagnostics["outside_party"];
            return;
        }
        if (!healthOnly && !source && delta < 0 && (av == "health" || record.value("cause", std::string{}) == "drain")) {
            QueueOpening(record, false);
        } else ++diagnostics["outside_party"];
        return;
    }
    if (!current) {
        if (!healthOnly && !source && dst && av == "health" && delta < 0) QueueOpening(record, true);
        else if (!healthOnly && source && (bool(src) != bool(dst)) && av == "health" && delta < 0 &&
                 record.value("relation", std::string{}) == "pending_scene")
            QueueOpening(record, true, src ? source : target, src ? target : source, src ? src : dst);
        else ++diagnostics["outside_encounter"];
        return;
    }
    // Passive recovery and self-costs during the quiet grace period do not extend DPS time.
    if ((hostile && delta < 0) || (!healthOnly && av == "health" && delta < 0 && (unknownOnEnemy || (engagedUntil && now <= engagedUntil)))) {
        current->end = now;
        current->lastSettlement = now;
    }
    Account(record, src, dst);
}

void Meter::Account(const Json& record, Id src, Id dst)
{
    const auto time = record.at("t").get<Time>();
    const bool conflict = record.value("native_source_conflict", false);
    const auto source = conflict ? 0u : record.value("source", 0u), target = record.at("target").get<Id>();
    const bool hostile = record.value("relation", std::string{}) == "hostile" && (src != 0) != (dst != 0);
    const bool unknownOnEnemy = !source && current->enemies.contains(target);
    const auto reason = record.value("cause", std::string{"unknown"});
    const auto av = record.at("av").get<std::string>();
    const auto delta = record.at("delta").get<double>();
    for (auto id : {source, target}) {
        if (id && !current->members.contains(id) && !current->enemies.contains(id) && !current->otherActors.contains(id)) {
            if (auto it = actors.find(id); it != actors.end()) current->otherActors.emplace(id,it->second);
        }
    }
    if (reason == "unknown" || (!source && reason != "regen" && reason != "bleedout" && reason != "summon_zero" &&
        record.value("source_evidence", std::string{}) != "verified_module_write")) ++diagnostics["unattributed"];
    auto* from = src ? &EnsureMember(roster.at(src)) : nullptr;
    auto* to = dst ? &EnsureMember(roster.at(dst)) : nullptr;
    const bool healthOnly = record.value("health_change_only", false);
    if ((!healthOnly && delta < 0 && (hostile || av == "health")) || (delta > 0 && av == "health" && reason == "heal"))
        current->combatEvidence = true;
    const double amount = std::abs(delta);
    const double excess = record.value("excess", 0.0);
    const bool pending = time > current->end && (delta > 0 || (av == "health" && reason == "heal"));
    if (recoveryAnchor != current->end) SyncRecovery(false);
    if (pending && !recoveryHidden && now > engagedUntil) SyncRecovery(true);
    const bool selfDamage = src && src == dst && av == "health" && !healthOnly &&
        (delta < 0 || (delta == 0 && record.value("measured_delta", delta) < 0));
    // Writes that begin and end with no usable Health cannot overkill the target again.
    // The lethal write still contributes its excess even if its death event arrived first.
    const bool belowZeroWrite = av == "health" && delta == 0 && excess > 0 &&
        record.value("measured_delta", delta) < 0 && record.value("before", 1.0) <= 0 && record.value("after", 1.0) <= 0;
    // Only damage and healing drill-downs filter by skill. Resource rows use the writer and cause.
    auto skillKey = av == "health" && ((!healthOnly && delta < 0) || reason == "heal")
        ? SkillKey(record) : std::string{};
    const auto update = !skillKey.empty() && (from || to) ?
        periodic.Observe(record, source, target, src, dst, amount) : PeriodicLedger::Change{};
    if (update.run) skillKey += "/periodic";
    if (delta < 0 && av == "health" && !healthOnly) {
        if (conflict) current->disputedDamage += amount;
        else if (unknownOnEnemy) current->unknownEnemyDamage[target] += amount;
        if (selfDamage) from->selfDamage += amount;
        else if (from) {
            from->damageByTarget[target] += amount;
            from->timeline[time / 5000 * 5000] += amount;
            const auto second = time / 1000;
            if (!from->activeSeconds || from->damageSecond != second) {
                ++from->activeSeconds;
                from->secondDamage = 0;
                from->damageSecond = second;
            }
            from->secondDamage += amount;
            from->peakSecond = std::max(from->peakSecond, from->secondDamage);
            from->damage += amount;
            from->overkill += excess;
            if (to) from->friendly += amount;
            SkillTotal(*from, record, "damage", skillKey, amount, periodic, update);
        }
        if (to) {
            to->takenBySource[source] += amount;
            to->taken += amount;
            if (!source || reason == "unknown") to->unknownLoss += amount;
            SkillTotal(*to, record, "taken", skillKey, amount, periodic, update);
        }
    } else if (!healthOnly && av == "health" && record.value("measured_delta", delta) < 0) {
        if (from && !selfDamage && !belowZeroWrite) from->overkill += excess;
    } else if (av == "health" && reason == "heal") {
        if ((from || to) && delta > 0 && !recoveryHidden) current->lastEffectiveHeal = time;
        if (from) {
            if (pending) {
                auto& shadow = TrackRecovery(*from);
                Remember(shadow.healingByTarget, from->healingByTarget, target);
                Remember(shadow.skills, from->skills, "healing/" + skillKey);
                if (recoveryHidden) from = &shadow;
            }
            from->healingByTarget[target] += amount;
            from->healing += amount;
            from->overheal += excess;
            SkillTotal(*from, record, "healing", skillKey, amount, periodic, update);
        }
        if (to) {
            if (pending) {
                auto& shadow = TrackRecovery(*to);
                Remember(shadow.receivedBySource, to->receivedBySource, source);
                Remember(shadow.skills, to->skills, "received/" + skillKey);
                if (recoveryHidden) to = &shadow;
            }
            to->receivedBySource[source] += amount;
            to->received += amount;
            SkillTotal(*to, record, "received", skillKey, amount, periodic, update);
        }
    } else {
        if (from && hostile && delta < 0 && av != "health" && reason == "drain") {
            from->resources[av + "/outgoing/drain"] += amount;
        }
        if (to) {
            const auto key = av + "/" + (delta < 0 ? "loss/" : "gain/") + reason;
            const auto module = record.find("resource_write_module");
            if (pending) {
                auto& shadow = TrackRecovery(*to);
                Remember(shadow.resources, to->resources, key);
                if (module != record.end()) {
                    if (reason == "unknown") Remember(shadow.unknownWriters, to->unknownWriters, key);
                    else Remember(shadow.verifiedWriters, to->verifiedWriters, key);
                    if (record.contains("resource_method_key")) Remember(shadow.writerMethods, to->writerMethods, key);
                }
                if (recoveryHidden) to = &shadow;
            }
            to->resources[key] += amount;
            if (amount > 0 && module != record.end()) {
                auto& writers = reason == "unknown" ? to->unknownWriters : to->verifiedWriters;
                const auto& dll = module->get_ref<const std::string&>();
                writers[key][dll] += amount;
                if (const auto method = record.find("resource_method_key"); method != record.end())
                    to->writerMethods[key][dll][method->get_ref<const std::string&>()] += amount;
            }
            if (av == "health" && reason == "unknown") {
                if (delta < 0) to->unknownLoss += amount;
                else to->unknownGain += amount;
            }
        }
    }
    if (av == "health" && delta != 0) {
        auto& recent = current->recentHealth[target];
        recent.push_back({{"t",time},{"seq",record.at("seq")},{"source",source},{"delta",delta},
            {"skill",record.value("skill",std::string{})},{"skill_text",record.value("skill_text",Json{})}});
        if (record.contains("opening_recovered"))
            std::ranges::sort(recent, {}, [](const Json& row) { return row.at("seq").get<std::uint64_t>(); });
        if (recent.size() > 6) recent.pop_front();
        // A death notification can arrive inside the lethal write, before its observer returns.
        if (!current->deaths.empty() && delta < 0 && record.value("before",0.0) > 0 && record.value("after",1.0) <= 0) {
            for (auto it = current->deaths.rbegin(); it != current->deaths.rend(); ++it) {
                const auto deathTime = it->at("t").get<Time>();
                if (time < deathTime || time - deathTime > 100) break;
                if (it->at("target") == target) {
                    auto& recap = (*it)["recent"];
                    recap.push_back(recent.back());
                    if (recap.size() > 6) recap.erase(recap.begin());
                    recent.pop_back();
                    break;
                }
            }
        }
    }
    if (current->events.size() < detailLimit) {
        auto saved = record;
        if (belowZeroWrite) {
            saved["excess"] = 0.0;
            saved["observed_excess"] = excess;
        }
        saved["credit_source"] = src;
        saved["credit_target"] = dst;
        if (selfDamage) saved["self_damage"] = true;
        saved["unattributed_enemy"] = !healthOnly && unknownOnEnemy && av == "health" && delta < 0;
        if (!skillKey.empty()) saved["skill_key"] = skillKey;
        if (update.run) {
            auto [it, created] = current->layers.try_emplace(update.run);
            if (pending) beforeRecovery.try_emplace(update.run, created ? std::nullopt : std::optional{it->second});
            it->second = {update.total, update.span};
            saved["effect_run"] = update.run;
            saved["effect_span_ms"] = update.span;
        }
        if (record.contains("summon_zero_evidence")) ++current->zeroDetailed;
        current->events.push_back(std::move(saved));
    } else if (detailLimit) ++diagnostics["detail_limit"];
}

void Meter::Contact(const Json& record)
{
    const auto source = record.at("source").get<Id>(), target = record.at("target").get<Id>();
    if ((source || record.value("weapon_contact", false)) && observedSummons.contains(target)) summonContactAt[target] = now;
    const auto src = Credit(source), dst = Credit(target);
    if (!src && !dst) return;
    if (record.value("hostile", false) && (src != 0) != (dst != 0)) {
        const auto enemy = src ? target : source;
        if (!enemy) return;
        if (record.value("weapon_contact", false) && record.value("blocked", false)) {
            CheckResumedEnemies(std::array{enemy});
            Engage();
            AddEnemy(enemy);
            RecoverOpening(src ? source : target, enemy);
            lastHostile = current->end = now;
            SyncRecovery(false);
        } else if (!current || !current->enemies.contains(enemy)) {
            // HitData is populated before the health write. Wait for that write
            // or an engaged edge before creating a fight from an ordinary contact.
            if (openingContacts.size() == 256) {
                openingContacts.pop_front();
                ++diagnostics["unconfirmed_contact"];
            }
            openingContacts.push_back({enemy, record});
            return;
        }
    }
    if (current) AccountContact(record);
}

void Meter::AccountContact(const Json& record)
{
    const auto src = Credit(record.at("source")), dst = Credit(record.at("target"));
    if (!src && !dst) return;
    if (record.value("hostile", false) && (src != 0) != (dst != 0)) current->combatEvidence = true;
    if (src && record.value("weapon_contact",true)) {
        auto& member = EnsureMember(roster.at(src));
        ++member.contacts;
        member.critical += record.value("critical", false);
        member.blocked += record.value("blocked", false);
        member.sneak += record.value("sneak", false);
        const auto observed = [&](const char* field) {
            const auto it = record.find(field);
            return it != record.end() && it->is_number() && std::isfinite(it->get<double>()) ? it->get<double>() : 0.0;
        };
        member.resistedPhysical += observed("resisted_physical");
        member.resistedTyped += observed("resisted_typed");
        member.reflected += observed("reflected");
    }
    if (current->events.size() < detailLimit) {
        auto row = record;
        row["credit_source"] = src;
        row["credit_target"] = dst;
        current->events.push_back(std::move(row));
    }
}

void Meter::Death(const Json& record)
{
    const auto target = record.at("target").get<Id>();
    if (!current || (!Credit(target) && !current->enemies.contains(target))) return;
    lethalAt[target] = now;
    EndIdentity(target);
    current->combatEvidence = true;
    auto death = record;
    death["recent"] = Json::array();
    if (auto it = current->recentHealth.find(target); it != current->recentHealth.end()) {
        for (const auto& row : it->second)
            if (now - row.at("t").get<Time>() <= 10000) death["recent"].push_back(row);
        current->recentHealth.erase(it);
    }
    current->deaths.push_back(std::move(death));
}

void Meter::DrainMelee(bool finish)
{
    for (auto& row : meleeLedger.Drain(now, finish)) {
        if (!current) continue;
        const auto at = row.at("t").get<Time>();
        if (at + 650 < current->start) continue;
        const auto member = current->members.find(row.at("credit_source").get<Id>());
        if (member == current->members.end()) continue;
        auto& totals = member->second.melee;
        if (row.at("type") == "melee_punch") {
            const auto& result = row.at("result").get_ref<const std::string&>();
            if (at < current->start && (result == "miss" || result == "unresolved")) continue;
            ++totals["attempts"];
            ++totals[result];
            // One released punch can touch several actors. Blocked contact still lands.
            if (row.contains("release_t") && row.value("contact_coverage", false) &&
                !row.value("incomplete", false) && result != "unresolved") {
                ++totals["resolved_releases"];
            }
            if (row.at("blocked").get<bool>()) ++totals["any_blocked"];
            for (const auto& victim : row.at("victims")) {
                if (victim.contains("contact_seq")) ++totals["linked_contacts"];
                if (victim.contains("write_seq")) ++totals["linked_damage_targets"];
            }
        } else {
            ++totals[row.at("kind") == "contact" ? "unassigned_contacts" : "unassigned_writes"];
        }
        if (detailLimit) {
            constexpr std::size_t maxPendingMeleeRows = 4096;
            auto& rows = current->meleeDetails;
            if (rows.size() >= maxPendingMeleeRows) rows.erase(rows.begin(), rows.begin() + 256);
            rows.push_back(std::move(row));
        }
    }
}

// Installation status has no combat timestamp. Keep it out of the event timeline.
void Meter::NoteCaptureStatus(unsigned installed, unsigned expected, bool healthWrite)
{
    if (!healthWrite) ++diagnostics["native_health_write_unavailable"];
    if (installed < expected) diagnostics["capture_seats_skipped"] += expected - installed;
}

void Meter::RememberCaster(Id handle, Id id, Id owner)
{
    if (!handle || handle == 0xFFFFFFFFu || !id) return;
    const auto witness = std::pair{id, owner};
    auto [it, added] = casterHandles.try_emplace(handle, witness);
    if (!added && it->second != witness) it->second = {};
}

void Meter::ResolveCaster(Json& row)
{
    if (!current || row.value("source", 0u) || row.value("engine_source", 0u) ||
        row.value("native_source_conflict", false) || row.value("health_write_source", 0u) ||
        row.value("instance_source", 0u) || row.contains("instance_apply_seq") ||
        row.value("other_health_write_source", 0u) || !row.value("effect", 0u) ||
        row.at("av") != "health" || row.at("delta").get<double>() >= 0 ||
        !current->enemies.contains(ReportId(row.at("target").get<Id>()))) return;
    const auto it = casterHandles.find(row.at("caster_handle").get<Id>());
    if (it == casterHandles.end()) return;
    const auto [key, owner] = it->second;
    const auto actor = actors.find(key);
    if (!key || !owner || actor == actors.end() || actor->second.owner != owner ||
        !observedSummons.contains(key) || !Credit(key)) return;
    const auto raw = actor->second.RuntimeId();
    if (ReportId(raw) != key || !identities.contains(raw) ||
        identities.at(raw).handle != it->first) return;
    row["source"] = raw;
    row["source_evidence"] = "summon_caster_handle";
    row["cause"] = "damage";
    ++diagnostics["summon_caster_handle"];
}

void Meter::Ingest(Json input)
{
    const auto& kind = input.at("type").get_ref<const std::string&>();
    // Source correlation and archive scheduling keep wall time. Only the meter
    // timeline freezes, including the quiet timeout, timeline buckets and rates.
    const auto wall = input.value("t", lastWall);
    if (wall < lastWall) {
        ++diagnostics["clock_regression"];
        return;
    }
    if (paused) excludedTime += wall - lastWall;
    lastWall = wall;
    now = wall - excludedTime;
    if (kind == "boundary") paused = false;
    if (kind == "clock" && input.contains("paused")) {
        const bool next = input.at("paused").get<bool>();
        if (next != paused) ++diagnostics[next ? "pause_begin" : "pause_end"];
        paused = next;
    }
    if (excludedTime && input.contains("t")) {
        if (input.contains("seq")) input["wall_ms"] = wall;
        input["t"] = now;
    }
    while (!opening.empty() && now - opening.front().record.at("t").get<Time>() > 1000) {
        ++diagnostics[opening.front().party ? "outside_encounter" : "outside_party"];
        opening.pop_front();
    }
    while (!openingContacts.empty() && now - openingContacts.front().record.at("t").get<Time>() > 1000) {
        ++diagnostics["unconfirmed_contact"];
        openingContacts.pop_front();
    }
    const auto quietTimeout = LargeEngagement() ? 3 * grace : grace;
    if (current && now - lastHostile >= quietTimeout && now > engagedUntil) {
        current->splitEvidence = {{"gap_ms", now - lastHostile}, {"timeout_ms", quietTimeout}};
        Finish("quiet");
    }
    if (kind == "form_deleted") {
        const auto id = input.at("target").get<Id>();
        summonTimers.erase(ReportId(id));
        if (auto it = identities.find(id); it != identities.end()) {
            it->second.deleted = true;
            ++diagnostics["dynamic_ref_deleted"];
        }
        return;
    }
    if (kind == "sample") ObserveIdentities(input);
    if (kind == "settlement" && input.value("seq", 0ull) > lastSequence) {
        if (input.contains("caster_handle")) ResolveCaster(input);
        // A sampled downed state alone cannot distinguish a scripted heal.
        // Only label a direct observed life-state transition on the same write.
        if (input.at("av") == "health" && input.at("delta").get<double>() > 0 &&
            !input.value("source", 0u) && !input.value("engine_source", 0u) &&
            !input.value("effect", 0u) && !input.value("spell", 0u) &&
            input.value("cause", std::string{}) == "unknown" && !input.contains("resource_write_module") &&
            !input.value("native_source_conflict", false)) {
            const auto target = ReportId(input.at("target").get<Id>());
            const auto recent = bleedout.find(target);
            if (input.value("bleedout_before", false) && !input.value("bleedout_after", true) &&
                input.value("channel", std::string{}) == "actor_value" && !input.value("nested_damage",false)) {
                input["cause"] = "bleedout";
                input["source_evidence"] = "bleedout_exit";
                ++diagnostics["bleedout_exit"];
                bleedout.erase(target);
            } else if (recent != bleedout.end() && now - recent->second <= 750) {
                input["recent_bleedout"] = true;
                ++diagnostics["bleedout_unconfirmed"];
            }
        }
    }
    Json mapped;
    const auto& record = ResolveActors(input, mapped);
    if (kind == "sample") {
        Sample(record);
        DrainMelee();
    } else if (kind == "contact" || kind == "death" || kind == "attempt" || kind == "melee_release" || kind == "melee_phase_end") {
        const auto seq = record.at("seq").get<std::uint64_t>();
        if (!seq || seq <= lastSequence) ++diagnostics["duplicate_or_out_of_order"];
        else {
            lastSequence = seq;
            if (kind == "contact") {
                Contact(record);
                if (record.value("unarmed", false) && record.value("weapon_contact", false)) {
                    if (const auto actor = Credit(record.at("source"))) meleeLedger.Observe(record, actor, true);
                }
            }
            else if (kind == "death") Death(record);
            else if (kind == "melee_release") meleeLedger.Release(record);
            else if (kind == "melee_phase_end") meleeLedger.End(record);
            else if (const auto actor = Credit(record.at("source"))) {
                const bool unarmed = record.value("unarmed", false);
                if (unarmed) meleeLedger.Attempt(record, actor);
                if (current) {
                    auto& member = EnsureMember(roster.at(actor));
                    if (record.value("ranged",false)) ++member.releases;
                    else ++member.swings;
                    if (unarmed && current->events.size() < detailLimit) current->events.push_back(record);
                }
            }
        }
    }
    else if (kind == "snapshot") Reconcile(record);
    else if (kind == "settlement") {
        const bool observe = record.at("seq").get<std::uint64_t>() > lastSequence && record.value("unarmed", false) &&
            record.value("hit_binding", std::string{}) == "native_write" && record.at("delta").get<double>() < 0 &&
            !record.value("native_source_conflict", false);
        IngestSettlement(record);
        if (observe) {
            if (const auto actor = Credit(record.value("source", 0u))) meleeLedger.Observe(record, actor, false);
        }
    }
    else if (kind == "observation") {
        if (record.value("kind", std::string{}) == "maximum_change") {
            const auto seq = record.at("seq").get<std::uint64_t>();
            if (!seq || seq <= lastSequence) {
                ++diagnostics["duplicate_or_out_of_order"];
                return;
            }
            lastSequence = seq;
            const auto target = record.at("target").get<Id>();
            if (current && current->events.size() < detailLimit &&
                (current->members.contains(target) || current->enemies.contains(target) || Credit(target)))
                current->events.push_back(record);
        }
        if (const auto baseline = resourceSamples.find(record.value("target", 0u)); baseline != resourceSamples.end()) {
            const auto av = record.value("av", std::string{});
            const auto index = std::ranges::find(resourceNames, av);
            if (index != resourceNames.end()) baseline->second[index - resourceNames.begin()].reset = true;
        }
    }
    else if (kind == "boundary") {
        Finish(record.at("reason").get<std::string>());
        actors.clear();
        identities.clear();
        aliases.clear();
        nextAlias = 0xFFFFFFFEu;
        roster.clear();
        engaged.clear();
        engagedUntil = 0;
    } else if (kind == "diagnostic") {
        const auto& reason = record.at("reason").get_ref<const std::string&>();
        if (reason == "capture_queue_full") {
            opening.clear();
            openingContacts.clear();
        }
        if (reason == "capture_queue_full" || reason == "melee_pause_boundary") meleeLedger.Gap(now);
        diagnostics[reason] += record.value("count", 1u);
    } else if (kind == "hint" && record.value("kind", std::string{}) == "script_resource" && record.contains("match_status")) {
        const auto status = record.at("match_status").get<std::string>();
        ++diagnostics["script_resource_" + status];
    } else if (kind == "hint" && record.value("missing_contact", false) && current &&
               (Credit(record.value("source", 0u)) || Credit(record.value("target", 0u)))) {
        ++diagnostics["unmatched_weapon_hint"];
        if (current->events.size() < detailLimit) current->events.push_back(record);
    } else if (kind == "header") {
        if (record.at("schema") != 1) throw std::invalid_argument(Locales().Get("error.session.schema"));
    } else if (kind == "clock") {
        if (current && now > engagedUntil && !recoveryHidden) SyncRecovery(true);
        DrainMelee();
    }
    else if (kind != "hint" && kind != "observation") {
        throw std::invalid_argument(Locales().Get("error.session.record"));
    }
}

Json Meter::Report() const
{
    Json finished = Json::array(), active = nullptr;
    for (const auto& encounter : history) finished.push_back(encounter.Report(detailLimit != 0));
    if (current) active = current->Report(detailLimit != 0);
    return {{"schema", 1}, {"history", finished}, {"current", active}, {"diagnostics", diagnostics}};
}
}
