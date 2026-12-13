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
    Id runtimeId{};  // Only set when the report key differs from the original RefID.
    Id RuntimeId() const { return runtimeId ? runtimeId : id; }
    bool operator==(const Actor&) const = default;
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
    unsigned recipients{};  // Actual caster/recipient, before summon credit. 1 self, 2 other, 3 mixed.
    unsigned applications{};
    Time durationMs{};
    Json DisplayText() const;

    unsigned Count() const { return hits + ticks + applications; }
    bool OnlyTicks() const { return ticks && !hits && !applications; }
};

// Live only. No per-instance maps in HUD snapshots or saved summaries.
struct PeriodicLedger {
    struct Change {
        std::uint64_t run{};
        Time span{}, added{};
        double previous{}, total{};
        bool first{};
    };
    Change Observe(const Json& row, Id source, Id target, Id from, Id to, double amount);
    double Minimum(Id member, const std::string& key, const Change& update);
private:
    struct State {
        std::uint64_t generation{}, run{};
        Time lastAge{}, lastTime{}, span{};
        double total{};
    };
    std::map<std::array<std::uint64_t, 10>, State> runs;
    std::map<Id, std::map<std::string, std::multiset<double>>> totals;
};

struct Member {
    Actor actor;
    double damage{}, taken{}, healing{}, received{}, overkill{}, overheal{}, friendly{}, selfDamage{}, unknownLoss{}, unknownGain{};
    std::map<std::string, Skill> skills;
    std::map<std::string, double> resources;
    using Writers = std::map<std::string, std::map<std::string, double>>;
    Writers unknownWriters, verifiedWriters;
    std::map<std::string, Writers> writerMethods;
    template<class Visitor>
    void VisitWriters(const std::string& key, Visitor&& visit) const
    {
        const auto& byCause = key.ends_with("/unknown") ? unknownWriters : verifiedWriters;
        const auto group = byCause.find(key);
        if (group == byCause.end()) return;
        const auto details = writerMethods.find(key);
        for (const auto& [dll, total] : group->second) {
            double remaining = total;
            if (details != writerMethods.end()) {
                const auto methods = details->second.find(dll);
                if (methods != details->second.end()) {
                    for (const auto& [method, part] : methods->second) {
                        if (!(part > 0) || part > remaining + 1e-6) continue;
                        visit(dll, method, part);
                        remaining -= part;
                    }
                }
            }
            if (remaining > 1e-6) visit(dll, std::string_view{}, remaining);
        }
    }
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

struct LayerTotal {
    double amount{};
    Time span{};
};
using LayerTotals = std::map<std::uint64_t, LayerTotal>;

struct Encounter {
    unsigned id{};
    Time start{}, end{}, lastSettlement{}, lastEffectiveHeal{};
    std::string reason;
    Json splitEvidence;
    bool combatEvidence{};
    bool recoveryClosed{};
    double disputedDamage{};
    std::map<Id, Member> members;
    std::map<Id, Actor> enemies, otherActors;
    std::map<Id, double> unknownEnemyDamage;
    std::vector<Json> events;
    std::vector<Json> meleeDetails;
    std::vector<Json> reconciliation;
    std::map<Id, std::deque<Json>> recentHealth;
    std::vector<Json> deaths;
    unsigned zeroSeen{}, zeroOutside{}, zeroDetailed{};
    std::vector<Json> excludedZeros;
    LayerTotals layers;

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
    void Ingest(Json record);
    void NoteCaptureStatus(unsigned installed, unsigned expected, bool healthWrite);
    void RejectTimestamp() { ++diagnostics["invalid_timestamp"]; }
    void Finish(std::string reason);
    Json Report() const;
    const std::optional<Encounter>& Current() const { return current; }
    Encounter* ActiveEncounter() { return current ? &*current : nullptr; }
    const std::vector<Encounter>& History() const { return history; }
    Time ProbeTimeline() const { return now; } // TEMP PM-CLOCK-01
    Time LastHostile() const { return lastHostile; }
    bool HudEngaged() const { return current && engagedUntil && now <= engagedUntil; }
    const std::map<Id, Actor>& Roster() const { return roster; }
    bool KnowsActor(Id id) const { return actors.contains(ReportId(id)); }
    bool InParty(Id id) const { return roster.contains(ReportId(id)); }
    Id ReportId(Id runtime) const;
    bool NeedsIdentitySample(Id runtime, Id base, Id handle) const;
    const std::map<std::string, unsigned>& Diagnostics() const { return diagnostics; }
    void Restore(Encounter encounter);
    Encounter* SavedEncounter(unsigned id);
    void SetDetailLimit(std::size_t limit) { detailLimit = limit; }
private:
    struct Identity { Id base{}, handle{}; bool summoned{}, ended{}, deleted{}; };
    std::map<Id, Identity> identities;
    std::map<Id, Id> aliases;
    Id nextAlias{0xFFFFFFFEu};
    void ObserveIdentities(const Json& sample);
    const Json& ResolveActors(const Json& input, Json& storage) const;
    std::map<Id, Time> lethalAt, summonEndedAt, summonContactAt;
    std::map<Id, Id> summonOwnerHandles;
    struct SummonTimer { Id owner, handle; Time sampled, remaining; };
    std::map<Id, SummonTimer> summonTimers;
    void EndIdentity(Id key);
    // Only the recovery keys touched since the last confirmed combat sample.
    // The other side holds the baseline while live, speculative totals while idle.
    std::map<Id, Member> recovery;
    bool recoveryHidden{};
    Time recoveryAnchor{};
    void SyncRecovery(bool hide);
    Member& TrackRecovery(Member& member);
    void IngestSettlement(const Json& record);
    void Sample(const Json& record);
    void Reconcile(const Json& record);
    void Settle(const Json& record);
    void Engage();
    void AddEnemy(Id id);
    void RecoverOpening(Id target, Id opponent = 0);
    void QueueOpening(const Json& record, bool party, Id participant = 0, Id enemy = 0, Id credit = 0);
    void Account(const Json& record, Id src, Id dst);
    void Contact(const Json& record);
    void AccountContact(const Json& record);
    void Death(const Json& record);
    void DrainMelee(bool finish = false);
    MeleeLedger meleeLedger;
    struct OpeningSettlement {
        Json record;
        bool party;
        Id participant, enemy, credit;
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
    Member& EnsureMember(const Actor& actor, bool refresh = false);

    Time now{}, lastHostile{}, engagedUntil{};
    Time lastWall{}, excludedTime{};
    bool paused{};
    // Only witnessed, unambiguous handles from this encounter may explain late ticks.
    std::map<Id, std::pair<Id, Id>> casterHandles;
    std::map<Id, Time> bleedout;
    void RememberCaster(Id handle, Id id, Id owner);
    void ResolveCaster(Json& row);
    std::uint64_t lastSequence{};
    unsigned nextId{1};
    std::map<Id, Actor> actors, roster;
    std::optional<Encounter> current;
    PeriodicLedger periodic;
    std::map<std::uint64_t, std::optional<LayerTotal>> beforeRecovery;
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
