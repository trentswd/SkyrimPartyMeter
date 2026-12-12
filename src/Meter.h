#pragma once

#include "MeleeLedger.h"
#include "MeterTypes.h"

#include <cstdint>
#include <deque>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace party {
using Json = nlohmann::json;

struct Actor {
    Id id{};
    std::string name;
    Id owner{};
    unsigned level{};
    double maxHealth{};
    bool boss{};
};

struct Skill {
    std::string name;
    std::string maximumName;
    Json nameText;
    Json maximumNameText;
    double total{};
    double maximum{};
    unsigned hits{};
    unsigned ticks{};
    unsigned physicalHits{}, criticalHits{};
    std::optional<double> minimum;

    unsigned Count() const { return hits + ticks; }
    bool OnlyTicks() const { return ticks && !hits; }
};

struct Member {
    Actor actor;
    double damage{}, taken{}, healing{}, received{}, overkill{}, overheal{}, friendly{}, unknownLoss{}, unknownGain{};
    std::map<std::string, Skill> skills;
    std::map<std::string, double> resources;
    std::map<std::string, std::map<std::string, double>> unknownWriters;
    unsigned contacts{}, critical{}, blocked{}, sneak{}, swings{}, releases{};
    std::map<std::string, unsigned> melee;
    double resistedPhysical{}, resistedTyped{}, reflected{};
    std::map<Id, double> damageByTarget, takenBySource, healingByTarget, receivedBySource;
    std::map<Time, double> timeline;  // Occupied five-second intervals, keyed by session time.
    unsigned activeSeconds{};
    Time damageSecond{};
    double secondDamage{}, peakSecond{};

    struct BoundHits {
        unsigned hits{}, critical{};
    };
    BoundHits BoundDamageHits() const;
};

void OrderDetails(std::vector<Json>& rows, bool outOfOrder = false);

struct Encounter {
    unsigned id{};
    Time start{}, end{}, lastSettlement{}, lastEffectiveHeal{};
    std::string reason;
    Json splitEvidence;
    bool combatEvidence{};
    double disputedDamage{};
    std::map<Id, Member> members;
    std::map<Id, Actor> enemies, otherActors;
    std::map<Id, double> unknownEnemyDamage;
    std::vector<Json> events;
    std::vector<Json> meleeDetails;
    std::vector<Json> reconciliation;
    std::map<Id, std::deque<Json>> recentHealth;
    std::vector<Json> deaths;

    std::string Title() const;
    Json TitleText() const;
    double RateSeconds(bool healing) const;
    Json Report(bool detail = true) const;
    static Encounter FromSummary(const Json& report);
};

class Meter {
public:
    static constexpr Time grace = 15000, differentEnemyGrace = 5000;
    explicit Meter(std::size_t historyLimit = 24, std::size_t detailLimit = 20000) :
        historyLimit(historyLimit), detailLimit(detailLimit) {}
    void Ingest(const Json& record);
    void Finish(std::string reason);
    Json Report() const;
    const std::optional<Encounter>& Current() const { return current; }
    Encounter* ActiveEncounter() { return current ? &*current : nullptr; }
    const std::vector<Encounter>& History() const { return history; }
    const std::map<Id, Actor>& Roster() const { return roster; }
    bool KnowsActor(Id id) const { return actors.contains(id); }
    const std::map<std::string, unsigned>& Diagnostics() const { return diagnostics; }
    void Restore(Encounter encounter);
    Encounter* SavedEncounter(unsigned id);
    void SetDetailLimit(std::size_t limit) { detailLimit = limit; }
private:
    void Sample(const Json& record);
    void Reconcile(const Json& record);
    void Settle(const Json& record);
    void Engage();
    void AddEnemy(Id id);
    void RecoverOpening(Id target);
    void QueueOpening(const Json& record, bool party);
    void Account(const Json& record);
    void Contact(const Json& record);
    void AccountContact(const Json& record);
    void Death(const Json& record);
    void DrainMelee(bool finish = false);
    MeleeLedger meleeLedger;
    struct OpeningSettlement {
        Json record;
        bool party;
    };
    std::deque<OpeningSettlement> opening;
    struct PendingContact {
        Id enemy;
        Json record;
    };
    std::deque<PendingContact> openingContacts;
    void CheckResumedEnemies(const auto& enemies);
    bool LargeEngagement() const;
    Id Credit(Id id) const;
    Member& EnsureMember(const Actor& actor);

    Time now{}, lastHostile{}, engagedUntil{};
    std::uint64_t lastSequence{};
    unsigned nextId{1};
    std::map<Id, Actor> actors, roster;
    std::optional<Encounter> current;
    std::set<Id> engaged;
    std::map<Id, Time> enemyLastSeen;
    std::set<Id> observedSummons;
    struct ResourceSample {
        double value{}, maximum{}, measured{};
        bool reset{};
    };
    std::map<Id, std::array<ResourceSample, 3>> resourceSamples;
    Time snapshotTime{};
    std::vector<Encounter> history;
    std::map<std::string, unsigned> diagnostics;
    const std::size_t historyLimit;
    std::size_t detailLimit;
};
}
