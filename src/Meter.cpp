#include "Meter.h"
#include "Localization.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <utility>

namespace party {
namespace {
constexpr std::array resourceNames{"health", "magicka", "stamina"};

Actor ReadActor(const Json& value)
{
    return { value.at("id").get<Id>(), value.value("name", std::string{}), value.value("owner", 0u),
        value.value("level", 0u), value.value("max_health", 0.0), value.value("boss", false) };
}

Json WriteActor(const Actor& actor)
{
    return { {"id", actor.id}, {"name", actor.name}, {"owner", actor.owner}, {"level", actor.level},
        {"max_health", actor.maxHealth}, {"boss", actor.boss} };
}

Json ActorText(const Actor& actor)
{
    if (!actor.name.empty()) return actor.name;
    return TextRef("combat.actor.unnamed", {actor.id});
}

// A bare AV debit proves a loss of Health, but supplies no hit, actor or effect.
bool IsUnverifiedHealthDebit(const Json& row)
{
    return row.at("av") == "health" && row.at("delta").get<double>() < 0 &&
        row.value("channel", std::string{}) == "actor_value" && row.value("cause", std::string{}) == "unknown" &&
        !row.value("source", 0u) && !row.value("engine_source", 0u) && !row.value("effect", 0u) &&
        !row.value("spell", 0u) && !row.value("hit_seq", 0u) && !row.value("health_write_source", 0u) &&
        !row.value("native_source_conflict", false) && row.value("measurement", std::string{}) == "actor_value_delta";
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

void SkillTotal(Member& member, const Json& event, std::string_view category, const std::string& identity, double amount)
{
    const auto key = std::string(category) + '/' + identity;
    auto& skill = member.skills[key];
    skill.name = event.value("skill", std::string{});
    skill.nameText = event.value("skill_text", Json{});
    if (skill.name.empty() && skill.nameText.is_null()) skill.nameText = TextRef("combat.skill.unknown");
    skill.total += amount;
    if (!skill.minimum || amount < *skill.minimum) skill.minimum = amount;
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
    if (event.value("periodic", false)) ++skill.ticks;
    else ++skill.hits;
}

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
            skills.push_back({{"key", key}, {"name", Locales().Resolve(skill.nameText, skill.name)},
                {"name_text", skill.nameText}, {"total", skill.total}, {"max", skill.maximum},
                {"max_name", Locales().Resolve(skill.maximumNameText, skill.maximumName)},
                {"max_name_text", skill.maximumNameText}, {"hits", skill.hits}, {"ticks", skill.ticks},
                {"physical_hits",skill.physicalHits},{"critical_hits",skill.criticalHits}});
            if (skill.minimum) skills.back()["min"] = *skill.minimum;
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
        if (!member.melee.empty()) memberRows.back()["melee"] = member.melee;
        if (!member.unknownWriters.empty()) memberRows.back()["unknown_writers"] = member.unknownWriters;
    }
    for (const auto& [enemyId, actor] : enemies) enemyRows.push_back(WriteActor(actor));
    Json report{{"id", id}, {"title", Title()}, {"title_text", TitleText()}, {"start_ms", start}, {"end_ms", end},
        {"reason", reason}, {"members", std::move(memberRows)}, {"enemies", std::move(enemyRows)}};
    if (lastEffectiveHeal > end) report["healing_end_ms"] = lastEffectiveHeal;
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
    result.reason = report.at("reason").get<std::string>();
    result.splitEvidence = report.value("split_evidence", Json{});
    result.unknownEnemyDamage = report.value("unknown_enemy_damage",decltype(result.unknownEnemyDamage){});
    for (const auto& row : report.value("other_actors",Json::array())) {
        const auto actor = ReadActor(row);
        result.otherActors.emplace(actor.id,actor);
    }
    result.deaths = report.value("deaths", std::vector<Json>{});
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
        for (const auto& row : value.at("skills")) {
            member.skills.emplace(row.at("key").get<std::string>(), Skill{
                row.at("name").get<std::string>(), row.at("max_name").get<std::string>(),
                row.at("name_text"), row.at("max_name_text"), row.at("total").get<double>(),
                row.at("max").get<double>(), row.at("hits").get<unsigned>(), row.at("ticks").get<unsigned>(),
                row.value("physical_hits",0u), row.value("critical_hits",0u),
                row.contains("min") && row.at("min").is_number() ?
                    std::optional{row.at("min").get<double>()} : std::nullopt});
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

Member& Meter::EnsureMember(const Actor& actor)
{
    auto [it, added] = current->members.try_emplace(actor.id);
    auto& member = it->second;
    if (added) member.melee.emplace("attempts", 0u);
    member.actor = actor;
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

void Meter::Finish(std::string reason)
{
    if (reason != "quiet") {
        opening.clear();
        openingContacts.clear();
    }
    resourceSamples.clear();
    observedSummons.clear();
    enemyLastSeen.clear();
    DrainMelee(true);
    if (!current) return;
    if (!current->combatEvidence) {
        ++diagnostics["unconfirmed_encounter"];
        current.reset();
        return;
    }
    current->reason = std::move(reason);
    if (current->reason == "quiet") current->end = std::max(lastHostile, current->lastSettlement);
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
    if (gap < differentEnemyGrace) return;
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

void Meter::RecoverOpening(Id target)
{
    for (auto it = opening.begin(); it != opening.end();) {
        auto& settled = it->record;
        if (settled.at("target") != target || it->party != (Credit(target) != 0)) { ++it; continue; }
        current->start = std::min(current->start, settled.at("t").get<Time>());
        settled["opening_recovered"] = true;
        Account(settled);
        it = opening.erase(it);
        ++diagnostics["opening_recovered"];
    }
}

void Meter::QueueOpening(const Json& record, bool party)
{
    if (opening.size() == 256) { opening.pop_front(); ++diagnostics["opening_overflow"]; }
    opening.push_back({record, party});
}

void Meter::Sample(const Json& record)
{
    const bool partial = record.value("partial", false);
    if (!partial) roster.clear();
    for (const auto& value : record.at("actors")) {
        auto actor = ReadActor(value);
        if (!actor.id) continue;
        const auto caster = value.value("summon_caster", Id{});
        const bool conflict = value.value("summon_caster_conflict", false) ||
            (caster && (caster == actor.id || (actor.owner && actor.owner != caster)));
        if (conflict) actor.owner = 0;
        else if (caster) actor.owner = caster;
        actors.insert_or_assign(actor.id, actor);
        if (caster && !conflict) observedSummons.insert(actor.id);
        if (actor.owner || conflict || observedSummons.contains(actor.id)) {
            roster.erase(actor.id);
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
            if (partial && current) EnsureMember(actor);
        }
        if (current) {
            const auto enemy = current->enemies.find(actor.id);
            if (enemy != current->enemies.end()) enemy->second = actor;
        }
    }
    if (partial) return;
    engaged.clear();
    for (const auto& edge : record.at("engaged")) {
        if (Credit(edge.at(0).get<Id>()) && !Credit(edge.at(1).get<Id>())) {
            const auto enemy = edge.at(1).get<Id>();
            if (enemy) engaged.insert(enemy);
        }
    }
    CheckResumedEnemies(engaged);
    if (current) {
        for (const auto& [id, actor] : roster) EnsureMember(actor);
    }
    if (!engaged.empty()) {
        Engage();
        lastHostile = now;
        engagedUntil = now + 1000;
        current->end = now;
        for (const auto enemy : engaged) AddEnemy(enemy);
        if (!opening.empty()) {
            for (const auto& edge : record.at("engaged")) {
                const auto participant = edge.at(0).get<Id>();
                if (Credit(participant) && engaged.contains(edge.at(1).get<Id>())) RecoverOpening(participant);
            }
        }
    } else {
        engagedUntil = 0;
    }
}

void Meter::Reconcile(const Json& record)
{
    constexpr double tolerance = 0.05;
    constexpr Time maximumInterval = 1000;
    if (!current) return;
    if (now - snapshotTime > maximumInterval) resourceSamples.clear();
    std::map<Id, std::array<ResourceSample, 3>> next;
    for (const auto& actor : record.at("actors")) {
        const auto id = actor.at("id").get<Id>();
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
    const bool disputedParty = conflict && current && (Credit(record.value("engine_source", 0u)) ||
        Credit(record.value("health_write_source", 0u)) || Credit(record.value("other_health_write_source", 0u)) ||
        Credit(record.value("instance_source", 0u)));
    if (!src && !dst && !unknownOnEnemy && !disputedParty) {
        if (!healthOnly && !source && delta < 0 && (av == "health" || record.value("cause", std::string{}) == "drain")) {
            QueueOpening(record, false);
        } else ++diagnostics["outside_party"];
        return;
    }
    const bool hostile = record.value("relation", std::string{}) == "hostile" && (src != 0) != (dst != 0);
    if (hostile && delta < 0) {
        const auto enemy = src ? target : source;
        CheckResumedEnemies(std::array{enemy});
        Engage();
        AddEnemy(enemy);
        RecoverOpening(src ? source : target);
        lastHostile = now;
    }
    if (!current) {
        if (!healthOnly && !source && dst && av == "health" && delta < 0) QueueOpening(record, true);
        else ++diagnostics["outside_encounter"];
        return;
    }
    // Passive recovery and self-costs during the quiet grace period do not extend DPS time.
    if ((hostile && delta < 0) || (!healthOnly && av == "health" && delta < 0 && (unknownOnEnemy || (engagedUntil && now <= engagedUntil)))) {
        current->end = now;
        current->lastSettlement = now;
    }
    Account(record);
}

void Meter::Account(const Json& record)
{
    const auto time = record.at("t").get<Time>();
    const bool conflict = record.value("native_source_conflict", false);
    const auto source = conflict ? 0u : record.value("source", 0u), target = record.at("target").get<Id>();
    const auto src = Credit(source), dst = Credit(target);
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
    if (reason == "unknown" || (!source && reason != "regen")) ++diagnostics["unattributed"];
    auto* from = src ? &EnsureMember(roster.at(src)) : nullptr;
    auto* to = dst ? &EnsureMember(roster.at(dst)) : nullptr;
    const bool healthOnly = record.value("health_change_only", false);
    if ((!healthOnly && delta < 0 && (hostile || av == "health")) || (delta > 0 && av == "health" && reason == "heal"))
        current->combatEvidence = true;
    const double amount = std::abs(delta);
    const double excess = record.value("excess", 0.0);
    // Writes that begin and end with no usable Health cannot overkill the target again.
    // The lethal write still contributes its excess even if its death event arrived first.
    const bool belowZeroWrite = av == "health" && delta == 0 && excess > 0 &&
        record.value("measured_delta", delta) < 0 && record.value("before", 1.0) <= 0 && record.value("after", 1.0) <= 0;
    const auto skillKey = (av == "health" && (delta < 0 || reason == "heal")) || current->events.size() < detailLimit ? SkillKey(record) : std::string{};
    if (delta < 0 && av == "health" && !healthOnly) {
        if (conflict) current->disputedDamage += amount;
        else if (unknownOnEnemy) current->unknownEnemyDamage[target] += amount;
        if (from) {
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
            SkillTotal(*from, record, "damage", skillKey, amount);
        }
        if (to) {
            to->takenBySource[source] += amount;
            to->taken += amount;
            if (!source || reason == "unknown") to->unknownLoss += amount;
            SkillTotal(*to, record, "taken", skillKey, amount);
        }
    } else if (!healthOnly && av == "health" && record.value("measured_delta", delta) < 0) {
        if (from && !belowZeroWrite) from->overkill += excess;
    } else if (av == "health" && reason == "heal") {
        if ((from || to) && delta > 0) current->lastEffectiveHeal = time;
        if (from) {
            from->healingByTarget[target] += amount;
            from->healing += amount;
            from->overheal += excess;
            SkillTotal(*from, record, "healing", skillKey, amount);
        }
        if (to) {
            to->receivedBySource[source] += amount;
            to->received += amount;
            SkillTotal(*to, record, "received", skillKey, amount);
        }
    } else {
        if (from && hostile && delta < 0 && av != "health" && reason == "drain") {
            from->resources[av + "/outgoing/drain"] += amount;
        }
        if (to) {
            const auto key = av + "/" + (delta < 0 ? "loss/" : "gain/") + reason;
            to->resources[key] += amount;
            if (amount > 0 && reason == "unknown") {
                const auto module = record.find("resource_write_module");
                if (module != record.end() && module->is_string() && !module->get_ref<const std::string&>().empty())
                    to->unknownWriters[key][module->get_ref<const std::string&>()] += amount;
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
        saved["unattributed_enemy"] = !healthOnly && unknownOnEnemy;
        saved["skill_key"] = skillKey;
        current->events.push_back(std::move(saved));
    } else if (detailLimit) ++diagnostics["detail_limit"];
}

void Meter::Contact(const Json& record)
{
    const auto source = record.at("source").get<Id>(), target = record.at("target").get<Id>();
    const auto src = Credit(source), dst = Credit(target);
    if (!src && !dst) return;
    if (record.value("hostile", false) && (src != 0) != (dst != 0)) {
        const auto enemy = src ? target : source;
        if (!enemy) return;
        if (record.value("weapon_contact", false) && record.value("blocked", false)) {
            CheckResumedEnemies(std::array{enemy});
            Engage();
            AddEnemy(enemy);
            RecoverOpening(src ? source : target);
            lastHostile = current->end = now;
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

void Meter::Ingest(const Json& record)
{
    const auto kind = record.at("type").get<std::string>();
    const auto at = record.value("t", now);
    if (at < now) {
        ++diagnostics["clock_regression"];
        return;
    }
    now = at;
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
        if (IsUnverifiedHealthDebit(record)) {
            auto measured = record;
            measured["health_change_only"] = true;
            Settle(measured);
        } else Settle(record);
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
    } else if (kind == "header") {
        if (record.at("schema") != 1) throw std::invalid_argument(Locales().Get("error.session.schema"));
    } else if (kind == "clock") DrainMelee();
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
