// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
// Capture adapter provenance is recorded in CREDITS.txt. See COPYING and EXCEPTIONS.md.
#include "ActorAccess.h"
#include "AuditedCall.h"
#include "BindingIndex.h"
#include "Meter.h"
#include "JournalExit.h"
#include "MeleeAttempt.h"
#include "CaptureChain.h"
#include "RuntimeLayout.h"
#include "HudSnapshot.h"
#include "HudVisibility.h"
#include "Localization.h"
#include "Overlay.h"
#include "ResourceWriteProbe.h"
#include "HealthGapProbe.h"
#include "VmClockProbe.h"
#include "ResourceWriteSource.h"
#include "SourceEvidence.h"
#include "FollowerEvidence.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <REL/Offset2ID.h>
#include <Windows.h>
#include "ArchiveWorker.h"
#include "CaptureSlot.h"
#include <spdlog/sinks/basic_file_sink.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <charconv>
#include <memory>
#include <mutex>
#include <ranges>
#include <unordered_map>
#include <utility>

namespace {
using namespace party;
using AV = RE::ActorValue;
enum class Channel { health, actorValue, effect, hit, contact, attempt, graphAttempt, death, application, effectStart, effectEnd,
    scriptResource, scriptSplatter, externalResource, pause, formDeleted };
constexpr std::array values{AV::kHealth, AV::kMagicka, AV::kStamina};
constexpr std::array valueNames{"health", "magicka", "stamina"};
static_assert(valueNames.size() == ResourceWriteProbe::sampleLimits.size());
constexpr float epsilon = 0.0001F;

struct CombatResourcePath;
struct Raw {
    Time time{};
    std::uint64_t seq{};
    std::uintptr_t resourceCaller{};
    std::uintptr_t effectSlot{};
    const CombatResourcePath* combatPath{};
    Id source{}, target{}, spell{}, effect{}, projectile{}, attackSpell{};
    Id sourceRef{}, carrier{}, hitWeapon{}, effectHolder{};
    Id meleeFocus{}, casterHandle{};
    bool paused{}, bleedoutBefore{}, bleedoutAfter{};
    float focusDistance{-1.f}, victimDistance{-1.f};
    MeleeSignal meleeSignal;
    bool unarmed{}, exactMeleeTarget{};
    NativeActorEvidence healthSource;
    RestorationWitness restoration;
    AV av{AV::kNone};
    Channel channel{Channel::actorValue};
    ResourceOrigin resourceOrigin{ResourceOrigin::unknown};
    float before{}, after{}, maximum{}, previousMaximum{}, requested{}, delta{}, healthWitnessDelta{}, clippedAtZero{};
    float nestedMaximumChange{};
    std::int8_t capacityModifier{-1};
    float effective{}, resistedPhysical{}, resistedTyped{}, reflected{}, percentBlocked{}, physical{}, hitTotal{};
    float configuredMagnitude{}, activeMagnitude{};
    float effectAge{};
    std::uint32_t hitFlags{}, effectFlags{};
    unsigned declaredValues{}, runtimeValues{};
    bool weaponContact{}, exactPhysical{}, nestedDamage{}, blocked{}, sneak{}, critical{}, ranged{};
    std::uint16_t instance{};
    bool periodic{}, power{}, bash{}, hostileEffect{}, absorb{};
    std::array<char, 64> attackEvent{};
    std::array<char, 160> scriptPayload{};
    bool truncated{}, nativeHealthWrite{};
};

SourceAttribution ResolveActor(const Raw& raw, const SourceHint* application = nullptr)
{
    const bool complete = std::abs(raw.healthWitnessDelta - raw.delta) <= epsilon;
    return AttributeSource(raw.source, raw.healthSource, application, complete);
}

const auto epoch = std::chrono::steady_clock::now();
Time Now()
{
    return static_cast<Time>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - epoch).count());
}

Meter meter;
std::mutex queueMutex;
std::timed_mutex meterMutex;
constexpr std::size_t captureCapacity = 8192;
// Reserve both buffers before activating capture. Only the game thread reads the drained batch.
std::vector<Raw> queue, drainBuffer;
std::uint64_t sequence{};
unsigned dropped{};
std::atomic_uint folded{};
std::atomic_bool tracking{}, taskPending{};
std::atomic<DWORD> captureGameThread{};
bool captureReady{}, firstSample{true};
bool hudReady{}, healthWriteReady{}, hitDataReady{};
bool resourceProbeEnabled{};
bool fieldProbeEnabled{};
bool compatibilitySamples{};
bool meleeGamePaused{};
ResourceWriteProbe resourceProbe;
constexpr Time resourceProbeWindow = 45000;
Time nextResourceProbeWindow{};
std::uintptr_t regenReturnAddress{};
// SE calls the same low-level restoration routine from spell effects and from regeneration.
// Only its four audited regeneration parents can identify a natural recovery.
std::array<std::uintptr_t, 4> regenParents{};
bool sharedRegenWriter{};
std::uintptr_t regenWrapperBegin{}, regenWrapperEnd{};

bool IsRegeneration(std::uintptr_t caller, AV value)
{
    if (!caller || caller != regenReturnAddress) return false;
    if (!sharedRegenWriter) return true;
    void* frames[8]{};
    const auto count = CaptureStackBackTrace(0, 8, frames, nullptr);
    for (unsigned i = 0; i + 1 < count; ++i) {
        if (reinterpret_cast<std::uintptr_t>(frames[i]) == caller) {
            const auto parent = reinterpret_cast<std::uintptr_t>(frames[i + 1]);
            if (parent && (parent == regenParents[3] ||
                (value == AV::kStamina && parent == regenParents[2]) ||
                (value == AV::kMagicka && parent == regenParents[1]) ||
                (value == AV::kHealth && parent == regenParents[0]))) return true;
            return value == AV::kStamina && parent > regenWrapperBegin && parent < regenWrapperEnd && i + 2 < count &&
                reinterpret_cast<std::uintptr_t>(frames[i + 2]) == regenParents[2];
        }
    }
    return false;
}
struct SpellResourceCallers {
    std::uintptr_t cast{}, concentration{}, refund{};
} spellResourceCallers;
struct ExtraNativeResourceCallers {
    std::uintptr_t spellAbsorption{}, sprint{}, attack{}, block{};
} extraResourceCallers;
struct ExternalResourceSite {
    std::uintptr_t caller;
    AV value;
    ResourceOrigin origin;
    std::string label;
    std::string module;
    std::string methodKey;
};
std::filesystem::path externalResourceFile;
std::vector<ExternalResourceSite> externalResourceSites;
// Only unwind a mod write when its verified shared AV helper is actually on the stack.
struct CombatResourcePath {
    std::uintptr_t writer{}, parent{};
    ResourceOrigin origin{};
    std::string label, methodKey;
};
std::array<CombatResourcePath, 6> combatResourcePaths{};
std::array<std::uintptr_t, 2> combatResourceWriters{};
std::array<bool, 2> combatPathAvailable{};
unsigned captureSeats{};
std::atomic<std::shared_ptr<const HudSnapshot>> hudSnapshot;
std::atomic_bool nativeMenuOpen{true}, menuCheckpoint{}, returnedToTitle{};
std::atomic_bool desktopRequested{};
std::mutex exitMutex;
std::condition_variable exitFinished;
bool desktopCommitted{};
std::atomic<RE::FxDelegateHandler::CallbackFn*> originalDesktop{};
Id lastArea{};
Time lastPoll{}, lastSnapshot{}, nextHudSnapshot{};
ArchiveWorker* archive{};
PTP_TIMER pollTimer{};
SourceEvidence evidence;
FollowerEvidence followerEvidence;

bool Capturing()
{
    return tracking.load(std::memory_order_acquire) && captureReady;
}

void Push(const Raw& value)
{
    if (!Capturing()) return;
    std::scoped_lock lock(queueMutex);
    if (!Capturing()) return;
    if (queue.size() >= captureCapacity) {
        ++dropped;
        return;
    }
    auto& slot = queue.emplace_back(value);
    slot.time = Now();
    slot.seq = ++sequence;
}

unsigned Mask(AV av)
{
    for (unsigned i = 0; i < values.size(); ++i) {
        if (values[i] == av) return 1u << i;
    }
    return 0;
}

EffectValueEvidence ValueEvidence(const Raw& raw)
{
    using Flag = RE::EffectSetting::EffectSettingData::Flag;
    const bool disabled = (raw.effectFlags & static_cast<std::uint32_t>(Flag::kNoMagnitude)) != 0;
    const auto value = Mask(raw.av);
    return AssessEffectValue((raw.declaredValues & value) != 0, (raw.runtimeValues & value) != 0,
        disabled, raw.configuredMagnitude, raw.activeMagnitude);
}

// The same engine transaction can pass through more than one of the seats.
// A nested effect remains its own transaction. Subtract its observed change
// from the caller while preserving separate effects that share a victim.
struct Transaction {
    static thread_local Transaction* top;
    RE::Actor* actor;
    const RE::ActiveEffect* effect;
    Raw info;
    Transaction* previous{top};
    unsigned mask;
    std::array<float, 3> before{}, maxima{}, children{}, boundedChildren{};
    std::array<float, 3> childMaxima{};
    float witnessedCapacity{};
    bool observeLife{};
    std::array<RestorationWitness, 3> restorations{};
    std::array<bool, 3> independentChild{};

    Transaction(RE::Actor* target, unsigned watched, Raw metadata, const RE::ActiveEffect* active = nullptr) :
        actor(target), effect(active), info(metadata), mask(watched)
    {
        if (!actor || !Capturing()) mask = 0;
        auto* owner = actor && mask ? actor->AsActorValueOwner() : nullptr;
        if (!owner) mask = 0;
        // The life-state bits belong to ActorState itself; never follow a scene pointer here.
        observeLife = (mask & 1u) && GetCurrentThreadId() == captureGameThread.load(std::memory_order_relaxed);
        if (observeLife) info.bleedoutBefore = actor->AsActorState()->IsBleedingOut();
        for (unsigned i = 0; i < values.size(); ++i) {
            if (mask & (1u << i)) {
                before[i] = owner->GetActorValue(values[i]);
                maxima[i] = actor->GetActorValueMax(values[i]);
            }
        }
        top = this;
    }

    ~Transaction()
    {
        top = previous;
        if (!mask) return;
        const auto* owner = actor->AsActorValueOwner();
        for (unsigned i = 0; i < values.size(); ++i) {
            const auto bit = 1u << i;
            if (!(mask & bit)) continue;
            auto* parent = previous;
            while (parent && (parent->actor != actor || !(parent->mask & bit))) parent = parent->previous;
            const float after = owner->GetActorValue(values[i]);
            const float actual = after - before[i];
            const bool fold = parent && info.capacityModifier < 0 && parent->info.capacityModifier < 0 &&
                !info.exactPhysical && info.resourceOrigin == ResourceOrigin::unknown &&
                (info.channel != Channel::effect || (effect && parent->effect == effect));
            const auto ownChange = AccountNestedChange(actual, children[i], fold, parent ? &parent->children[i] : nullptr);
            const auto bounded = PositiveHealthChange(before[i], after);
            const auto effective = AccountNestedChange(bounded, boundedChildren[i], fold,
                parent ? &parent->boundedChildren[i] : nullptr);
            if (parent && (independentChild[i] || (!fold && std::abs(actual) > epsilon))) parent->independentChild[i] = true;
            if (fold) {
                parent->childMaxima[i] += childMaxima[i];
                parent->restorations[i].Merge(restorations[i]);
                if (values[i] == AV::kHealth) parent->info.clippedAtZero += info.clippedAtZero;
                if (values[i] == AV::kHealth && ownChange < -epsilon) {
                    auto& witness = parent->info.healthSource;
                    witness.Observe(info.source);
                    witness.Observe(info.healthSource.actor);
                    witness.Observe(info.healthSource.other);
                    witness.conflict |= info.healthSource.conflict;
                    parent->info.healthWitnessDelta += info.source ? ownChange : info.healthWitnessDelta;
                }
                folded.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            auto raw = info;
            raw.av = values[i];
            raw.target = actor->GetFormID();
            raw.before = before[i];
            raw.after = after;
            raw.maximum = actor->GetActorValueMax(raw.av);
            raw.previousMaximum = maxima[i];
            const auto maximumChange = raw.maximum - raw.previousMaximum;
            raw.nestedMaximumChange = childMaxima[i];
            if (parent) parent->childMaxima[i] += maximumChange;
            raw.delta = ownChange;
            if (observeLife && i == 0 && ownChange > epsilon)
                raw.bleedoutAfter = actor->AsActorState()->IsBleedingOut();
            raw.restoration = restorations[i];
            raw.effective = effective;
            raw.nestedDamage = independentChild[i];
            if (raw.av != AV::kHealth || raw.delta >= -epsilon) {
                raw.healthSource = {};
                raw.healthWitnessDelta = 0;
            }
            if (raw.av != info.av) raw.requested = 0;
            if (std::isfinite(raw.delta) && (std::abs(raw.delta) > epsilon ||
                std::abs(maximumChange - raw.nestedMaximumChange) > epsilon ||
                (raw.av == AV::kHealth && std::abs(raw.requested) > epsilon &&
                    info.channel != Channel::actorValue && std::abs(raw.nestedMaximumChange) <= epsilon))) {
                Push(raw);
            }
        }
    }
};
thread_local Transaction* Transaction::top{};

// Direct AV callbacks still measure the engine-supplied transaction. Only the
// game thread may follow optional actor links or inspect a scene/AI process.
bool SceneReady(const RE::Actor* actor)
{
    return actor && GetCurrentThreadId() == captureGameThread.load(std::memory_order_relaxed) &&
        InspectScene(actor) == SceneState::ready;
}

std::string_view PairRelation(RE::Actor* source, RE::Actor* target)
{
    if (!source || !target) return "unknown";
    if (source == target) return "known_actor";
    if (!SceneReady(source) || !SceneReady(target)) return "pending_scene";
    return source->IsHostileToActor(target) || target->IsHostileToActor(source) ? "hostile" : "known_actor";
}

void CopyAttack(const RE::BGSAttackData& data, Raw& raw)
{
    const std::string_view tag = data.event.c_str();
    tag.copy(raw.attackEvent.data(), raw.attackEvent.size() - 1);
    raw.attackSpell = data.data.attackSpell ? data.data.attackSpell->GetFormID() : 0;
}

void ObserveAttack(RE::Actor* source, Raw& raw)
{
    if (!SceneReady(source)) return;
    const auto* process = source->GetHighProcess();
    if (process && process->attackData) CopyAttack(*process->attackData, raw);
}

struct HealthWrite {
    static inline void (*original)(RE::Actor*, AV, float, float, RE::Actor*){};

    static void Observe(RE::Actor* actor, AV value, float before, float applied, RE::Actor* source, std::uintptr_t caller)
    {
        if (!actor || !std::isfinite(before) || !std::isfinite(applied)) return;
        const auto mask = Mask(value);
        if (!mask || std::abs(applied) <= epsilon || (applied < 0 && value != AV::kHealth) ||
            (applied > 0 && (!source || !Transaction::top))) return;
        const auto* owner = actor->AsActorValueOwner();
        if (!owner) return;
        const float after = owner->GetActorValue(value);
        const float delta = after - before;
        if (!std::isfinite(delta) || (applied > 0 ? delta <= epsilon : delta >= -epsilon)) return;
        for (auto* outer = Transaction::top; outer; outer = outer->previous) {
            if (outer->actor != actor || !(outer->mask & mask)) continue;
            if (outer->info.capacityModifier >= 0 && value == AV::kHealth && applied < 0) {
                // A forwarded modifier can itself trigger a separate Health write.
                // Only absorb the callback when this scope's own maximum actually moved with it.
                const float change = actor->GetActorValueMax(value) - outer->maxima[0] -
                    outer->childMaxima[0] - outer->witnessedCapacity;
                if (change < -epsilon && std::abs(change - applied) <= std::max(epsilon, std::abs(change) * 1e-6F)) {
                    outer->witnessedCapacity += change;
                    return;
                }
                outer->children[0] += delta;
                outer->boundedChildren[0] += PositiveHealthChange(before, after);
                outer->independentChild[0] = true;
                break;
            }
            if (applied > 0) {
                outer->restorations[std::countr_zero(mask)].Observe(source->GetFormID(), delta);
                return;
            }
            outer->info.clippedAtZero += NativeClippedLoss(before, after, applied);
            if (source) {
                outer->info.healthSource.Observe(source->GetFormID());
                outer->info.healthWitnessDelta += delta;
            }
            return;
        }
        if (applied > 0) return;
        Raw raw{};
        raw.resourceCaller = caller;
        raw.channel = Channel::health;
        raw.av = AV::kHealth;
        raw.target = actor->GetFormID();
        raw.source = source ? source->GetFormID() : 0;
        raw.before = before;
        raw.after = after;
        raw.delta = delta;
        raw.effective = PositiveHealthChange(before, after);
        raw.requested = applied;
        raw.maximum = raw.previousMaximum = actor->GetActorValueMax(AV::kHealth);
        raw.nativeHealthWrite = true;
        ObserveAttack(source, raw);
        Push(raw);
    }

    static void Run(RE::Actor* actor, AV value, float before, float applied, RE::Actor* source)
    {
        if (Capturing()) {
            std::uintptr_t caller{};
#if defined(_MSC_VER) && defined(_M_X64)
            if ((resourceProbeEnabled || compatibilitySamples) && !source) caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
#endif
            Observe(actor, value, before, applied, source, caller);
        }
        original(actor, value, before, applied, source);
    }
};

enum class SettlementSeat : std::size_t {
    characterHealth, playerHealth, characterValue, playerValue,
    valueEffect, dualValueEffect, peakValueEffect, absorbEffect,
    accumulatingEffect, targetEffect, conditionsEffect, count
};
static_assert(static_cast<std::size_t>(SettlementSeat::count) == captureSeatCount);

constexpr std::size_t Index(SettlementSeat seat)
{
    return static_cast<std::size_t>(seat);
}

template <SettlementSeat Seat>
struct ObserveHealthDamage {
    static inline void (*original)(RE::Actor*, RE::Actor*, float){};

    static void Run(RE::Actor* target, RE::Actor* attacker, float requested)
    {
        if (Capturing() && target) {
            Raw damage{.source = attacker ? attacker->GetFormID() : 0, .av = AV::kHealth,
                .channel = Channel::health, .requested = requested};
#if defined(_MSC_VER) && defined(_M_X64)
            if ((resourceProbeEnabled || compatibilitySamples) && !attacker) damage.resourceCaller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
#endif
            ObserveAttack(attacker, damage);
            Transaction settlement{target, Mask(AV::kHealth), damage};
            original(target, attacker, requested);
            return;
        }
        original(target, attacker, requested);
    }
};

const ExternalResourceSite* ExternalResourceAt(std::uintptr_t caller)
{
    if (externalResourceSites.empty() || !caller) return nullptr;
    const auto site = std::ranges::lower_bound(externalResourceSites, caller, {}, &ExternalResourceSite::caller);
    return site != externalResourceSites.end() && site->caller == caller ? &*site : nullptr;
}

const CombatResourcePath* CombatResourceAt(std::uintptr_t writer, float change)
{
    const auto gain = change > 0 ? 1 : 0;
    if (!writer || writer != combatResourceWriters[gain] || !combatPathAvailable[gain]) return nullptr;
    void* frames[8]{};
    const auto n = CaptureStackBackTrace(0, 8, frames, nullptr);
    for (unsigned i = 0; i + 1 < n; ++i) {
        if (reinterpret_cast<std::uintptr_t>(frames[i]) != writer) continue;
        const auto parent = reinterpret_cast<std::uintptr_t>(frames[i + 1]);
        for (const auto& path : combatResourcePaths)
            if (path.writer == writer && path.parent == parent && ResourceDirectionMatches(path.origin, change)) return &path;
        break;
    }
    return nullptr;
}

template <SettlementSeat Seat>
struct ObserveValueChange {
    static inline void (*original)(RE::ActorValueOwner*, RE::ACTOR_VALUE_MODIFIER, AV, float){};

    static void Run(RE::ActorValueOwner* owner, RE::ACTOR_VALUE_MODIFIER modifier, AV value, float requested)
    {
        if (Capturing() && owner) {
            if (const auto watched = Mask(value)) {
                // Use engine RTTI to recover the complete object from its secondary base.
                // No fixed Actor member offset is needed across SE and AE.
                if (auto* actor = skyrim_cast<RE::Actor*>(owner)) {
                    if (modifier != RE::ACTOR_VALUE_MODIFIER::kDamage) {
                        if (modifier == RE::ACTOR_VALUE_MODIFIER::kPermanent || modifier == RE::ACTOR_VALUE_MODIFIER::kTemporary) {
                            Transaction capacity{actor, watched, Raw{.av = value, .requested = requested,
                                .capacityModifier = static_cast<std::int8_t>(modifier)}};
                            original(owner, modifier, value, requested);
                            return;
                        }
                        original(owner, modifier, value, requested);
                        return;
                    }
                    auto origin = ResourceOrigin::unknown;
                    std::uintptr_t resourceCaller{};
                    const CombatResourcePath* combatPath{};
#if defined(_MSC_VER) && defined(_M_X64)
                    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
                    if (requested > 0 && IsRegeneration(caller, value)) origin = ResourceOrigin::regeneration;
                    if (value == AV::kMagicka) {
                        if (requested < 0 && (caller == spellResourceCallers.cast || caller == spellResourceCallers.concentration))
                            origin = ResourceOrigin::spellCost;
                        if (requested > 0 && caller == spellResourceCallers.refund) origin = ResourceOrigin::spellRefund;
                        if (requested > 0 && caller == extraResourceCallers.spellAbsorption) origin = ResourceOrigin::spellAbsorption;
                    }
                    if (value == AV::kStamina && requested < 0) {
                        if (caller == extraResourceCallers.sprint) origin = ResourceOrigin::sprintCost;
                        else if (caller == extraResourceCallers.attack) origin = ResourceOrigin::attackCost;
                        else if (caller == extraResourceCallers.block) origin = ResourceOrigin::blockCost;
                    }
                    if (origin == ResourceOrigin::unknown) {
                        resourceCaller = caller;
                        if (value == AV::kStamina) combatPath = CombatResourceAt(caller, requested);
                        if (combatPath) origin = combatPath->origin;
                        else if (value != AV::kHealth) {
                            if (const auto* rule = ExternalResourceAt(caller);
                                rule && rule->value == value && ResourceDirectionMatches(rule->origin, requested)) origin = rule->origin;
                        }
                    }
#endif
                    Transaction settlement{actor, watched,
                        Raw{.resourceCaller = resourceCaller, .combatPath = combatPath, .av = value, .resourceOrigin = origin, .requested = requested}};
                    original(owner, modifier, value, requested);
                    return;
                }
            }
        }
        original(owner, modifier, value, requested);
    }
};

template <SettlementSeat Seat>
struct ObserveEffectChange {
    using Effect = RE::ValueModifierEffect;
    static inline void (*original)(Effect*, RE::Actor*, float, AV){};

    static void Run(Effect* effect, RE::Actor* target, float requested, AV value)
    {
        if (!Capturing() || !effect || !target) {
            original(effect, target, requested, value);
            return;
        }
        const auto applied = value == AV::kNone ? effect->actorValue : value;
        const auto* setting = effect->GetBaseObject();
        auto watched = Mask(applied);
        auto declared = setting ? Mask(setting->data.primaryAV) : 0;
        if constexpr (Seat == SettlementSeat::dualValueEffect) {
            if (setting) {
                const auto secondary = Mask(setting->data.secondaryAV);
                watched |= secondary;
                declared |= secondary;
            }
        }
        if (!watched) {
            original(effect, target, requested, value);
            return;
        }
        const auto caster = effect->caster.get();
        const auto* spell = effect->spell;
        const auto* holder = effect->target == target->AsMagicTarget() ? target :
            effect->target ? effect->target->GetTargetStatsObject() : nullptr;
        std::uintptr_t caller{};
#if defined(_MSC_VER) && defined(_M_X64)
        if (resourceProbeEnabled) caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
#endif
        const Raw change{.resourceCaller = caller, .effectSlot = reinterpret_cast<std::uintptr_t>(effect),
            .source = caster ? caster->GetFormID() : 0, .spell = spell ? spell->GetFormID() : 0,
            .effect = setting ? setting->GetFormID() : 0, .effectHolder = holder ? holder->GetFormID() : 0,
            .casterHandle = caster ? 0u : effect->caster.native_handle(),
            .av = applied, .channel = Channel::effect,
            .requested = requested, .configuredMagnitude = effect->effect ? effect->effect->effectItem.magnitude : 0,
            .activeMagnitude = effect->magnitude, .effectAge = effect->elapsedSeconds,
            .effectFlags = setting ? setting->data.flags.underlying() : 0,
            .declaredValues = declared, .runtimeValues = Mask(effect->actorValue), .instance = effect->usUniqueID,
            .periodic = effect->duration > 0 || (spell && spell->GetCastingType() == RE::MagicSystem::CastingType::kConcentration),
            .hostileEffect = setting && (setting->IsHostile() || setting->IsDetrimental()),
            .absorb = setting && setting->GetArchetype() == RE::EffectArchetypes::ArchetypeID::kAbsorb};
        Transaction settlement{target, watched, change, effect};
        original(effect, target, requested, value);
    }
};

struct HitEvents final : RE::BSTEventSink<RE::TESHitEvent> {
    RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* hit, RE::BSTEventSource<RE::TESHitEvent>*) override
    {
        // A TESHitEvent also fires on terrain and activators. Only an actor
        // victim can corroborate our contact/AV records. Keep non-actor causes.
        if (hit && hit->target && hit->cause && hit->target->Is(RE::FormType::ActorCharacter)) {
            Raw raw{};
            raw.channel = Channel::hit;
            raw.target = hit->target->GetFormID();
            raw.source = hit->cause->GetFormID();
            raw.spell = hit->source;
            raw.projectile = hit->projectile;
            raw.blocked = hit->flags.any(RE::TESHitEvent::Flag::kHitBlocked);
            raw.sneak = hit->flags.any(RE::TESHitEvent::Flag::kSneakAttack);
            raw.power = hit->flags.any(RE::TESHitEvent::Flag::kPowerAttack);
            raw.bash = hit->flags.any(RE::TESHitEvent::Flag::kBashAttack);
            Push(raw);
        }
        return RE::BSEventNotifyControl::kContinue;
    }
} hitEvents;

void SnapshotHit(const RE::HitData* data, Raw& raw)
{
    using F = RE::HitData::Flag;
    raw.hitFlags = data->flags.underlying();
    raw.critical = data->flags.any(F::kCritical);
    raw.blocked = data->flags.any(F::kBlocked, F::kBlockWithWeapon);
    raw.sneak = data->flags.any(F::kSneakAttack);
    raw.power = data->flags.any(F::kPowerAttack);
    raw.bash = data->flags.any(F::kBash, F::kTimedBash);
    raw.weaponContact = !data->flags.any(F::kExplosion) &&
        (data->weapon || data->attackData || raw.bash || data->flags.any(F::kMeleeAttack));
    raw.hitWeapon = data->weapon ? data->weapon->GetFormID() : 0;
    raw.ranged = data->weapon && data->weapon->IsRanged() && !raw.bash;
    if (data->attackData) {
        std::string_view(data->attackData->event.c_str()).copy(raw.attackEvent.data(),raw.attackEvent.size()-1);
    }
    const auto* attackSpell = data->attackData ? data->attackData->data.attackSpell : nullptr;
    if (!attackSpell || !data->attackDataSpell || attackSpell == data->attackDataSpell) {
        if (data->attackDataSpell) attackSpell = data->attackDataSpell;
        if (attackSpell) raw.attackSpell = attackSpell->GetFormID();
    }
    raw.physical = data->physicalDamage;
    raw.hitTotal = data->totalDamage;
    raw.resistedPhysical = data->resistedPhysicalDamage;
    raw.resistedTyped = data->resistedTypedDamage;
    raw.reflected = data->reflectedDamage;
    raw.percentBlocked = data->percentBlocked;
}

// Sample at the swing, contact or physical write, before deferred journal processing.
bool SnapshotMelee(RE::Actor* source, RE::Actor* victim, Raw& raw)
{
    raw.unarmed = true;
    if (!SceneReady(source)) return false;
    const auto origin = source->GetPosition();
    const auto focus = source->GetActorRuntimeData().currentCombatTarget.get();
    if (SceneReady(focus.get())) {
        raw.meleeFocus = focus->GetFormID();
        raw.focusDistance = origin.GetDistance(focus->GetPosition());
    }
    if (SceneReady(victim)) raw.victimDistance = origin.GetDistance(victim->GetPosition());
    return !focus || raw.meleeFocus != 0;
}

void AddMeleeEvidence(Json& row, const Raw& raw)
{
    if (!raw.unarmed) return;
    row["unarmed"] = true;
    row["combat_target"] = raw.meleeFocus;
    if (raw.focusDistance >= 0.f) row["target_distance"] = raw.focusDistance;
    if (raw.victimDistance >= 0.f) row["victim_distance"] = raw.victimDistance;
    if (raw.channel == Channel::contact || raw.exactPhysical)
        row["hit_hand"] = MeleeHandName((raw.hitFlags & static_cast<std::uint32_t>(RE::HitData::Flag::kLeftHand)) ?
            MeleeHand::left : MeleeHand::right);
}

#ifdef PARTY_PHYSICAL_ENTRY
extern "C" bool PartyPhysicalEntry(RE::Actor*, float, RE::Actor*, bool);
extern "C" bool PartyPhysicalEntrySE(RE::Actor*, float, RE::Actor*, bool);
bool (*physicalOriginal)(RE::Actor*, float, RE::Actor*, bool){};
extern "C" bool PartyObservePhysical(RE::Actor* target, float value, RE::Actor* source, bool flag, RE::HitData* data)
{
    if (!Capturing() || !target || !source || !data || data->flags.any(RE::HitData::Flag::kPredictDamage) ||
        data->target.get().get() != target || data->aggressor.get().get() != source)
        return physicalOriginal(target, value, source, flag);
    Raw raw{};
    raw.channel = Channel::health;
    raw.av = AV::kHealth;
    raw.source = source->GetFormID();
    raw.exactPhysical = true;
    SnapshotHit(data, raw);
    if (!raw.weaponContact) return physicalOriginal(target, value, source, flag);
    if (!raw.bash && data->weapon && data->weapon->IsHandToHandMelee()) SnapshotMelee(source, target, raw);
    Transaction observed{target, Mask(AV::kHealth), raw};
    return physicalOriginal(target, value, source, flag);
}
#endif

// The engine passes the current contact to AIProcess before it dispatches TESHitEvent.
struct NativeContact {
    static inline void (*original)(RE::AIProcess*, RE::HitData*){};
    static void Run(RE::AIProcess* process, RE::HitData* data)
    {
        if (Capturing() && data && !data->flags.any(RE::HitData::Flag::kPredictDamage)) {
            const auto victim = data->target.get();
            const auto source = data->aggressor.get();
            // HitData belongs to the engine callback, including on a worker.
            // Only compare the pinned victim's process identity here. Do not
            // follow that pointer or query its scene to accept a contact.
            if (source && victim && process && victim->GetActorRuntimeData().currentProcess == process) {
                Raw raw{};
                raw.channel = Channel::contact;
                raw.target = victim->GetFormID();
                raw.source = source->GetFormID();
                SnapshotHit(data, raw);
                if (raw.weaponContact && !raw.bash && data->weapon && data->weapon->IsHandToHandMelee())
                    SnapshotMelee(source.get(), victim.get(), raw);
                raw.spell = raw.hitWeapon;
                Push(raw);
            }
        }
        original(process, data);
    }
};

constexpr bool IsAttackAttempt(SKSE::ActionEvent::Type type)
{
    using Type = SKSE::ActionEvent::Type;
    return type == Type::kWeaponSwing || type == Type::kBowRelease;
}
static_assert(IsAttackAttempt(SKSE::ActionEvent::Type::kWeaponSwing) && IsAttackAttempt(SKSE::ActionEvent::Type::kBowRelease));
static_assert(!IsAttackAttempt(SKSE::ActionEvent::Type::kSpellFire) && !IsAttackAttempt(SKSE::ActionEvent::Type::kVoiceFire));

struct AttackAttempts final : RE::BSTEventSink<SKSE::ActionEvent> {
    RE::BSEventNotifyControl ProcessEvent(const SKSE::ActionEvent* event, RE::BSTEventSource<SKSE::ActionEvent>*) override
    {
        using Type = SKSE::ActionEvent::Type;
        if (Capturing() && event && event->actor && IsAttackAttempt(event->type.get())) {
            Raw raw{};
            raw.channel = Channel::attempt;
            raw.source = event->actor->GetFormID();
            raw.spell = event->sourceForm ? event->sourceForm->GetFormID() : 0;
            raw.ranged = event->type == Type::kBowRelease;
            using Slot = SKSE::ActionEvent::Slot;
            if (!raw.ranged && (event->slot == Slot::kLeft || event->slot == Slot::kRight)) {
                raw.meleeSignal = {MeleeMarker::skseSwing, event->slot == Slot::kLeft ? MeleeHand::left : MeleeHand::right};
                if (event->sourceForm || SceneReady(event->actor)) {
                    auto* item = event->sourceForm ? event->sourceForm :
                        event->actor->GetEquippedObject(event->slot == Slot::kLeft);
                    auto* weapon = item ? item->As<RE::TESObjectWEAP>() : nullptr;
                    if (!item || (weapon && weapon->IsHandToHandMelee())) SnapshotMelee(event->actor, nullptr, raw);
                }
            }
            Push(raw);
        }
        return RE::BSEventNotifyControl::kContinue;
    }
} attackAttempts;

struct MeleeGraphEvents final : RE::BSTEventSink<RE::BSAnimationGraphEvent> {
    RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* event,
        RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
    {
        if (Capturing() && event && event->holder) {
            const auto signal = MeleeGraphSignal(event->tag.c_str());
            if (signal.marker != MeleeMarker::none) {
                Raw raw{.source = event->holder->GetFormID(), .meleeSignal = signal, .channel = Channel::graphAttempt};
                if (signal.marker == MeleeMarker::onset)
                    std::string_view(event->tag.c_str()).copy(raw.attackEvent.data(), raw.attackEvent.size() - 1);
                if (signal.marker == MeleeMarker::onset || signal.marker == MeleeMarker::preHit || MeleeRelease(signal)) {
                    if (GetCurrentThreadId() == captureGameThread.load(std::memory_order_relaxed)) {
                        if (auto* actor = event->holder->As<RE::Actor>()) {
                            raw.exactMeleeTarget = SnapshotMelee(actor, nullptr, raw);
                        }
                    }
                }
                Push(raw);
            }
        }
        return RE::BSEventNotifyControl::kContinue;
    }
} meleeGraphEvents;

struct DeathEvents final : RE::BSTEventSink<RE::TESDeathEvent> {
    RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* event, RE::BSTEventSource<RE::TESDeathEvent>*) override
    {
        if (event && event->dead && event->actorDying) {
            Raw raw{};
            raw.channel = Channel::death;
            raw.target = event->actorDying->GetFormID();
            raw.source = event->actorKiller ? event->actorKiller->GetFormID() : 0;
            Push(raw);
        }
        return RE::BSEventNotifyControl::kContinue;
    }
} deathEvents;

// A real Form deletion differs from a death, unload or temporary loss of 3D.
// Copy only the identifier; no lookup or dereference from the event sink.
struct DeletedForms final : RE::BSTEventSink<RE::TESFormDeleteEvent> {
    RE::BSEventNotifyControl ProcessEvent(const RE::TESFormDeleteEvent* event,
        RE::BSTEventSource<RE::TESFormDeleteEvent>*) override
    {
        if (Capturing() && event && event->formID >= 0xFF000000u && event->formID != 0xFFFFFFFFu)
            Push(Raw{.target = event->formID, .channel = Channel::formDeleted});
        return RE::BSEventNotifyControl::kContinue;
    }
} deletedForms;

void SnapshotApplicationCaster(RE::TESObjectREFR* caster, Raw& raw)
{
    if (!caster) return;
    raw.sourceRef = caster->GetFormID();
    if (caster->As<RE::Actor>()) {
        raw.source = raw.sourceRef;
        return;
    }
    if (const auto* base = caster->GetBaseObject()) raw.carrier = base->GetFormID();
    NativeActorEvidence owner;
    if (const auto* cause = caster->GetActorCause()) {
        if (const auto actor = cause->actor.get()) owner.Observe(actor->GetFormID());
    }
    if (const auto* projectile = caster->As<RE::Projectile>()) {
        const auto shooter = projectile->GetProjectileRuntimeData().shooter.get();
        if (shooter && shooter->As<RE::Actor>()) owner.Observe(shooter->GetFormID());
    } else if (const auto* explosion = caster->AsExplosion()) {
        if (const auto actor = explosion->GetExplosionRuntimeData().actorOwner.get()) owner.Observe(actor->GetFormID());
    } else if (const auto* hazard = caster->As<RE::Hazard>()) {
        if (const auto actor = hazard->GetHazardRuntimeData().ownerActor.get()) owner.Observe(actor->GetFormID());
    }
    raw.source = owner.conflict ? 0 : owner.actor;
}

struct EffectApplications final : RE::BSTEventSink<RE::TESMagicEffectApplyEvent> {
    RE::BSEventNotifyControl ProcessEvent(const RE::TESMagicEffectApplyEvent* event,
        RE::BSTEventSource<RE::TESMagicEffectApplyEvent>*) override
    {
        if (Capturing() && event && event->target && event->magicEffect) {
            Raw raw{};
            raw.channel = Channel::application;
            raw.target = event->target->GetFormID();
            SnapshotApplicationCaster(event->caster.get(), raw);
            raw.effect = event->magicEffect;
            Push(raw);
        }
        return RE::BSEventNotifyControl::kContinue;
    }
} effectApplications;

struct EffectLifetimeEvents final : RE::BSTEventSink<RE::TESActiveEffectApplyRemoveEvent> {
    RE::BSEventNotifyControl ProcessEvent(const RE::TESActiveEffectApplyRemoveEvent* event,
        RE::BSTEventSource<RE::TESActiveEffectApplyRemoveEvent>*) override
    {
        if (Capturing() && event && event->target && event->activeEffectUniqueID) {
            Raw raw{};
            raw.channel = event->isApplied ? Channel::effectStart : Channel::effectEnd;
            raw.target = event->target->GetFormID();
            raw.instance = event->activeEffectUniqueID;
            if (event->isApplied) SnapshotApplicationCaster(event->caster.get(), raw);
            Push(raw);
        }
        return RE::BSEventNotifyControl::kContinue;
    }
} effectLifetimes;

struct FollowerEvents final : RE::BSTEventSink<SKSE::ModCallbackEvent> {
    RE::BSEventNotifyControl ProcessEvent(const SKSE::ModCallbackEvent* event, RE::BSTEventSource<SKSE::ModCallbackEvent>*) override
    {
        if (!event || !event->sender || !Capturing()) return RE::BSEventNotifyControl::kContinue;
        Raw raw{};
        const std::string_view name = event->eventName.c_str();
        if (name == "V7PartyMeter_Resource") raw.channel = Channel::scriptResource;
        else if (name == "V7PartyMeter_MiraakSplatter") raw.channel = Channel::scriptSplatter;
        else if (name == "SkyrimPartyMeter_ResourceWrite") raw.channel = Channel::externalResource;
        else return RE::BSEventNotifyControl::kContinue;
        raw.source = event->sender->GetFormID();
        const std::string_view payload = event->strArg.c_str();
        raw.truncated = payload.size() >= raw.scriptPayload.size();
        payload.copy(raw.scriptPayload.data(), raw.scriptPayload.size() - 1);
        raw.requested = event->numArg;
        Push(raw);
        return RE::BSEventNotifyControl::kContinue;
    }
} followerEvents;

void ProbeUnknownResourceWrite(const Json& row, std::uintptr_t caller);
void FlushResourceProbe(Time time, bool boundary = false);

// TEMP PM-GAP-01. Runs in the ordered consumer, never in a gameplay hook.
void ProbeHealthContinuity(const Json& line)
{
    static HealthGapProbe gap;
    const auto& kind = line.at("type");
    if (kind=="boundary" || kind=="diagnostic" || (kind=="clock" && line.value("paused",false))) {
        gap.Reset();
        return;
    }
    if (gap.Full() || !meter.Current()) return;
    if (kind=="form_deleted" || (kind=="observation" && line.value("av",std::string{})=="health")) {
        gap.Forget(meter.ReportId(line.value("target",0u)));
        return;
    }
    if (kind!="settlement" || line.at("av")!="health") return;
    const auto id = meter.ReportId(line.at("target").get<Id>());
    const auto& fight = *meter.Current();
    if (!fight.enemies.contains(id)) return;
    HealthGapProbe::Write row{line.at("t").get<Time>(),line.at("seq").get<std::uint64_t>(),
        line.at("before").get<double>(),line.at("after").get<double>(),line.at("maximum").get<double>()};
    if (std::abs(row.maximum-line.value("maximum_before",row.maximum))>.05 ||
        std::abs(row.after-row.before-line.value("measured_delta",row.after-row.before))>.05) {
        gap.Forget(id);
        return;
    }
    const auto old = gap.Observe(fight.id,id,row);
    if (!old) return;
    SKSE::log::info("[field-gap] fight={} actor={:08X} seq={}->{} dt_ms={} prior_after={} before={} "
        "difference={} max={} after={} source={:08X} spell={:08X} effect={:08X} contact={}",
        fight.id,id,old->seq,row.seq,row.time-old->time,old->after,row.before,row.before-old->after,
        row.maximum,row.after,line.value("source",0u),line.value("spell",0u),line.value("effect",0u),
        line.value("hit_seq",std::uint64_t{}));
}

CombatPause ReadCombatPause(RE::UI* ui)
{
    auto* main = RE::Main::GetSingleton();
    const auto* timer = RE::BSTimer::GetSingleton();
    return {ui && ui->GameIsPaused(), ui && ui->IsMenuOpen("Loading Menu"),
        main && main->GetRuntimeData().freezeTime, timer ? timer->pauseCount : 0u};
}

#include "VmClockProbe.inl"

void Emit(Json& line)
{
    if (fieldProbeEnabled) ProbeHealthContinuity(line);
    if (resourceProbeEnabled) {
        const auto marker = line.find("_probe_caller");
        if (marker != line.end()) {
            const auto caller = marker->get<std::uintptr_t>();
            line.erase(marker);
            meter.Ingest(line);
            ProbeUnknownResourceWrite(line, caller);
            return;
        }
    }
    const bool pauseMarker = line.at("type") == "clock" && line.contains("paused");
    if (pauseMarker) {
        static bool wasPaused{};
        const bool pause = line.at("paused").get<bool>();
        if (pause != wasPaused) {
            SKSE::log::info("[meter-clock] wall_ms={} paused={}", line.at("t").get<Time>(), pause);
            wasPaused = pause;
        }
    }
    const auto ticket = pauseMarker && vmClockAudit.enabled ? line.value("_vm_clock",std::uint64_t{}) : 0;
    if (ticket) line.erase("_vm_clock");
    if (vmClockAudit.enabled && line.at("type") == "boundary") vmClockAudit.probe.Reset();
    meter.Ingest(std::move(line));
    if (ticket) vmClockAudit.Emit(ticket,meter);
}

void Record(Json line)
{
    if (line.at("type") == "boundary" || line.at("type") == "header") {
        followerEvidence.Flush(line.value("t", Time{}), Emit, true);
        followerEvidence.Clear();
        if (resourceProbeEnabled && line.at("type") == "boundary") FlushResourceProbe(line.at("t"), true);
        Emit(line);
    } else if (!followerEvidence.Push(std::move(line))) {
        meter.RejectTimestamp();
        if (meter.Diagnostics().at("invalid_timestamp") == 1)
            SKSE::log::warn("[capture] dropped event reason=invalid_timestamp");
    }
}

void Diagnostic(Time time, std::string_view reason, unsigned count = 1)
{
    Record({{"type", "diagnostic"}, {"t", time}, {"reason", reason}, {"count", count}});
}

std::string Name(RE::TESForm* form)
{
    if (!form) return {};
    if (auto* actor = form->As<RE::Actor>()) {
        if (SceneReady(actor)) {
            if (const auto* title = actor->GetDisplayFullName()) return title;
        }
        form = actor->GetBaseObject();
        if (!form) return {};
    }
    if (auto* name = form->As<RE::TESFullName>()) return name->fullName.c_str();
    return {};
}

std::map<Id, Id> shoutByVoiceSpell;
const RE::TESFaction* currentFollower{};
const RE::TESFaction* dismissedFollower{};
struct V7Skills {
    Id benor{}, marcus{}, miraak{}, scorch{}, drain{}, drainListener{}, healOther{}, healingHands{};
    Id rescue{}, rescueAfterglow{}, rescueInstant{}, rescueRecipient{}, miraakRoot{}, miraakLauncher{}, miraakImpact{}, miraakDamage{};
} v7;

void IndexForms()
{
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!data) return;
    currentFollower = data->LookupForm<RE::TESFaction>(0x5C84E, "Skyrim.esm");
    dismissedFollower = data->LookupForm<RE::TESFaction>(0x5C84C, "Skyrim.esm");
    const auto id = [](const RE::TESForm* form) -> Id { return form ? form->GetFormID() : 0; };
    constexpr std::string_view benor = "V7 - Benor Combat.esp";
    constexpr std::string_view marcus = "V7 - Marcus Combat.esp";
    constexpr std::string_view miraak = "Miraak - V7 Personal Gameplay.esp";
    v7.benor = id(data->LookupForm<RE::TESNPC>(0x135E8, "Skyrim.esm"));
    v7.marcus = id(data->LookupForm<RE::TESNPC>(0xD62, "MarcusHealerFollower.esp"));
    v7.miraak = id(data->LookupForm<RE::TESNPC>(0x36C9, "MiraakFollower.esp"));
    v7.scorch = id(data->LookupForm<RE::EffectSetting>(0x856, benor));
    v7.drain = id(data->LookupForm<RE::SpellItem>(0xD66, benor));
    v7.drainListener = id(data->LookupForm<RE::EffectSetting>(0xD67, benor));
    v7.healOther = id(data->LookupForm<RE::SpellItem>(0x878, marcus));
    v7.healingHands = id(data->LookupForm<RE::SpellItem>(0x879, marcus));
    v7.rescue = id(data->LookupForm<RE::SpellItem>(0x860, marcus));
    v7.rescueAfterglow = id(data->LookupForm<RE::SpellItem>(0x862, marcus));
    v7.rescueInstant = id(data->LookupForm<RE::EffectSetting>(0xEF8, marcus));
    v7.rescueRecipient = id(data->LookupForm<RE::EffectSetting>(0x873, marcus));
    v7.miraakRoot = id(data->LookupForm<RE::SpellItem>(0xB30, miraak));
    v7.miraakLauncher = id(data->LookupForm<RE::EffectSetting>(0xB31, miraak));
    v7.miraakImpact = id(data->LookupForm<RE::SpellItem>(0xB33, miraak));
    v7.miraakDamage = id(data->LookupForm<RE::EffectSetting>(0xB34, miraak));
    for (auto* shout : data->GetFormArray<RE::TESShout>()) {
        if (!shout || shout->IsDeleted()) continue;
        const auto shoutId = shout->GetFormID();
        for (const auto& variation : shout->variations) {
            const auto* spell = variation.spell;
            if (!spell || spell->GetSpellType() != RE::MagicSystem::SpellType::kVoicePower) continue;
            const auto [found, inserted] = shoutByVoiceSpell.try_emplace(spell->GetFormID(), shoutId);
            if (!inserted && found->second != shoutId) found->second = 0;
        }
    }
}

void RecordFollowerHint(const Raw& raw)
{
    const bool resource = raw.channel == Channel::scriptResource;
    const bool external = raw.channel == Channel::externalResource;
    const auto event = external ? ScriptEvent::resourceWrite : resource ? ScriptEvent::resource : ScriptEvent::splatter;
    const std::string_view payload = raw.scriptPayload.data();
    auto hint = raw.truncated ? Json{} : DecodeFollowerEvent(event, raw.source, payload, raw.requested);
    const auto* sender = RE::TESForm::LookupByID<RE::Actor>(raw.source);
    const auto* base = sender ? sender->GetActorBase() : nullptr;
    const auto actor = base ? base->GetFormID() : 0;
    if (!hint.is_null() && external) {
        const auto spell = hint.at("skill_spell").get<Id>(), effect = hint.at("listener_effect").get<Id>();
        auto* magic = spell ? RE::TESForm::LookupByID<RE::MagicItem>(spell) : nullptr;
        auto* setting = effect ? RE::TESForm::LookupByID<RE::EffectSetting>(effect) : nullptr;
        if (sender && (!spell || magic) && (!effect || setting)) {
            const auto name = Name(magic ? static_cast<RE::TESForm*>(magic) : setting);
            hint["skill_text"] = name.empty() ? TextRef("combat.skill.magic") : Json(name);
        } else hint = nullptr;
    } else if (!hint.is_null() && resource) {
        const auto skill = hint.at("script_skill").get<std::string>();
        const bool benor = skill == "benor_fist_drain";
        const bool channeled = skill == "marcus_healing_hands_self";
        const auto spell = benor ? v7.drain : channeled ? v7.healingHands : v7.healOther;
        if (spell && actor && actor == (benor ? v7.benor : v7.marcus)) {
            hint["skill_spell"] = spell;
            hint["listener_effect"] = benor ? v7.drainListener : 0;
            hint["skill_text"] = TextRef(benor ? "combat.skill.fist_drain" :
                channeled ? "combat.skill.healing_hands_self" : "combat.skill.heal_other_self");
        } else hint = nullptr;
    } else if (!hint.is_null() && (!actor || actor != v7.miraak ||
        hint.at("root_spell") != v7.miraakRoot || hint.at("impact_spell") != v7.miraakImpact)) {
        hint = nullptr;
    }
    if (hint.is_null()) {
        Diagnostic(raw.time, "rejected_script_hint");
        hint = {{"kind", "rejected_script_hint"}, {"source", raw.source}, {"truncated", raw.truncated}};
    }
    hint["type"] = "hint";
    hint["t"] = raw.time;
    hint["seq"] = raw.seq;
    hint["event_name"] = external ? "SkyrimPartyMeter_ResourceWrite" : resource ? "V7PartyMeter_Resource" : "V7PartyMeter_MiraakSplatter";
    hint["payload"] = payload;
    hint["num_arg"] = std::isfinite(raw.requested) ? Json(raw.requested) : Json{};
    Record(std::move(hint));
}

bool Team(RE::Actor* actor)
{
    if (!actor) return false;
    if (actor->IsPlayerRef() || actor->IsPlayerTeammate()) return true;
    // Some AI packages temporarily clear the teammate bit while casting.
    // Only the game-thread roster poll may inspect the live faction state.
    return RetainFollower(*actor, currentFollower, dismissedFollower, meter, SceneReady,
        [] { return RE::PlayerCharacter::GetSingleton(); });
}

struct MeleeGraphContext {
    Time at{};
    Id target{};
    float distance{-1.f};
    unsigned unarmedHands{};
    bool bash{}, power{};
    std::array<char, 64> attack{};
};

struct MeleeGraphWatch {
    RE::BSTSmartPointer<RE::BShkbAnimationGraph> graph;
    std::optional<MeleeGraphContext> previous, current;
    MeleeAttempts attempts;
    struct Onset {
        Time at;
        MeleeGraphContext sample;
        std::array<char, 64> tag;
        MeleeHand hand;
    };
    std::optional<Onset> onset;
    std::uint64_t phaseAttempt{};
    bool reported{}, reportedRejected{};

    bool HasOnset(Time at) const { return onset && at >= onset->at && at - onset->at <= 1200; }
};

// Watch state lives on the game thread. A callback on another thread only queues IDs and markers.
// Do not release engine objects from a C++ static destructor after Skyrim has torn down its allocator.
auto& meleeWatches = *new std::map<Id, MeleeGraphWatch>;
unsigned meleeAttachLogCount{}, meleeMarkerLogCount{}, meleeRejectedLogCount{};

void SetMeleeGraph(MeleeGraphWatch& watch, RE::BSTSmartPointer<RE::BShkbAnimationGraph> graph)
{
    if (watch.graph.get() == graph.get()) return;
    using GraphSource = RE::BSTEventSource<RE::BSAnimationGraphEvent>;
    if (watch.graph) static_cast<GraphSource*>(watch.graph.get())->RemoveEventSink(&meleeGraphEvents);
    watch = {};
    watch.graph = std::move(graph);
    if (watch.graph) static_cast<GraphSource*>(watch.graph.get())->AddEventSink(&meleeGraphEvents);
}

// Diagnostics only. Never reuse a previous result to grant access.
std::map<Id, SceneState> lastScene;
unsigned sceneLogs{};
void NoteScene(Id id, SceneState state)
{
    if (sceneLogs >= 64) return;
    auto [it, added] = lastScene.try_emplace(id, state);
    if (!added && std::exchange(it->second, state) == state) return;
    constexpr std::array labels{"unavailable", "no_cell", "detached", "no_model", "changed", "ready"};
    ++sceneLogs;
    SKSE::log::info("[actor-scene] t={} actor={:08X} state={} had_graph={}", Now(), id,
        labels[static_cast<unsigned>(state)], meleeWatches.contains(id));
}

void ClearMeleeWatches()
{
    lastScene.clear();
    sceneLogs = 0;
    for (auto& [id, watch] : meleeWatches) SetMeleeGraph(watch, {});
    meleeWatches.clear();
}

unsigned UnarmedHands(RE::Actor& actor)
{
    const auto unarmed = [&](bool left) {
        const auto* item = actor.GetEquippedObject(left);
        const auto* weapon = item ? item->As<RE::TESObjectWEAP>() : nullptr;
        return !item || (weapon && weapon->IsHandToHandMelee());
    };
    return (unarmed(true) ? 1u : 0u) | (unarmed(false) ? 2u : 0u);
}

void RefreshMeleeWatches(bool full)
{
    if (full) std::erase_if(lastScene, [](const auto& item) { return !meter.InParty(item.first); });
    for (auto it = meleeWatches.begin(); it != meleeWatches.end();) {
        if (meter.InParty(it->first)) { ++it; continue; }
        SetMeleeGraph(it->second, {});
        it = meleeWatches.erase(it);
    }
    for (const auto& [key, member] : meter.Roster()) {
        const auto id = member.RuntimeId();
        auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
        const auto state = InspectScene(actor);
        NoteScene(id, state);
        const auto hands = state == SceneState::ready && !actor->IsDead() ? UnarmedHands(*actor) : 0u;
        auto it = meleeWatches.find(id);
        if (!hands || full || it == meleeWatches.end()) {
            RE::BSTSmartPointer<RE::BShkbAnimationGraph> graph;
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (hands && actor->GetAnimationGraphManager(manager) && manager) {
                const auto& data = manager->GetRuntimeData();
                const RE::BSSpinLockGuard lock(data.updateLock);
                if (data.activeGraph < manager->graphs.size()) graph = manager->graphs[data.activeGraph];
                else if (manager->graphs.size() == 1) graph = manager->graphs.front();
            }
            if (!graph || !SceneReady(actor)) {
                if (it != meleeWatches.end()) {
                    SetMeleeGraph(it->second, {});
                    meleeWatches.erase(it);
                }
                continue;
            }
            if (it == meleeWatches.end()) it = meleeWatches.try_emplace(id).first;
            if (it->second.graph.get() != graph.get()) {
                SetMeleeGraph(it->second, std::move(graph));
                if (resourceProbeEnabled && meleeAttachLogCount < 16) {
                    ++meleeAttachLogCount;
                    SKSE::log::info("[melee-graph] attached actor={:08X}", id);
                }
            }
        }
        auto& watch = it->second;
        Raw sample;
        SnapshotMelee(actor, nullptr, sample);
        const auto* process = SceneReady(actor) ? actor->GetHighProcess() : nullptr;
        const auto* attack = process ? process->attackData.get() : nullptr;
        if (attack) CopyAttack(*attack, sample);
        using Flag = RE::AttackData::AttackFlag;
        watch.previous = watch.current;
        watch.current = MeleeGraphContext{Now(), sample.meleeFocus, sample.focusDistance, hands,
            attack && attack->data.flags.any(Flag::kBashAttack), attack && attack->data.flags.any(Flag::kPowerAttack), sample.attackEvent};
    }
}

void RecordMeleeAttempt(Raw raw)
{
    const auto it = meleeWatches.find(raw.source);
    const bool graph = raw.channel == Channel::graphAttempt;
    const bool onset = raw.meleeSignal.marker == MeleeMarker::onset;
    const bool impact = raw.meleeSignal.marker == MeleeMarker::impact;
    if (raw.meleeSignal.marker == MeleeMarker::stop) {
        if (it == meleeWatches.end()) return;
        auto& watch = it->second;
        if (watch.phaseAttempt)
            Record({{"type","melee_phase_end"},{"t",raw.time},{"seq",raw.seq},{"source",raw.source},{"attempt_seq",watch.phaseAttempt}});
        watch.phaseAttempt = 0;
        watch.onset.reset();
        watch.attempts.ResetPhase();
        return;
    }
    if (impact) {
        if (it == meleeWatches.end()) return;
        auto& watch = it->second;
        if (const auto attempt = watch.attempts.Impact(raw.time)) {
            Record({{"type", "melee_release"}, {"seq", raw.seq}, {"t", raw.time}, {"source", raw.source},
                {"attempt_seq", attempt}, {"attack_hand", "unknown"}, {"release_evidence", "HitFrame"}});
            return;
        }
        if (watch.phaseAttempt || !watch.HasOnset(raw.time)) return;
    }
    const bool preHit = raw.meleeSignal.marker == MeleeMarker::preHit;
    const char* const marker = onset ? raw.attackEvent.data() : impact ? "HitFrame" : preHit ? "preHitFrame" :
        raw.meleeSignal.hand == MeleeHand::left ? "weaponLeftSwing" : "weaponSwing";
    const MeleeGraphContext* context{};
    if (graph) {
        if (it == meleeWatches.end()) return;
        auto& watch = it->second;
        if ((preHit || impact) && watch.HasOnset(raw.time)) raw.meleeSignal.hand = watch.onset->hand;
        const auto& sample = watch.current && watch.current->at <= raw.time ? watch.current : watch.previous;
        const bool fresh = sample && sample->at <= raw.time && raw.time - sample->at <= 350;
        const unsigned required = raw.meleeSignal.hand == MeleeHand::left ? 1u : raw.meleeSignal.hand == MeleeHand::right ? 2u : 3u;
        if (!fresh || sample->bash || (sample->unarmedHands & required) != required) {
            if (resourceProbeEnabled && !watch.reportedRejected && meleeRejectedLogCount < 16) {
                watch.reportedRejected = true;
                ++meleeRejectedLogCount;
                SKSE::log::info("[melee-graph] skipped actor={:08X} event={} reason={}", raw.source, marker,
                    !fresh ? "stale_or_missing_context" : sample->bash ? "bash" : "unarmed_hand_unconfirmed");
            }
            return;
        }
        context = &*sample;
        if (onset) {
            if (!watch.onset || raw.time - watch.onset->at > 8) {
                if (watch.phaseAttempt) watch.attempts.ResetPhase();
                watch.phaseAttempt = 0;
                watch.onset = MeleeGraphWatch::Onset{raw.time, *sample, raw.attackEvent, raw.meleeSignal.hand};
                if (raw.exactMeleeTarget) {
                    watch.onset->sample.at = raw.time;
                    watch.onset->sample.target = raw.meleeFocus;
                    watch.onset->sample.distance = raw.focusDistance;
                }
            }
            return;
        }
        raw.unarmed = true;
        if (!raw.exactMeleeTarget) {
            raw.meleeFocus = sample->target;
            raw.focusDistance = sample->distance;
        }
    }
    if (impact) {
        if (!it->second.attempts.KeepImpact(raw.meleeSignal.hand, raw.time, raw.seq)) return;
    } else if (raw.unarmed && it != meleeWatches.end() && !it->second.attempts.Keep(raw.meleeSignal, raw.time, raw.seq)) {
        if (const auto attempt = it->second.attempts.Related()) {
            Record({{"type", "melee_release"}, {"seq", raw.seq}, {"t", raw.time}, {"source", raw.source},
                {"attempt_seq", attempt}, {"attack_hand", MeleeHandName(raw.meleeSignal.hand)},
                {"release_evidence", graph ? marker : "skse_weapon_swing"}});
        }
        return;
    }
    Json row{{"type","attempt"},{"seq",raw.seq},{"t",raw.time},{"source",raw.source},{"form",raw.spell},{"ranged",raw.ranged}};
    AddMeleeEvidence(row, raw);
    if (raw.unarmed) {
        row["attempt_evidence"] = "skse_weapon_swing";
        row["attack_hand"] = MeleeHandName(raw.meleeSignal.hand);
        row["released"] = impact || MeleeRelease(raw.meleeSignal);
        row["contact_coverage"] = hitDataReady;
        if (it != meleeWatches.end()) {
            auto& watch = it->second;
            auto& pending = watch.onset;
            watch.phaseAttempt = 0;
            if (watch.HasOnset(raw.time) && (pending->hand == MeleeHand::unknown ||
                raw.meleeSignal.hand == MeleeHand::unknown || pending->hand == raw.meleeSignal.hand)) {
                watch.phaseAttempt = raw.seq;
                row["onset_t"] = pending->at;
                row["onset_event"] = pending->tag.data();
                row["onset_target"] = pending->sample.target;
                row["onset_sample_ms"] = pending->sample.at;
                if (pending->sample.distance >= 0.f) row["onset_distance"] = pending->sample.distance;
                pending.reset();
            }
        }
    }
    if (graph) {
        row["attempt_evidence"] = marker;
        row["target_sample_ms"] = raw.exactMeleeTarget ? raw.time : context->at;
        if (context->attack.front()) row["observed_attack_event"] = context->attack.data();
        row["observed_power"] = context->power;
        auto& watch = it->second;
        if (resourceProbeEnabled && !watch.reported && meleeMarkerLogCount < 16) {
            watch.reported = true;
            ++meleeMarkerLogCount;
            SKSE::log::info("[melee-graph] first_attempt actor={:08X} event={} target={:08X} sample_age_ms={}",
                raw.source, marker, raw.meleeFocus, raw.exactMeleeTarget ? 0 : raw.time - context->at);
        }
    }
    if (raw.unarmed && (impact || MeleeRelease(raw.meleeSignal))) row["release_evidence"] = row.at("attempt_evidence");
    Record(std::move(row));
}

// A distant teammate can be enumerated without a loaded model. Do not ask
// their process for a display name, stats or ownership until it is attached.
Json IdentityOnly(RE::Actor* actor)
{
    const auto id = actor->GetFormID();
    auto* base = actor->GetActorBase();
    Json row{{"id", id}, {"party", Team(actor)}, {"identity_only", true}};
    if (id >= 0xFF000000u) {
        if (base) row["base_id"] = base->GetFormID();
        row["ref_handle"] = actor->GetHandle().native_handle();
    }
    if (!meter.KnowsActor(id) || id >= 0xFF000000u) row["name"] = Name(base);
    return row;
}

Json Describe(RE::Actor* actor, RE::Actor* owner)
{
    Json row = {{"id", actor->GetFormID()}, {"name", Name(actor)}, {"party", Team(actor) && !owner}, {"level", actor->GetLevel()},
        {"max_health", actor->GetActorValueMax(AV::kHealth)}, {"owner", owner ? owner->GetFormID() : 0}};
    if (actor->GetFormID() >= 0xFF000000u) {
        if (const auto* base = actor->GetActorBase()) row["base_id"] = base->GetFormID();
        row["ref_handle"] = actor->GetHandle().native_handle();
        row["alive"] = !actor->IsDead() && actor->AsActorValueOwner()->GetActorValue(AV::kHealth) > 0;
    }
    if (actor->IsSummoned()) row["summoned"] = true;
    if (actor->AsActorState()->IsBleedingOut()) row["bleedout"] = true;
    return row;
}

// Some summons have a teammate flag but no commanding actor on their process.
// The caster's active summon effect carries the exact spawned actor handle.
struct SummonSample : NativeActorEvidence {
    std::optional<Time> remaining;
};
void CollectSummons(RE::Actor* holder, std::map<Id, SummonSample>& summons,
    std::map<Id, SummonSample>& ended)
{
    if (!SceneReady(holder)) return;
    auto* target = holder->AsMagicTarget();
    auto* list = target ? target->GetActiveEffectList() : nullptr;
    if (!list) return;
    for (auto* entry : *list) {
        if (!entry) continue;
        const bool dispelled = entry->flags.any(RE::ActiveEffect::Flag::kDispelled);
        if (!dispelled && entry->flags.any(RE::ActiveEffect::Flag::kInactive)) continue;
        const auto* setting = entry->GetBaseObject();
        if (!setting || setting->GetArchetype() != RE::EffectArchetypes::ArchetypeID::kSummonCreature) continue;
        const auto* effect = skyrim_cast<RE::SummonCreatureEffect*>(entry);
        if (!effect || effect->caster.get().get() != holder) continue;
        if (const auto actor = effect->commandedActor.get(); actor && actor.get() != holder) {
            auto& sample = (dispelled ? ended : summons)[actor->GetFormID()];
            const bool duplicate = sample.actor != 0;
            sample.Observe(holder->GetFormID());
            const auto duration = entry->duration, elapsed = entry->elapsedSeconds;
            // Only a live timed effect with an exact commanded handle can predict
            // expiry. A dispel flag by itself doesn't identify what ended it.
            if (duplicate) sample.remaining.reset();
            else if (duration > 0 && duration < 1.e9f && elapsed >= 0 && std::isfinite(elapsed) &&
                !setting->data.flags.any(RE::EffectSetting::EffectSettingData::Flag::kNoDuration))
                sample.remaining = static_cast<Time>(std::max(0.f, duration - elapsed) * 1000.0 + .5);
        }
    }
}

void Sample(Time time, const std::vector<Raw>& batch, bool full)
{
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    Json actors = Json::array(), edges = Json::array();
    std::set<Id> seen;
    // A lookup at poll time can already return the next occupant. Defer it
    // until we have consumed all pre-deletion records in this batch.
    for (const auto& raw : batch)
        if (raw.channel == Channel::formDeleted) seen.insert(raw.target);
    std::set<Id> holders;
    std::vector<Id> commanders;
    auto add = [&](RE::Actor* actor) {
        RE::NiPointer<RE::Actor> owner;
        for (unsigned i = 0; actor && i < 8 && seen.insert(actor->GetFormID()).second; ++i) {
            if (!SceneReady(actor)) {
                actors.push_back(IdentityOnly(actor));
                break;
            }
            auto next = actor->GetCommandingActor();
            if (Team(actor)) holders.insert(actor->GetFormID());
            actors.push_back(Describe(actor, next.get()));
            owner = std::move(next);
            actor = owner.get();
        }
    };
    auto scanReady = [&](RE::Actor* actor) {
        if (!actor->IsInCombat() || actor->IsDead()) return;
        const auto target = actor->GetActorRuntimeData().currentCombatTarget.get();
        if (!SceneReady(target.get()) || target->IsDead()) return;
        const auto owner = actor->GetCommandingActor();
        if ((Team(actor) || Team(owner.get())) && !Team(target.get()) &&
            (target->IsHostileToActor(actor) || actor->IsHostileToActor(target.get()))) {
            add(actor);
            add(target.get());
            edges.push_back({actor->GetFormID(), target->GetFormID()});
        } else if (Team(target.get()) && actor->IsHostileToActor(target.get())) {
            add(actor);
            add(target.get());
            edges.push_back({target->GetFormID(), actor->GetFormID()});
        }
    };
    if (full) {
        add(player);
        if (SceneReady(player)) scanReady(player);
        if (auto* processes = RE::ProcessLists::GetSingleton()) {
            // Actor handles include unloaded teammates in the lower process tiers.
            for (const auto* tier : {&processes->highActorHandles, &processes->middleHighActorHandles,
                     &processes->middleLowActorHandles, &processes->lowActorHandles}) {
                for (const auto& handle : *tier) {
                    if (auto actor = handle.get()) {
                        if (Team(actor.get())) {
                            add(actor.get());
                            // TEMP PM-ROSTER-01. Remove after comparing a shout and a dismissal in field logs.
                            static unsigned retainedSamples{};
                            if (fieldProbeEnabled && retainedSamples < 24 && !actor->IsPlayerRef() && !actor->IsPlayerTeammate()) {
                                ++retainedSamples;
                                SKSE::log::info("[roster-faction] t={} actor={:08X} retained=1", time, actor->GetFormID());
                            }
                        }
                        if (tier == &processes->highActorHandles && SceneReady(actor.get())) {
                            const auto* process = actor->GetActorRuntimeData().currentProcess;
                            if (process && process->middleHigh && !process->middleHigh->commandedActors.empty())
                                commanders.push_back(actor->GetFormID());
                            scanReady(actor.get());
                        }
                    }
                }
            }
        }
    }
    const auto addUnknown = [&](Id id) {
        if (!id || seen.contains(id)) return;
        const bool known = !full && meter.KnowsActor(id);
        if (known && id < 0xFF000000u) return;
        auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
        if (known && actor) {
            const auto* base = actor->GetActorBase();
            if (!meter.NeedsIdentitySample(id, base ? base->GetFormID() : 0,
                    actor->GetHandle().native_handle())) { seen.insert(id); return; }
        }
        if (actor) add(actor);
        else seen.insert(id);
    };
    // A dispelled summon effect can disappear before the next full roster poll.
    // Recheck the exact target on an unbound native zero, even if already known.
    if (!full) for (const auto& raw : batch) {
        if (raw.nativeHealthWrite && !raw.source && raw.before > 0 && raw.after == 0 &&
            raw.target >= 0xFF000000u && !seen.contains(raw.target))
            add(RE::TESForm::LookupByID<RE::Actor>(raw.target));
    }
    for (const auto& raw : batch) {
        addUnknown(raw.source);
        if (!raw.source && !raw.healthSource.conflict) addUnknown(raw.healthSource.actor);
        addUnknown(raw.target);
    }
    if (!full && actors.empty()) return;
    if (!full) for (const auto& [id, member] : meter.Roster()) holders.insert(member.RuntimeId());
    // Restrict additional scans to the existing 500 ms poll and actual opponents.
    // Never infer the summoner from proximity or simultaneous deaths.
    std::map<Id, SummonSample> summons, ended;
    std::map<Id, NativeActorEvidence> commands;
    if (full && std::ranges::any_of(actors, [](const Json& row) {
            return row.contains("summoned") && row.value("owner", 0u) == 0;
        })) {
        for (const auto& edge : edges) holders.insert(edge.at(1).get<Id>());
        // A caster can switch targets before its summon does. Check the
        // reverse handle list even when the caster has no current combat edge.
        // Never dereference the process list's borrowed ActiveEffect pointer.
        for (const auto id : commanders) {
            const auto* holder = RE::TESForm::LookupByID<RE::Actor>(id);
            const auto* process = SceneReady(holder) ? holder->GetActorRuntimeData().currentProcess : nullptr;
            if (!process || !process->middleHigh) continue;
            for (const auto& link : process->middleHigh->commandedActors) {
                const auto pet = link.commandedActor.get();
                if (!pet || pet.get() == holder || !seen.contains(pet->GetFormID()) || !SceneReady(pet.get()) || !pet->IsSummoned()) continue;
                commands[pet->GetFormID()].Observe(id);
                holders.insert(id);
            }
        }
    }
    for (const auto id : holders) CollectSummons(RE::TESForm::LookupByID<RE::Actor>(id), summons, ended);
    for (const auto& [id, caster] : summons)
        if (!seen.contains(id) && (full || !meter.KnowsActor(id))) add(RE::TESForm::LookupByID<RE::Actor>(id));
    for (auto& row : actors) {
        const auto id = row.at("id").get<Id>();
        const auto it = summons.find(id);
        if (const auto link = commands.find(id); link != commands.end()) {
            row["command_owner"] = link->second.actor;
            if (link->second.conflict) row["summon_caster_conflict"] = true;
        }
        if (const auto gone = ended.find(id); gone != ended.end() && !gone->second.conflict && it == summons.end()) {
            row["ended_caster"] = gone->second.actor;
            if (gone->second.remaining) row["summon_remaining_ms"] = *gone->second.remaining;
        }
        if (it == summons.end()) continue;
        row["summon_caster"] = it->second.actor;
        if (it->second.remaining) row["summon_remaining_ms"] = *it->second.remaining;
        if (it->second.conflict) row["summon_caster_conflict"] = true;
    }
    Record({{"type", "sample"}, {"t", time}, {"actors", std::move(actors)},
        {"engaged", std::move(edges)}, {"partial", !full}});
}

Json ConvertPassiveResource(const Raw& raw)
{
    const auto& meaning = ResourceMeaning(ResourceOrigin::regeneration);
    const auto text = TextRef("resource.cause.regen");
    return {{"type","settlement"},{"t",raw.time},{"seq",raw.seq},{"source",0},{"target",raw.target},
        {"av",raw.av == AV::kMagicka ? "magicka" : "stamina"},{"channel","actor_value"},
        {"cause",meaning.id},{"source_evidence",meaning.evidence},{"skill_text",text},{"skill",Locales().Resolve(text)},
        {"delta",raw.delta},{"measured_delta",raw.delta},{"requested",raw.requested},
        {"before",raw.before},{"after",raw.after},{"maximum",raw.maximum}};
}

Json Convert(const Raw& raw, const SourceHint* instance = nullptr)
{
    const auto* av = valueNames[std::countr_zero(Mask(raw.av))];
    const auto attribution = AttributeInstance(ResolveActor(raw), raw.healthSource.actor, instance ? instance->source : 0);
    const auto valueEvidence = ValueEvidence(raw);
    const bool nativeRestoration = raw.restoration.Matches(attribution.actor, raw.delta);
    const bool conflictingRestoration = raw.delta > 0 && raw.restoration.Disagrees(attribution.actor);
    const bool restorativeEvidence = HasRestorativeEvidence(valueEvidence, raw.restoration, attribution.actor, raw.delta);
    const bool observedOnly = raw.effect && raw.delta > 0 && !restorativeEvidence;
    const auto origin = ResourceDirectionMatches(raw.resourceOrigin, raw.delta) ? raw.resourceOrigin : ResourceOrigin::unknown;
    const bool knownResource = origin != ResourceOrigin::unknown;
    const Id sourceId = observedOnly || origin == ResourceOrigin::regeneration ? 0 : knownResource ? raw.target : attribution.actor;
    auto* source = sourceId ? RE::TESForm::LookupByID<RE::Actor>(sourceId) : nullptr;
    auto* target = RE::TESForm::LookupByID<RE::Actor>(raw.target);
    const auto relation = PairRelation(source, target);
    Json action, ability;
    auto skill = TextRef("combat.skill.unknown");
    Id shout{};
    if (raw.av == AV::kHealth && raw.delta < 0 && sourceId) skill = TextRef("combat.skill.damage");
    if (raw.effect || raw.spell) {
        const auto spellName = raw.spell ? Name(RE::TESForm::LookupByID(raw.spell)) : std::string{};
        const auto effectName = raw.effect ? Name(RE::TESForm::LookupByID(raw.effect)) : std::string{};
        std::string abilityName;
        if (const auto parent = shoutByVoiceSpell.find(raw.spell); parent != shoutByVoiceSpell.end() && parent->second) {
            shout = parent->second;
            abilityName = Name(RE::TESForm::LookupByID<RE::TESShout>(shout));
        }
        if (abilityName.empty()) abilityName = spellName.empty() ? effectName : spellName;
        if (!abilityName.empty()) ability = abilityName;
        skill = ability.is_null() ? TextRef("combat.skill.magic") : ability;
        if (!effectName.empty() && abilityName != effectName) skill = TextRef("combat.skill.spell_effect", {ability, effectName});
    }
    const bool groupScorch = v7.scorch && raw.effect == v7.scorch;
    if (groupScorch) {
        const auto name = Name(RE::TESForm::LookupByID(raw.effect));
        skill = ability = name.empty() ? TextRef("combat.skill.scorch") : Json(name);
    }
    const bool rescue = v7.rescueInstant && raw.effect == v7.rescueInstant && raw.spell == v7.rescueAfterglow;
    if (rescue) {
        const auto name = Name(RE::TESForm::LookupByID(v7.rescue));
        skill = ability = name.empty() ? TextRef("combat.skill.beacon") : Json(name);
    }
    const bool magicRestore = raw.effect && RestoringEffect(restorativeEvidence, raw.hostileEffect, raw.absorb, raw.source, sourceId,
        raw.target, raw.requested, raw.delta);
    const char* cause = "unknown";
    if (knownResource) {
        cause = ResourceMeaning(origin).id;
        skill = ability = TextRef(std::string{"resource.cause."} + cause);
    } else if (!observedOnly) {
        if (raw.av == AV::kHealth && magicRestore) cause = "heal";
        else if (raw.av == AV::kHealth && raw.delta < 0 && (raw.effect || sourceId)) cause = "damage";
        else if (raw.av != AV::kHealth && raw.delta < 0 && raw.hostileEffect && source && source != target) cause = "drain";
        else if (raw.av != AV::kHealth && magicRestore) cause = "restore";
    }
    float delta = raw.delta, excess = 0;
    if (raw.av == AV::kHealth) {
        delta = EffectiveHealthDelta(raw.delta, raw.effective);
        if (raw.delta < 0) excess = delta - raw.delta + raw.clippedAtZero;
    }
    if (raw.av == AV::kHealth && raw.channel == Channel::health && !raw.nestedDamage && raw.before > 0 &&
        std::abs(raw.after) <= epsilon && raw.requested < delta && delta < 0) {
        excess = std::max(excess, delta - raw.requested);
    }
    if (raw.av == AV::kHealth && magicRestore && !raw.nestedDamage && raw.maximum > 0 && raw.after >= raw.maximum - epsilon) {
        excess = std::max(0.0F, raw.requested - raw.delta);
    }
    Json row{{"type", "settlement"}, {"seq", raw.seq}, {"t", raw.time}, {"source", sourceId}, {"engine_source", raw.source},
        {"source_evidence", attribution.evidence},
        {"source_hint_seq", 0u}, {"group_effect", groupScorch ? raw.effect : 0u},
        {"target", raw.target}, {"av", av}, {"delta", delta}, {"cause", cause},
        {"relation", relation},
        {"skill", Locales().Resolve(skill)}, {"ability", Locales().Resolve(ability)}, {"action", Locales().Resolve(action)},
        {"skill_text", skill}, {"ability_text", ability}, {"action_text", action}, {"effect", raw.effect}, {"spell", raw.spell},
        {"weapon", 0u}, {"shout", shout},
        {"instance", raw.instance}, {"periodic", !rescue && (raw.periodic || groupScorch)}, {"requested", raw.requested},
        {"before", raw.before}, {"after", raw.after}, {"measured_delta", raw.delta}, {"maximum_before", raw.previousMaximum},
        {"maximum", raw.maximum}, {"excess", excess},
        {"attack_event", raw.attackEvent.data()},
        {"attack_spell", raw.attackSpell},
        {"trigger_seq", 0u},
        {"measurement", raw.nativeHealthWrite ? "native_health_write_delta" : "actor_value_delta"}, {"hit_seq", 0u},
        {"channel", raw.channel == Channel::effect ? "effect" : raw.channel == Channel::health ? "health" : "actor_value"}};
    if (raw.channel == Channel::health && sourceId && raw.delta < -epsilon) {
        row["weapon_candidate"] = true;
        if (raw.exactPhysical) {
            AddMeleeEvidence(row, raw);
            row["hit_binding"] = "native_write";
            row["hit_flags"] = raw.hitFlags;
            row["critical"] = raw.critical;
            row["blocked"] = raw.blocked;
            row["sneak"] = raw.sneak;
            row["form"] = raw.hitWeapon;
            row["weapon_name"] = Name(RE::TESForm::LookupByID(raw.hitWeapon));
            row["ranged"] = raw.ranged;
            row["bash"] = raw.bash;
            row["power"] = raw.power;
        }
    }
    if (raw.healthSource.actor) {
        row["health_write_source"] = raw.healthSource.actor;
        row["health_write_delta"] = raw.healthWitnessDelta;
    }
    if (magicRestore && raw.nestedDamage && raw.after >= raw.maximum - epsilon) row["overheal_unknown"] = true;
    if (nativeRestoration && magicRestore) {
        row["source_evidence"] = "native_restoration_write";
        row["restoration_write_delta"] = raw.restoration.amount;
    } else if (observedOnly) {
        row["source_evidence"] = conflictingRestoration ? "restoration_source_conflict" :
            valueEvidence == EffectValueEvidence::magnitudeDisabled ? "effect_magnitude_disabled" :
            valueEvidence == EffectValueEvidence::magnitudeMissing ? "effect_magnitude_missing" : "effect_does_not_declare_value";
        if (attribution.actor) row["observer_source"] = attribution.actor;
        if (raw.restoration.source.actor) row["restoration_write_source"] = raw.restoration.source.actor;
    } else if (knownResource) {
        row["source_evidence"] = ResourceMeaning(origin).evidence;
        if (raw.combatPath) {
            row["source_evidence"] = "verified_module_write";
            row["resource_write_site"] = raw.combatPath->label;
            row["resource_write_module"] = "valhallaCombat.dll";
            row["resource_method_key"] = raw.combatPath->methodKey;
        } else if (const auto* rule = ExternalResourceAt(raw.resourceCaller)) {
            row["source_evidence"] = "verified_module_write";
            row["resource_write_site"] = rule->label;
            row["resource_write_module"] = rule->module;
            if (!rule->methodKey.empty()) row["resource_method_key"] = rule->methodKey;
        }
    }
    const bool runtimeAssigned = valueEvidence == EffectValueEvidence::runtimeNumeric &&
        (!(raw.declaredValues & Mask(raw.av)) || raw.configuredMagnitude == 0);
    if (runtimeAssigned && magicRestore && !nativeRestoration) row["source_evidence"] = "runtime_effect_value";
    if (observedOnly || (magicRestore && (runtimeAssigned || !SupportsNumericEffect(valueEvidence)))) {
        row["effect_value_evidence"] = {{"flags", raw.effectFlags}, {"declared_mask", raw.declaredValues},
            {"runtime_mask", raw.runtimeValues}, {"configured_magnitude", raw.configuredMagnitude},
            {"active_magnitude", raw.activeMagnitude}};
    }
    if (attribution.conflict) row["native_source_conflict"] = true;
    if (raw.casterHandle && !raw.source && !sourceId && raw.effect && raw.av == AV::kHealth && delta < 0)
        row["caster_handle"] = raw.casterHandle;
    if (raw.av == AV::kHealth && delta > 0 && (raw.bleedoutBefore || raw.bleedoutAfter)) {
        if (raw.nestedDamage) row["nested_damage"] = true;
        row["bleedout_before"] = raw.bleedoutBefore;
        row["bleedout_after"] = raw.bleedoutAfter;
    }
    if (raw.absorb) row["absorb"] = true;
    if (raw.effectHolder && raw.effectHolder != raw.target) row["effect_holder"] = raw.effectHolder;
    if (!rescue && raw.periodic && raw.channel == Channel::effect && raw.effect &&
        raw.av == AV::kHealth && std::isfinite(raw.effectAge) && raw.effectAge >= 0 && raw.effectAge < 1.e9F) {
        row["effect_age_ms"] = static_cast<Time>(raw.effectAge * 1000.0 + 0.5);
        if (instance && instance->sequence) row["effect_generation"] = instance->sequence;
        else if (!raw.instance && raw.effectSlot)
            row["effect_generation"] = evidence.EffectGeneration(raw.effectSlot, raw.effectAge, raw.seq);
    }
    if (raw.healthSource.other) row["other_health_write_source"] = raw.healthSource.other;
    if (instance && (!raw.source || attribution.conflict)) {
        row["instance_source"] = instance->source;
        row["instance_apply_seq"] = instance->sequence;
        if (instance->carrier) {
            row["instance_caster_ref"] = instance->reference;
            row["instance_carrier_form"] = instance->carrier;
        }
    }
    return row;
}

void SnapshotResources(Time time)
{
    const auto& fight = meter.Current();
    if (!fight || (lastSnapshot && time - lastSnapshot < 250)) return;
    {
        std::scoped_lock lock(queueMutex);
        if (!queue.empty() || dropped) return;
    }
    Json actors = Json::array();
    const auto add = [&](Id id) {
        auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
        if (!SceneReady(actor) || actor->IsDead()) return;
        std::array<float, values.size()> current{}, maximum{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            current[i] = actor->AsActorValueOwner()->GetActorValue(values[i]);
            maximum[i] = actor->GetActorValueMax(values[i]);
            if (!std::isfinite(current[i]) || !std::isfinite(maximum[i])) return;
        }
        actors.push_back({{"id", id}, {"values", current}, {"maxima", maximum}});
    };
    for (const auto& [id, actor] : meter.Roster()) add(actor.RuntimeId());
    for (const auto& [id, enemy] : fight->enemies)
        if (meter.ReportId(enemy.RuntimeId()) == id) add(enemy.RuntimeId());
    {
        // Keep settlements queued during sampling in the next checkpoint.
        std::scoped_lock lock(queueMutex);
        if (!queue.empty() || dropped) return;
    }
    lastSnapshot = time;
    Record({{"type", "snapshot"}, {"t", time}, {"actors", std::move(actors)}});
}

std::string CaptureAddress(std::uintptr_t address);

// Called by Drain on the game thread. Bound the default support log across all
// fights/loads in this process, even when a mod writes an actor value every frame.
void LogCompatibilitySample(const Raw& raw)
{
    static std::array<bool, 4 + resourceCauses.size()> seen{};
    const auto once = [&](std::size_t group, const char* label) {
        if (!seen[group]) {
            seen[group] = true;
            SKSE::log::info("[compat-observed] feature={} t={} seq={} av={} delta={:.3f}",
                label, raw.time, raw.seq, static_cast<int>(raw.av), raw.delta);
        }
    };
    if (raw.combatPath && ResourceDirectionMatches(raw.resourceOrigin, raw.delta)) {
        static std::array<bool, std::tuple_size_v<decltype(combatResourcePaths)>> observed{};
        const auto index = raw.combatPath - combatResourcePaths.data();
        if (!observed[index]) {
            observed[index] = true;
            SKSE::log::info("[compat-observed] feature=valhalla_stamina cause={} site={} target={:08x} requested={:.3f} delta={:.3f}",
                ResourceMeaning(raw.resourceOrigin).id, raw.combatPath->label, raw.target, raw.requested, raw.delta);
        }
    }
    if (raw.channel == Channel::contact) once(0, "contact");
    if (raw.exactPhysical) once(1, "physical");
    if (raw.nativeHealthWrite || raw.healthWitnessDelta != 0) once(2, "health_write");
    if (raw.resourceOrigin == ResourceOrigin::blockCost && !raw.combatPath && raw.delta < 0)
        once(3 + resourceCauses.size(), "native_block_cost");
    if (raw.resourceOrigin != ResourceOrigin::unknown)
        once(3 + static_cast<std::size_t>(raw.resourceOrigin), ResourceMeaning(raw.resourceOrigin).id);
}

void LogUnknownCaller(const Raw& raw)
{
    static std::array<std::array<std::uintptr_t, 3>, values.size() * 2> samples{};
    if (!raw.resourceCaller || std::abs(raw.delta) <= epsilon) return;
    const auto av = std::ranges::find(values, raw.av);
    if (av == values.end()) return;
    auto& slots = samples[2 * (av - values.begin()) + (raw.delta > 0)];
    if (slots.back() || std::ranges::find(slots, raw.resourceCaller) != slots.end()) return;
    *std::ranges::find(slots, 0u) = raw.resourceCaller;
    SKSE::log::info("[compat-unknown] t={} seq={} av={} requested={:.3f} delta={:.3f} caller={}",
        raw.time, raw.seq, valueNames[av - values.begin()], raw.requested, raw.delta, CaptureAddress(raw.resourceCaller));
}
std::string CaptureModuleBasename(HMODULE module);
HMODULE CaptureModuleFor(std::uintptr_t address);

void RecordUnknownResourceModule(const Raw& raw, Json& settlement)
{
    if (!raw.resourceCaller || raw.channel != Channel::actorValue || raw.delta == 0 ||
        (raw.av == AV::kHealth && raw.delta < 0 && (raw.source || raw.effect || raw.spell || raw.healthSource.actor)) ||
        settlement.at("cause") != "unknown" ||
        !meter.InParty(raw.target)) return;

    // Delay health classification until pending script and native evidence is resolved.
    if (raw.av == AV::kHealth) {
        if (const auto* site = ExternalResourceAt(raw.resourceCaller); site && site->value == raw.av &&
            ResourceDirectionMatches(site->origin, raw.requested) && ResourceDirectionMatches(site->origin, raw.delta)) {
            settlement["resource_write_module"] = site->module;
            settlement["resource_write_site"] = site->label;
            settlement["resource_method"] = ResourceMeaning(site->origin).id;
            if (!site->methodKey.empty()) settlement["resource_method_key"] = site->methodKey;
            return;
        }
    }
    // Game thread only. Cache negative lookups too, but never permanently exclude later callers.
    static std::unordered_map<std::uintptr_t, std::string> modules;
    static std::array<std::uintptr_t, 256> insertions{};
    static std::size_t nextSlot{};
    auto module = modules.find(raw.resourceCaller);
    if (module == modules.end()) {
        if (insertions[nextSlot]) modules.erase(insertions[nextSlot]);
        insertions[nextSlot] = raw.resourceCaller;
        nextSlot = (nextSlot + 1) % insertions.size();
        const auto owner = CaptureModuleFor(raw.resourceCaller);
        auto basename = owner && owner != GetModuleHandleW(nullptr) ? CaptureModuleBasename(owner) : std::string{};
        module = modules.try_emplace(raw.resourceCaller, std::move(basename)).first;
    }
    if (!module->second.empty()) settlement["resource_write_module"] = module->second;
}

constexpr std::array probeRoutes{"actor_value", "health", "native_health_write", "effect"};

void ProbeUnknownResourceWrite(const Json& row, std::uintptr_t caller)
{
    if (row.at("cause") != "unknown") return;
    const auto& av = row.at("av").get_ref<const std::string&>();
    const auto value = static_cast<unsigned>(std::ranges::find(valueNames, av) - valueNames.begin());
    if (value == valueNames.size()) return;
    const auto target = row.at("target").get<Id>();
    const auto time = row.at("t").get<Time>();
    const auto requested = row.at("requested").get<float>();
    const auto delta = row.at("measured_delta").get<float>();
    if (std::abs(delta) <= epsilon) return;
    const unsigned route = row.at("channel") == "effect" ? 3 : row.at("measurement") == "native_health_write_delta" ? 2 :
        row.at("channel") == "health" ? 1 : 0;
    const auto effect = row.at("effect").get<Id>();
    const auto sample = resourceProbe.Observe({caller, target, effect, route}, value, requested, delta, time);
    if (!sample) return;

    auto* actor = RE::TESForm::LookupByID<RE::Actor>(target);
    if (!SceneReady(actor)) actor = nullptr;
    const auto observedSpell = [actor](RE::MagicSystem::CastingSource hand) {
        const auto* caster = actor ? actor->GetMagicCaster(hand) : nullptr;
        return std::pair{caster && caster->currentSpell ? caster->currentSpell->GetFormID() : 0u,
            caster ? caster->state.underlying() : 0u};
    };
    using Hand = RE::MagicSystem::CastingSource;
    const auto [left, leftState] = observedSpell(Hand::kLeftHand);
    const auto [right, rightState] = observedSpell(Hand::kRightHand);
    Raw actionContext{};
    ObserveAttack(actor, actionContext);
    SKSE::log::info("[resource-write-probe] t={} seq={} target={:08X} av={} caller={} evidence={} "
        "before={:.6f} after={:.6f} max={:.6f} requested={:+.6f} delta={:+.6f} "
        "source={:08X} spell={:08X} effect={:08X} instance={} observed_left={:08X} observed_right={:08X} "
        "group_count={} group_delta={:+.6f} observed_attack={:?} observed_attack_spell={:08X} "
        "observed_sprinting={} observation_delay_ms={} route={} settled_delta={:+.6f} "
        "engine_source={:08X} health_write_source={:08X} effect_holder={:08X} "
        "candidate_source={:08X} candidate_spell={:08X} candidate_seq={} observed_left_state={} observed_right_state={}",
        time, row.at("seq").get<std::uint64_t>(), target, av, caller ? CaptureAddress(caller) : "none",
        row.at("source_evidence").get_ref<const std::string&>(), row.at("before").get<float>(),
        row.at("after").get<float>(), row.at("maximum").get<float>(), requested, delta,
        row.at("source").get<Id>(), row.at("spell").get<Id>(), effect, row.at("instance").get<unsigned>(),
        left, right, sample->count, sample->total, std::string_view{actionContext.attackEvent.data()},
        actionContext.attackSpell, actor && actor->IsSprinting(), Now() - time, probeRoutes[route], row.at("delta").get<float>(),
        row.at("engine_source").get<Id>(), row.value("health_write_source", 0u), row.value("effect_holder", 0u),
        row.value("candidate_source", 0u), row.value("candidate_spell", 0u), row.value("candidate_hint_seq", std::uint64_t{}),
        leftState, rightState);
    if (sample->last) SKSE::log::info("[resource-write-probe] sample limit reached av={}", av);
}

void FlushResourceProbe(Time time, bool boundary)
{
    if (!nextResourceProbeWindow) nextResourceProbeWindow = time + resourceProbeWindow;
    if (!boundary && time < nextResourceProbeWindow) return;
    nextResourceProbeWindow = time + resourceProbeWindow;
    for (unsigned i = 0; i < valueNames.size(); ++i) {
        const auto window = resourceProbe.TakeWindow(i);
        if (!window.total.count) continue;
        std::string sites;
        for (const auto& [site, amounts] : window.top) {
            if (!amounts.count) break;
            if (!sites.empty()) sites += ',';
            fmt::format_to(std::back_inserter(sites), "{}|{}|{:08X}|{:08X}|{}|{:.4f}|{:.4f}",
                site.caller ? CaptureAddress(site.caller) : "none", probeRoutes[site.route], site.target, site.effect,
                amounts.count, amounts.gain, amounts.loss);
        }
        SKSE::log::info("[resource-write-summary] av={} from={} to={} count={} gain={:.4f} loss={:.4f} "
            "overflow_count={} overflow_gain={:.4f} overflow_loss={:.4f} sites={:?}", valueNames[i],
            window.total.first, window.total.last, window.total.count, window.total.gain, window.total.loss,
            window.otherSites.count, window.otherSites.gain, window.otherSites.loss, sites);
    }
    if (boundary) resourceProbe.ClearSites();
}

unsigned PendingCapture(const std::vector<Raw>& batch)
{
    return static_cast<unsigned>(std::ranges::count_if(batch,
        [](const Raw& raw) { return raw.channel != Channel::pause; }));
}

unsigned Drain(bool ending = false, bool sampleClocks = false)
{
    // Drain runs under meterMutex on the game thread; keep its capacity between polls.
    captureGameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    auto& batch = drainBuffer;
    batch.clear();
    Time time{};
    unsigned loss{};
    {
        std::scoped_lock lock(queueMutex);
        batch.swap(queue);
        loss = std::exchange(dropped, 0);
        time = Now();
    }
    const auto stamp = batch.empty() ? time : batch.front().time;
    auto* player = RE::PlayerCharacter::GetSingleton();
    const auto* playerCell = player ? player->GetParentCell() : nullptr;
    if (!playerCell) {
        if (lastArea && !ending) Record({{"type","boundary"},{"t",stamp},{"reason","area_change"}});
        const auto discarded = PendingCapture(batch) + loss;
        if (ending && discarded) Diagnostic(stamp, "session_end_batch_discarded", discarded);
        lastArea = 0;
        firstSample = true;
        lastSnapshot = 0;
        evidence.Clear();
        ClearMeleeWatches();
        return discarded;
    }
    const auto* world = player->GetWorldspace();
    const auto area = world ? world->GetFormID() : playerCell->GetFormID();
    auto unprocessed = loss;
    if (lastArea && area != lastArea) {
        unprocessed += PendingCapture(batch);
        if (!ending) Record({{"type", "boundary"}, {"t", stamp}, {"reason", "area_change"}});
        if (!batch.empty()) Diagnostic(stamp, "area_change_batch_discarded", static_cast<unsigned>(batch.size()));
        batch.clear();
        evidence.Clear();
        ClearMeleeWatches();
        lastSnapshot = 0;
        firstSample = true;
    }
    lastArea = area;
    // Resolve names and owners here, on the SKSE game-thread task, never in a capture seat.
    const bool fullSample = firstSample || time - lastPoll >= 500;
    if (fullSample || !batch.empty()) Sample(stamp, batch, fullSample);
    if (fullSample) {
        lastPoll = time;
        firstSample = false;
    }
    auto* ui = RE::UI::GetSingleton();
    const auto pause = ReadCombatPause(ui);
    const bool paused = pause.Active();
    const auto clockTicket = sampleClocks ? vmClockAudit.Read(time,ui,pause) : 0;
    if (meleeGamePaused != paused) {
        meleeGamePaused = paused;
        Diagnostic(stamp, "melee_pause_boundary");
    }
    if (loss) {
        evidence.Clear();
        for (auto& [id, watch] : meleeWatches) {
            watch.attempts = {};
            watch.onset.reset();
            watch.phaseAttempt = 0;
        }
        Diagnostic(stamp, "capture_queue_full", loss);
    }
    if (const auto nested = folded.exchange(0, std::memory_order_relaxed)) Diagnostic(stamp, "nested_write_folded", nested);
    evidence.Prune(stamp);
    for (const auto& raw : batch) {
        if (raw.channel == Channel::application && !v7.rescueInstant && raw.effect && raw.effect == v7.rescueRecipient)
            evidence.Apply({raw.time, raw.seq, raw.source, raw.target, raw.effect, raw.sourceRef, raw.carrier});
    }
    for (const auto& raw : batch) {
        if (raw.channel == Channel::pause) {
            Record({{"type","clock"},{"t",raw.time},{"paused",raw.paused}});
            continue;
        }
        if (raw.channel == Channel::formDeleted) {
            // Preserve the association windows of every other combatant.
            if (meter.KnowsActor(raw.target)) {
                evidence.Forget(raw.target);
                Record({{"type","form_deleted"},{"t",raw.time},{"target",raw.target}});
                if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(raw.target); SceneReady(actor)) {
                    auto owner = actor->GetCommandingActor();
                    Record({{"type","sample"},{"t",raw.time},{"partial",true},
                        {"actors",Json::array({Describe(actor, owner.get())})},{"engaged",Json::array()}});
                }
            }
            continue;
        }
        if (raw.channel == Channel::scriptResource || raw.channel == Channel::scriptSplatter || raw.channel == Channel::externalResource) {
            RecordFollowerHint(raw);
            continue;
        }
        if (compatibilitySamples) LogCompatibilitySample(raw);
        if (raw.channel == Channel::effectStart || raw.channel == Channel::effectEnd) {
            if (!loss) evidence.InstanceEvent(raw.target, raw.instance, raw.channel == Channel::effectStart,
                {raw.time, raw.seq, raw.source, raw.target, 0, raw.sourceRef, raw.carrier});
            continue;
        }
        if (raw.channel == Channel::application) {
            Json hint{{"type", "hint"}, {"t", raw.time}, {"seq", raw.seq}, {"source", raw.source},
                {"target", raw.target}, {"effect", raw.effect}, {"kind", "effect_application"}};
            if (raw.source) {
                auto* source = RE::TESForm::LookupByID<RE::Actor>(raw.source);
                auto* target = RE::TESForm::LookupByID<RE::Actor>(raw.target);
                hint["hostile"] = PairRelation(source, target) == "hostile";
            }
            if (raw.effect && raw.effect == v7.miraakLauncher) hint["launcher_application"] = true;
            if (raw.sourceRef && raw.sourceRef != raw.source) hint["caster_ref"] = raw.sourceRef;
            if (raw.carrier) hint["carrier_form"] = raw.carrier;
            Record(std::move(hint));
            continue;
        }
        if (raw.channel == Channel::attempt || raw.channel == Channel::graphAttempt) {
            RecordMeleeAttempt(raw);
            continue;
        }
        if (raw.channel == Channel::death) {
            Record({{"type","death"},{"t",raw.time},{"seq",raw.seq},{"source",raw.source},{"target",raw.target}});
            continue;
        }
        if (raw.channel == Channel::hit || raw.channel == Channel::contact) {
            const bool contact = raw.channel == Channel::contact;
            auto* weapon = RE::TESForm::LookupByID<RE::TESObjectWEAP>(raw.spell);
            if (!contact && raw.spell && !weapon) continue;
            Json row{{"type",contact ? "contact" : "hint"},{"t",raw.time},{"seq",raw.seq},{"source",raw.source},
                {"target",raw.target},{"form",raw.spell},{"projectile",raw.projectile},{"power",raw.power},{"bash",raw.bash},
                {"sneak",raw.sneak},{"blocked",raw.blocked},{"ranged",raw.ranged || raw.projectile != 0}};
            if (contact || weapon || !raw.spell) {
                row["kind"] = "weapon_hit";
                row["weapon_name"] = Name(weapon);
            }
            if (contact) {
                AddMeleeEvidence(row, raw);
                auto* source = RE::TESForm::LookupByID<RE::Actor>(raw.source);
                auto* target = RE::TESForm::LookupByID<RE::Actor>(raw.target);
                row["hostile"] = PairRelation(source, target) == "hostile";
                row["weapon_contact"] = raw.weaponContact;
                row["critical"] = raw.critical;
                row["hit_flags"] = raw.hitFlags;
                row["attack_spell"] = raw.attackSpell;
                row["attack_event"] = raw.attackEvent.data();
                row["hit_total"] = raw.hitTotal;
                row["physical"] = raw.physical;
                row["percent_blocked"] = raw.percentBlocked;
                row["resisted_physical"] = raw.resistedPhysical;
                row["resisted_typed"] = raw.resistedTyped;
                row["reflected"] = raw.reflected;
            }
            Record(std::move(row));
            continue;
        }
        if (std::abs(raw.maximum - raw.previousMaximum - raw.nestedMaximumChange) > epsilon) {
            Diagnostic(raw.time, "resource_maximum_changed");
            Json observation{{"type","observation"}, {"kind","maximum_change"}, {"seq",raw.seq}, {"t",raw.time},
                {"target",raw.target}, {"av",valueNames[std::ranges::find(values, raw.av) - values.begin()]},
                {"before",raw.before}, {"after",raw.after}, {"measured_delta",raw.delta},
                {"maximum_before",raw.previousMaximum}, {"maximum",raw.maximum}, {"requested",raw.requested}};
            if (raw.capacityModifier >= 0) observation["modifier"] = raw.capacityModifier == 0 ? "permanent" : "temporary";
            if (raw.nestedMaximumChange != 0) observation["nested_maximum_delta"] = raw.nestedMaximumChange;
            Record(std::move(observation));
            continue;
        }
        if (std::abs(raw.delta) <= epsilon &&
            !(raw.effect && SupportsNumericEffect(ValueEvidence(raw)) && raw.requested > 0 && raw.av == AV::kHealth &&
                raw.maximum > 0 && raw.after >= raw.maximum - epsilon)) {
            Diagnostic(raw.time, "no_observed_change");
            continue;
        }
        if (raw.channel == Channel::actorValue && raw.av != AV::kHealth && raw.delta > 0 &&
            raw.resourceOrigin == ResourceOrigin::regeneration) {
            Record(ConvertPassiveResource(raw));
            continue;
        }
        const auto* instance = raw.channel == Channel::effect && raw.effectHolder ?
            evidence.Instance(raw.effectHolder, raw.instance) : nullptr;
        auto settlement = Convert(raw, instance);
        if (!instance && !loss && !raw.source && !raw.healthSource.actor && !raw.healthSource.conflict &&
            raw.effect && !raw.periodic &&
            (raw.delta <= 0 || SupportsNumericEffect(ValueEvidence(raw))) &&
            settlement.at("source_evidence") != "restoration_source_conflict") {
            settlement["application_candidate"] = true;
            if (raw.hostileEffect) settlement["hostile_effect"] = true;
        }
        const auto caster = settlement.at("source").get<Id>();
        if (v7.miraakRoot && v7.miraakDamage &&
            raw.spell == v7.miraakImpact && raw.effect == v7.miraakDamage) {
            settlement["parent_spell"] = v7.miraakRoot;
            settlement["parent_spell_name"] = Name(RE::TESForm::LookupByID(v7.miraakRoot));
            settlement["launcher_effect"] = v7.miraakLauncher;
        }
        if (!v7.rescueInstant && raw.channel == Channel::actorValue && raw.resourceOrigin == ResourceOrigin::unknown &&
            !caster && raw.av == AV::kHealth && raw.delta > epsilon) {
            if (const auto* hint = evidence.Application(raw.target, v7.rescueRecipient, raw.time, 300)) {
                settlement["candidate_source"] = hint->source;
                settlement["candidate_spell"] = v7.rescue;
                settlement["candidate_spell_name"] = Name(RE::TESForm::LookupByID(v7.rescue));
                settlement["candidate_hint_seq"] = hint->sequence;
            }
        }
        RecordUnknownResourceModule(raw, settlement);
        if (compatibilitySamples && raw.resourceCaller && settlement.at("cause") == "unknown" && meter.InParty(raw.target))
            LogUnknownCaller(raw);
        if (resourceProbeEnabled && settlement.at("cause") == "unknown" && meter.InParty(raw.target))
            settlement["_probe_caller"] = raw.resourceCaller;
        Record(std::move(settlement));
    }
    SnapshotResources(time);
    Json clockRow{{"type","clock"},{"t",time},{"paused",paused}};
    if (clockTicket) clockRow["_vm_clock"]=clockTicket;
    Record(std::move(clockRow));
    followerEvidence.Flush(time, Emit, loss != 0, loss == 0);
    if (loss) followerEvidence.Clear();
    if (Capturing()) RefreshMeleeWatches(fullSample);
    if (resourceProbeEnabled) FlushResourceProbe(time);
    return unprocessed;
}

void LogFinishedFights()
{
    static unsigned lastReported{};
    const auto& history = meter.History();
    if (history.empty() || history.back().id <= lastReported) return;
    const auto count = [](const char* name) {
        const auto& diagnostics = meter.Diagnostics();
        const auto it = diagnostics.find(name);
        return it == diagnostics.end() ? 0u : it->second;
    };
    for (const auto& fight : history) {
        if (fight.id <= lastReported) continue;
        unsigned contacts{}, swings{};
        double damage{}, taken{}, healed{}, received{}, unknownEnemy{};
        for (const auto& [id, member] : fight.members) {
            contacts += member.contacts;
            swings += member.swings;
            damage += member.damage;
            taken += member.taken;
            healed += member.healing;
            received += member.received;
        }
        for (const auto& [id, loss] : fight.unknownEnemyDamage) unknownEnemy += loss;
        SKSE::log::info("[meter-fight] id={} reason={} duration_ms={} members={} enemies={} swings={} contacts={} "
            "damage={:.2f} taken={:.2f} healing={:.2f} received={:.2f} unknown_enemy={:.2f} disputed={:.2f} "
            "session_dropped={} session_detail_limit={} session_gaps={} session_invalid_time={} "
            "session_dynamic_reused={} session_summon_unconfirmed={} session_summon_owner_down={} session_summon_dispelled={} session_summon_near_expiry={}",
            fight.id, fight.reason, fight.end - fight.start, fight.members.size(), fight.enemies.size(), swings, contacts,
            damage, taken, healed, received, unknownEnemy, fight.disputedDamage,
            count("capture_queue_full"), count("detail_limit"), count("reconciliation_gap"), count("invalid_timestamp"),
            count("dynamic_ref_reused"), count("summon_zero_unconfirmed"), count("summon_owner_down"), count("summon_effect_dispelled"),
            count("summon_near_expiry"));
        if (fight.zeroSeen)
            SKSE::log::info("[meter-summon] fight={} seen={} outside_party={} in_scope={} in_detail={} outside_samples={}",
                fight.id, fight.zeroSeen, fight.zeroOutside, fight.zeroSeen - fight.zeroOutside, fight.zeroDetailed,
                Json(fight.excludedZeros).dump());
        SKSE::log::info("[meter-evidence] fight={} cumulative pause={}/{} external_health={} caster_handle={} "
            "bleedout_exit={} bleedout_unconfirmed={} deleted={} unmatched_weapon_hint={}",
            fight.id, count("pause_begin"), count("pause_end"), count("enemy_external_health"),
            count("summon_caster_handle"), count("bleedout_exit"), count("bleedout_unconfirmed"),
            count("dynamic_ref_deleted"), count("unmatched_weapon_hint"));
        lastReported = fight.id;
    }
}

void CollectArchive(bool force = false)
{
    LogFinishedFights();
    if (!archive) return;
    archive->Collect(meter, Now(), StorageLimits(), force);
    static bool warned{};
    if (archive->Failed() && !warned) {
        warned = true;
        SKSE::log::warn("{}", Locales().Get("log.archive.write_failed"));
    }
}

void RefreshHudVisibility()
{
    auto* ui = RE::UI::GetSingleton();
    nativeMenuOpen.store(!ui || HideHudForNativeUi(ui->GameIsPaused(),
        ui->IsApplicationMenuOpen() || ui->IsItemMenuOpen() || ui->IsModalMenuOpen(),
        [ui](std::string_view name) { return ui->IsMenuOpen(name); }), std::memory_order_release);
}

void CALLBACK QueuePoll(PTP_CALLBACK_INSTANCE, void*, PTP_TIMER);
void BindDesktopExit(RE::UI& ui);

struct HudMenuEvents final : RE::BSTEventSink<RE::MenuOpenCloseEvent> {
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event,
        RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
    {
        if (event && Capturing()) {
            const std::string_view name{event->menuName.c_str()};
            if (auto* ui = RE::UI::GetSingleton()) {
                Push(Raw{.paused = ReadCombatPause(ui).Active(), .channel = Channel::pause});
                if (event->opening && name == "Journal Menu" && archive) BindDesktopExit(*ui);
            }
            const bool title = event->opening && name == "Main Menu";
            if (title) returnedToTitle.store(true);
            if (title || name == "Journal Menu" || name == "Console" || name == "MessageBoxMenu") {
                menuCheckpoint.store(true);
                // Wake the existing single-flight game task on both edges. A
                // confirmed quit needn't wait for the next 120 ms timer tick.
                QueuePoll(nullptr, nullptr, nullptr);
            }
        }
        if (event && event->opening && IsHudBlockingMenu(event->menuName.c_str())) {
            nativeMenuOpen.store(true, std::memory_order_release);
        } else RefreshHudVisibility();
        return RE::BSEventNotifyControl::kContinue;
    }
} hudMenuEvents;

void DrawHudFrame() noexcept
{
    if (!tracking.load(std::memory_order_acquire)) {
        CancelOverlayInput();
        return;
    }
    try {
        const auto snapshot = hudSnapshot.load(std::memory_order_acquire);
        if (!snapshot || !DrawOverlay(*snapshot, nativeMenuOpen.load(std::memory_order_acquire))) return;
        static bool reported{};
        if (!reported) {
            reported = true;
            SKSE::log::info("{}", Locales().Get("log.hud.first_frame"));
        }
    } catch (const std::exception& e) {
        CancelOverlayInput();
        static std::atomic_bool reported{};
        if (!reported.exchange(true)) SKSE::log::error("{}", Locales().Format("log.hud.draw_error", {e.what()}));
    }
}

std::filesystem::path bindingPluginsFolder;

void RequestBindingCheck()
{
    SKSE::GetTaskInterface()->AddTask([] {
        BindingIndex index;
        try {
            const auto* map = RE::ControlMap::GetSingleton();
            const auto* context = map ? map->controlMap[RE::ControlMap::InputContextID::kGameplay] : nullptr;
            if (context) {
                index.gameplayAvailable = true;
                for (const auto& binding : context->deviceMappings[RE::INPUT_DEVICE::kKeyboard]) {
                    if (binding.inputKey == 0 || binding.inputKey >= 255 || binding.eventID.empty()) continue;
                    index.rows.push_back({BindingSource::gameplay, binding.inputKey, binding.modifier ? -1 : 0,
                        binding.eventID.c_str()});
                }
            }
            ReadModBindings(index, bindingPluginsFolder, GetModuleHandleW(L"SKSEMenuFramework.dll") != nullptr,
                GetModuleHandleW(L"Lifecast.dll") != nullptr, GetModuleHandleW(L"Quickslot.dll") != nullptr);
        } catch (const std::exception&) {
            index.incomplete = true;
        }
        PublishBindings(std::move(index));
    });
}

template<bool settings>
void DrawMenuFrame() noexcept
{
    try {
        std::unique_lock guard(meterMutex, std::try_to_lock);
        if (!guard.owns_lock()) return;
        if constexpr (settings) DrawSettings(meter);
        else DrawHistory(meter, captureSeats);
    } catch (const std::exception& e) {
        static std::atomic_bool reported{};
        if (!reported.exchange(true)) SKSE::log::error("{}", Locales().Format("log.hud.draw_error", {e.what()}));
    }
}

void RegisterMenu()
{
    if (!hudReady && RegisterOverlay(DrawHudFrame, DrawMenuFrame<true>, DrawMenuFrame<false>)) {
        hudReady = true;
        SKSE::log::info("{}", Locales().Get("log.hud.framework"));
    }
    static bool listening{};
    if (!listening) {
        if (auto* ui = RE::UI::GetSingleton()) {
            ui->AddEventSink<RE::MenuOpenCloseEvent>(&hudMenuEvents);
            listening = true;
        }
    }
    if (hudReady) RefreshHudVisibility();
}

// Caller owns meterMutex. A normal menu quit may be the last callback before
// SKSE stops dispatching tasks. Never use the DLL detach path for I/O.
void EndSession(const char* via, bool gameThread)
{
    if (!tracking.exchange(false)) return;
    if (pollTimer) SetThreadpoolTimer(pollTimer, nullptr, 0, 0);
    const auto started = Now();
    unsigned unprocessed{};
    if (gameThread) {
        unprocessed = Drain(true);
        ClearMeleeWatches();
        Record({{"type","boundary"},{"t",Now()},{"reason","session_ended"}});
    } else {
        // A UI thread can be holding the game thread at a render barrier.
        // Only finish already normalized events here. No actor or UI access.
        {
            std::scoped_lock guard(queueMutex);
            unprocessed = PendingCapture(queue) + dropped;
        }
        followerEvidence.Flush(started, [](Json& row) {
            row.erase("_probe_caller");
            row.erase("_vm_clock");
            meter.Ingest(std::move(row));
        }, true, !unprocessed);
        followerEvidence.Clear();
        meter.Ingest({{"type","boundary"},{"t",started},{"reason","session_ended"}});
    }
    LogFinishedFights();
    const auto id = meter.History().empty() ? 0u : meter.History().back().id;
    const bool committed = archive && archive->CommitFinal(meter, Now(), StorageLimits());
    SKSE::log::info("[archive-end] flushed={} via={} fight={} game_thread={} unprocessed={} committed={} ms={}",
        committed && !unprocessed, via, id, gameThread, unprocessed, committed, Now() - started);
    if (desktopRequested.load()) {
        {
            std::scoped_lock guard(exitMutex);
            desktopCommitted = true;
        }
        exitFinished.notify_all();
    }
}

void JournalDesktopExit(const RE::FxDelegateArgs& args)
{
    auto* original = originalDesktop.load();
    try {
        if (Capturing() && !desktopRequested.exchange(true)) {
            const bool gameThread = GetCurrentThreadId() == captureGameThread.load(std::memory_order_relaxed);
            if (!gameThread) {
                // Prefer a full game-thread drain. A blocked task must not
                // prevent returning to the menu's original exit function.
                QueuePoll(nullptr, nullptr, nullptr);
                std::unique_lock lock(exitMutex);
                exitFinished.wait_for(lock, std::chrono::milliseconds(160), [] { return desktopCommitted; });
            }
            std::unique_lock guard(meterMutex, std::defer_lock);
            if (gameThread ? guard.try_lock() : guard.try_lock_for(std::chrono::milliseconds(150))) {
                if (tracking) EndSession("journal", gameThread);
            } else if (!tracking) {
                std::unique_lock lock(exitMutex);
                exitFinished.wait_for(lock, std::chrono::seconds(2), [] { return desktopCommitted; });
            } else {
                SKSE::log::warn("[archive-quit] busy; polling fallback");
            }
        }
    } catch (...) {
        // The game's quit callback must still run, even if the archive failed.
        try { SKSE::log::error("[archive-quit] finalization failed"); } catch (...) {}
    }
    original(args);
}

void CALLBACK QueuePoll(PTP_CALLBACK_INSTANCE, void*, PTP_TIMER)
{
    if (!tracking.load(std::memory_order_acquire) || taskPending.exchange(true)) return;
    SKSE::GetTaskInterface()->AddTask([] {
        struct Clear { ~Clear() { taskPending.store(false); } } clear;
        try {
            std::scoped_lock guard(meterMutex);
            if (!tracking) return;
            if (captureReady) {
                meter.SetDetailLimit(StorageLimits().detailed ? 20000 : 0);
                auto* main = RE::Main::GetSingleton();
                const bool title = returnedToTitle.exchange(false);
                const bool requestedDesktop = desktopRequested.load();
                if (title || requestedDesktop || (main && main->GetRuntimeData().quitGame)) {
                    EndSession(title ? "title" : requestedDesktop ? "journal_task" : "poll", true);
                    return;
                }
                Drain(false,vmClockAudit.enabled);
                // On opening a menu the newest events can still be inside the
                // matching window. Checkpoint again after the window has drained,
                // before a normal quit can pre-empt the two-second interval.
                static Time followup{};
                const auto wall = Now();
                const bool requested = menuCheckpoint.exchange(false);
                const bool due = followup && wall >= followup;
                if (due) followup = 0;
                if (requested && meter.Current()) followup = wall + WeaponEvidence::horizon + 1;
                CollectArchive(requested || due);
            }
            if (hudReady) {
                RefreshHudVisibility();
                const auto time = Now();
                if (!nativeMenuOpen.load(std::memory_order_acquire) && OverlayShown() && time >= nextHudSnapshot) {
                    nextHudSnapshot = time + 240;
                    const auto published = hudSnapshot.load(std::memory_order_acquire);
                    if (!published || !ReuseIdleHud(meter, *published, captureSeats, healthWriteReady))
                        hudSnapshot.store(std::make_shared<const HudSnapshot>(CaptureHudSnapshot(meter, captureSeats, healthWriteReady, published.get())),
                            std::memory_order_release);
                }
            }
            AdvanceJournalHistory();
        } catch (const std::exception& e) {
            std::scoped_lock guard(meterMutex);
            SKSE::log::error("{}", Locales().Format("log.statistics.exception", {e.what()}));
        }
    });
}

bool PreparePolling()
{
    if (!pollTimer) pollTimer = CreateThreadpoolTimer(QueuePoll, nullptr, nullptr);
    if (!pollTimer) {
        SKSE::log::error("{}", Locales().Get("log.capture.poll_timer_failed"));
        return false;
    }
    return true;
}

bool StartPolling()
{
    if (!PreparePolling()) return false;
    // The worker dispatches engine access to SKSE's game thread.
    FILETIME now{};
    SetThreadpoolTimer(pollTimer, &now, 120, 15);
    return true;
}

struct Site { std::uintptr_t slot, target; std::array<std::uint8_t, 16> entry; };
struct CallSites { std::uintptr_t hitHandler, contactTarget, physicalTarget, healthSetup, healthTarget; };
struct RuntimeAudit { REL::Version version; DWORD timestamp, imageSize; CallSites calls; std::array<Site, 12> sites; };
#include "RuntimeAudit.inl"

const RuntimeAudit* AuditFor(REL::Version version)
{
    auto found = std::ranges::find(audits, version, &RuntimeAudit::version);
    return found == std::end(audits) ? nullptr : found;
}

bool ImagePage(std::uintptr_t address, std::uintptr_t base, std::size_t size, DWORD allowed)
{
    MEMORY_BASIC_INFORMATION memory{};
    return VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) &&
        reinterpret_cast<std::uintptr_t>(memory.AllocationBase) == base && memory.State == MEM_COMMIT && memory.Type == MEM_IMAGE &&
        (memory.Protect & allowed) &&
        !(memory.Protect & PAGE_GUARD) && size <= reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize - address;
}

constexpr DWORD executablePage = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
constexpr DWORD readablePage = executablePage | PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY;

void BindDesktopExit(RE::UI& ui)
{
    const auto menu = ui.GetMenu("Journal Menu");
    auto* delegate = menu ? menu->fxDelegate.get() : nullptr;
    const char* name = "QuitToDesktop";
    auto* entry = delegate ? delegate->callbacks.GetAlt(name) : nullptr;
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const bool installed = entry && BindJournalExit(entry->callback, &JournalDesktopExit, originalDesktop,
        [base](auto callback) {
            const auto address = reinterpret_cast<std::uintptr_t>(callback);
            if (!ImagePage(address, base, 12, executablePage)) return false;
            const auto owner = QuitFlagOwner({reinterpret_cast<const std::uint8_t*>(address), 12}, address);
            if (!owner || owner % alignof(void*) || !ImagePage(owner, base, sizeof(void*), readablePage)) return false;
            auto* main = RE::Main::GetSingleton();
            return main && *reinterpret_cast<RE::Main* const*>(owner) == main &&
                reinterpret_cast<std::uintptr_t>(&main->GetRuntimeData().quitGame) ==
                    reinterpret_cast<std::uintptr_t>(main) + 0x10;
        });
    static std::atomic_int previous{-1};
    const int status = installed ? 1 : entry ? 2 : 0;
    if (previous.exchange(status) != status)
        SKSE::log::info("[archive-quit] journal={}", installed ? "armed" : entry ? "foreign_or_unverified" : "unavailable");
}

// Compatibility evidence is emitted once during installation. Combat threads never format it.
std::string CodeWindow(std::uintptr_t base, std::uintptr_t rva, std::size_t length)
{
    if (!ImagePage(base + rva, base, length, executablePage)) return "unreadable";
    std::string hex;
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(base + rva);
    for (std::size_t i = 0; i < length; ++i) fmt::format_to(std::back_inserter(hex), "{:02x}", bytes[i]);
    return hex;
}

bool AllChecked(std::initializer_list<bool> checks)
{
    return std::ranges::find(checks, false) == checks.end();
}

bool CodeMatches(std::uintptr_t base, std::uintptr_t rva, std::span<const std::uint8_t> expected,
    std::string_view feature)
{
    if (ImagePage(base + rva, base, expected.size(), executablePage) &&
        !std::memcmp(reinterpret_cast<const void*>(base + rva), expected.data(), expected.size())) return true;
    SKSE::log::warn("[compat] feature={} state=mismatch rva={:#x} expected_hash={:016x} actual={}",
        feature, rva, CaptureFingerprint(expected), CodeWindow(base, rva, expected.size()));
    return false;
}

enum class ResourceRoute { regen, regen_health, regen_magicka, regen_stamina, regen_general,
    cast, concentration, refund, absorption, sprint, attack, block, count };
constexpr std::array routeNames{"regen","regen_health","regen_magicka","regen_stamina","regen_general",
    "cast","concentration","refund","absorption","sprint","attack","block"};
struct ResourceGuard {
    std::uint32_t rva;
    std::uint8_t length, signOffset;
    std::uint64_t hash;
    std::uint32_t forwardCallee{};
};
struct ResourceRule {
    unsigned build;
    ResourceRoute route;
    std::uint32_t caller;
    ResourceGuard guards[5];
};
constexpr ResourceRule resourceRules[] = {
#include "ResourceAudit.inl"
};

// Read-only inspection of a mod's rel32 destination. If SKSE inserted an indirect
// jump, only follow its in-allocation pointer slot. Never execute or rewrite the stub.
std::uintptr_t ExternalCallee(std::uintptr_t base, std::uintptr_t address)
{
    MEMORY_BASIC_INFORMATION page{};
    auto executable = [&](std::uintptr_t p) {
        return VirtualQuery(reinterpret_cast<const void*>(p), &page, sizeof(page)) &&
            page.State == MEM_COMMIT && (page.Protect & executablePage) && !(page.Protect & PAGE_GUARD) &&
            reinterpret_cast<std::uintptr_t>(page.AllocationBase) != base;
    };
    if (!executable(address)) return 0;
    if (page.Type == MEM_IMAGE) return address;
    const auto begin = reinterpret_cast<std::uintptr_t>(page.BaseAddress), end = begin + page.RegionSize;
    if (end - address < 6) return 0;
    const auto* stub = reinterpret_cast<const std::uint8_t*>(address);
    if (stub[0] != 0xff || stub[1] != 0x25) return 0;
    std::int32_t offset{};
    std::memcpy(&offset, stub + 2, 4);
    const auto slot = address + 6 + offset;
    if (slot < begin || slot > end - sizeof(address)) return 0;
    std::memcpy(&address, reinterpret_cast<const void*>(slot), sizeof(address));
    return executable(address) && page.Type == MEM_IMAGE ? address : 0;
}

bool ResourceGuardMatches(std::uintptr_t base, const ResourceGuard& guard, int shift, bool relativeCost,
    std::uintptr_t& redirected, bool sprint = false)
{
    const auto addr = base + guard.rva + shift;
    std::array<std::uint8_t, 64> bytes{};
    if (!guard.length || guard.length > bytes.size() || !ImagePage(addr, base, guard.length, executablePage)) return false;
    std::memcpy(bytes.data(), reinterpret_cast<const void*>(addr), guard.length);
    if (const auto off = guard.signOffset) {
        if (off + 4u > guard.length) return false;
        // A forwarded sprint calculator may replace only the seven-byte sign operation.
        // All surrounding instructions must still match the build's fingerprint.
        if (sprint && off >= 3 && bytes[off - 3] == 0xe8 && bytes[off + 2] == 0x90 && bytes[off + 3] == 0x90) {
            std::int32_t disp{};
            std::memcpy(&disp, bytes.data() + off - 2, 4);
            redirected = ExternalCallee(base, addr + off + 2 + disp);
            if (!redirected) return false;
            bytes[off - 3] = 0x0f;
            bytes[off - 2] = 0x57;
            bytes[off - 1] = 0x05;
        } else {
            std::int32_t disp{};
            std::memcpy(&disp, bytes.data() + off, 4);
            const auto target = addr + off + 4 + disp;
            std::uint32_t mask{};
            if (!ImagePage(target, base, sizeof(mask), readablePage)) return false;
            std::memcpy(&mask, reinterpret_cast<const void*>(target), sizeof(mask));
            if (mask != 0x80000000u) return false;
        }
        std::fill_n(bytes.data() + off, 4, 0);
    }
    if (relativeCost && shift) {
        // The AE concentration cost window begins with MOV RCX,RBX and CALL rel32.
        if (guard.length < 8 || bytes[3] != 0xe8) return false;
        std::uint32_t disp{};
        std::memcpy(&disp, bytes.data() + 4, 4);
        disp += shift;
        std::memcpy(bytes.data() + 4, &disp, 4);
    }
    const std::span<const std::uint8_t> window{bytes.data(), guard.length};
    if (CaptureFingerprint(window) == guard.hash) return true;
    const auto size = guard.length;
    if (!guard.forwardCallee || size < 5 || bytes[size - 5] != 0xe8) return false;
    std::int32_t live{};
    std::memcpy(&live, bytes.data() + size - 4, 4);
    const auto original = static_cast<std::int32_t>(guard.forwardCallee) - static_cast<std::int32_t>(guard.rva + size);
    std::memcpy(bytes.data() + size - 4, &original, 4);
    if (CaptureFingerprint(window) != guard.hash) return false;
    redirected = ExternalCallee(base, addr + size + live);
    return redirected != 0;
}

void VerifyPortableResources(std::uintptr_t base, REL::Version version)
{
    std::array<std::uintptr_t, static_cast<std::size_t>(ResourceRoute::count)> verified{};
    for (const auto& rule : resourceRules) {
        if (rule.build != version.patch()) continue;
        const auto slot = static_cast<std::size_t>(rule.route);
        // The concentration update changed size across AE builds. Accept a shift
        // only if both the cost calculation and the AV write move together, uniquely.
        const int radius = version.minor() == 6 && rule.route == ResourceRoute::concentration ? 96 : 0;
        int matches = 0;
        std::uintptr_t redirected{};
        for (int shift = -radius; shift <= radius; ++shift) {
            bool ok = true;
            for (const auto& guard : rule.guards) {
                if (!guard.length) break;
                if (!ResourceGuardMatches(base, guard, shift, radius && &guard == rule.guards, redirected, rule.route == ResourceRoute::sprint)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                ++matches;
                verified[slot] = base + rule.caller + shift;
            }
        }
        if (matches != 1) {
            verified[slot] = 0;
            for (const auto& guard : rule.guards) {
                if (!guard.length) break;
                std::uintptr_t unused{};
                const bool match = ResourceGuardMatches(base, guard, 0, false, unused, rule.route == ResourceRoute::sprint);
                SKSE::log::info("[compat-check] feature={} rva={:#x} expected_hash={:016x} actual={} match={}",
                    routeNames[slot], guard.rva, guard.hash, CodeWindow(base, guard.rva, guard.length), match);
            }
        }
        if (matches == 1 && redirected) {
            SKSE::log::info("[compat] feature={} forwarded_to={}", routeNames[slot], CaptureAddress(redirected));
            if (rule.route == ResourceRoute::regen_stamina) {
                DWORD64 image{};
                if (const auto* f = RtlLookupFunctionEntry(redirected, &image, nullptr);
                    f && image + f->BeginAddress == redirected) {
                    regenWrapperBegin = redirected;
                    regenWrapperEnd = image + f->EndAddress;
                }
            }
        }
        SKSE::log::info("[compat] feature={} state={} candidate={:#x} matches={} active_rva={:#x}",
            routeNames[slot], matches == 1 ? "active" : "skipped", rule.caller, matches,
            verified[slot] ? verified[slot] - base : 0);
    }
    const auto at = [&](ResourceRoute route) { return verified[static_cast<std::size_t>(route)]; };
    sharedRegenWriter = version.minor() == 5;
    regenParents = {at(ResourceRoute::regen_health), at(ResourceRoute::regen_magicka),
        at(ResourceRoute::regen_stamina), at(ResourceRoute::regen_general)};
    regenReturnAddress = at(ResourceRoute::regen);
    if (sharedRegenWriter && std::ranges::none_of(regenParents, [](auto addr) { return addr != 0; }))
        regenReturnAddress = 0;
    spellResourceCallers = {at(ResourceRoute::cast), at(ResourceRoute::concentration), at(ResourceRoute::refund)};
    extraResourceCallers = {at(ResourceRoute::absorption), at(ResourceRoute::sprint), at(ResourceRoute::attack), at(ResourceRoute::block)};
}

std::optional<std::uint64_t> ResourceFingerprintAt(std::uintptr_t base, std::uintptr_t rva)
{
    const auto address = base + rva;
    if (!ImagePage(address, base, resourceCallWindow, executablePage)) return std::nullopt;
    return CaptureFingerprint({reinterpret_cast<const std::uint8_t*>(address), resourceCallWindow});
}

ExtraNativeResourceCallers VerifyExtraNativeResourceCallers(std::uintptr_t base)
{
    if (REL::Module::get().version() != REL::Version{1, 7, 104, 0}) return {};
    const auto matches = [&](std::uintptr_t rva, const auto& code) {
        const auto address = base + rva;
        if (!ImagePage(address, base, code.size(), executablePage)) return "page_unavailable";
        return std::memcmp(reinterpret_cast<const void*>(address), code.data(), code.size()) == 0 ? "ok" : "bytes_changed";
    };
    const auto checkWindow = [&](std::uintptr_t rva, std::uint64_t expected) {
        const auto actual = ResourceFingerprintAt(base, rva);
        if (!actual) return std::string{"page_unavailable"};
        return *actual == expected ? std::string{"ok"} : fmt::format("{:#018x}", *actual);
    };
    const auto logChangedBytes = [&](const char* label, const char* stage, std::uintptr_t rva, const auto& expected) {
        const auto address = base + rva;
        if (!resourceProbeEnabled || !ImagePage(address, base, expected.size(), executablePage)) return;
        const auto bytes = [](std::span<const std::uint8_t> code) {
            std::string hex;
            hex.reserve(code.size() * 2);
            for (const auto byte : code) fmt::format_to(std::back_inserter(hex), "{:02x}", byte);
            return hex;
        };
        SKSE::log::info("[native-resource-bytes] cause={} stage={} rva={:#x} expected={} actual={}", label, stage, rva,
            bytes(expected), bytes({reinterpret_cast<const std::uint8_t*>(address), expected.size()}));
    };
    const auto verify = [&](const char* label, std::uintptr_t caller, const auto& dispatch,
                            std::uintptr_t context, const auto& contextCode, const char* identity,
                            std::uint64_t oldCaller, std::uintptr_t oldHelperRva, std::uint64_t oldHelper,
                            bool alternateRoute = false, bool alternateWrite = false) {
        const std::string_view write = matches(caller - dispatch.size(), dispatch);
        const std::string_view route = matches(context, contextCode);
        const bool verified = (write == "ok" || alternateWrite) && (route == "ok" || alternateRoute) && std::string_view{identity} == "ok";
        SKSE::log::info("[native-resource-check] cause={} caller={:#x} state={} write={} context={} identity={} "
            "alternate_route={} alternate_write={} previous_caller_window={} previous_helper_window={}", label, caller, verified ? "active" : "skipped", write,
            route, identity, alternateRoute, alternateWrite, checkWindow(caller - resourceCallBefore, oldCaller), checkWindow(oldHelperRva, oldHelper));
        if (write == "bytes_changed") logChangedBytes(label, "write", caller - dispatch.size(), dispatch);
        if (route == "bytes_changed") logChangedBytes(label, "context", context, contextCode);
        return verified ? base + caller : 0;
    };

    // Check each semantic anchor and the original ActorValue dispatch. The calculator's body
    // and the instructions after the write can change without moving ownership of the write.
    using Bytes = std::uint8_t;
    constexpr std::array<Bytes, 16> absorbChance{0xBA,0x53,0,0,0,0x41,0x2B,0xD8,0x4C,0x8B,0x47,0x18,0x41,0xFF,0x50,0x08};
    constexpr std::array<Bytes, 19> absorb{0xBA,0x02,0,0,0,0x48,0x8D,0x4F,0x18,0x0F,0x28,0xD8,0x44,0x8D,0x42,0x17,0xFF,0x53,0x30};
    constexpr std::array<Bytes, 28> sprint{0x0F,0x57,0x05,0x3B,0x71,0x4A,0x01,0xBA,0x02,0,0,0,0x48,0x8B,0x03,0x0F,
        0x28,0xD8,0x48,0x8B,0xCB,0x44,0x8D,0x42,0x18,0xFF,0x50,0x30};
    constexpr std::array<Bytes, 28> attack{0x48,0x8B,0x03,0x0F,0x28,0xDE,0x0F,0x57,0x1D,0xAF,0x06,0x49,0x01,0xBA,
        0x02,0,0,0,0x44,0x8D,0x42,0x18,0x48,0x8B,0xCB,0xFF,0x50,0x30};
    constexpr std::array<Bytes, 5> absorptionCost{0xE8,0xDD,0x37,0xA7,0xFF};
    constexpr std::array<Bytes, 5> sprintCost{0xE8,0xD2,0xBE,0xD6,0xFF};
    constexpr std::array<Bytes, 14> sprintReadback{0x48,0x8B,0x03,0xBA,0x1A,0,0,0,0x48,0x8B,0xCB,0xFF,0x50,0x08};
    constexpr std::array<Bytes, 17> attackCost{0xE8,0x0A,0x37,0xD5,0xFF,0x0F,0x28,0xF0,0x0F,0x2F,0xF7,0x0F,0x86,0x88,0,0,0};
    // The attack flags, owner setup and Stamina readback identify the original caller
    // independently of the cost calculator and the guard some mods replace.
    constexpr std::array<Bytes, 13> attackFlags{0x49,0x8B,0x17,0x8B,0x42,0x28,0xC1,0xE8,0x02,0xA8,0x01,0x74,0x0F};
    constexpr std::array<Bytes, 10> attackOwner{0x48,0x8D,0x9F,0xB8,0,0,0,0x48,0x8B,0xCB};
    constexpr std::array<Bytes, 14> attackReadback{0x48,0x8B,0x03,0xBA,0x1A,0,0,0,0x48,0x8B,0xCB,0xFF,0x50,0x08};
    const std::string_view flags = matches(0x6CC02B, attackFlags), owner = matches(0x6CC047, attackOwner),
        readback = matches(0x6CC090, attackReadback);
    const bool attackRoute = flags == "ok" && owner == "ok" && readback == "ok";
    const auto sprintRead = matches(0x6B560A, sprintReadback);
    const auto compatibleSprint = [&] {
        constexpr auto rva = 0x6B55EEu;
        const auto site = base + rva;
        if (!ImagePage(site, base, sprint.size(), executablePage)) return false;
        const auto* bytes = reinterpret_cast<const Bytes*>(site);
        if (!SprintHelperCall({bytes, sprint.size()}, sprint)) return false;
        std::int32_t displacement{};
        std::memcpy(&displacement, bytes + 1, sizeof(displacement));
        const auto target = static_cast<std::uintptr_t>(static_cast<std::int64_t>(site + 5) + displacement);
        MEMORY_BASIC_INFORMATION page{};
        return target && (target < site || target >= site + sprint.size()) &&
            VirtualQuery(reinterpret_cast<const void*>(target), &page, sizeof(page)) && page.State == MEM_COMMIT &&
            (page.Protect & executablePage) && !(page.Protect & PAGE_GUARD);
    }();
    if (flags == "bytes_changed") logChangedBytes("attack_cost", "attack_flags", 0x6CC02B, attackFlags);
    if (owner == "bytes_changed") logChangedBytes("attack_cost", "actor_value_owner", 0x6CC047, attackOwner);
    if (readback == "bytes_changed") logChangedBytes("attack_cost", "stamina_readback", 0x6CC090, attackReadback);
    return {
        verify("spell_absorption", 0x6D5296, absorb, 0x6D527E, absorptionCost, matches(0x6D5259, absorbChance),
            0x074DAB59A0B6E857, 0x6D5210, 0xD4855481E14568FB),
        verify("sprint_cost", 0x6B560A, sprint, 0x6B55E9, sprintCost, sprintRead,
            0x42739840912BA62A, 0x4214C0, 0x9C8FE690D9F92647, false, compatibleSprint),
        verify("attack_cost", 0x6CC090, attack, 0x6CC051, attackCost, "ok",
            0x2100D97E1AA14BA5, 0x41F760, 0xD42B3A8BE9C5D27F, attackRoute)
    };
}

bool VerifiedModuleWrite(std::uintptr_t base, std::uint32_t timestamp, std::uint32_t expectedSize,
    std::uint32_t rva, std::uint64_t fingerprint)
{
    if (!base || !ImagePage(base, base, sizeof(IMAGE_DOS_HEADER), readablePage)) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        !ImagePage(base + dos->e_lfanew, base, sizeof(IMAGE_NT_HEADERS64), readablePage)) return false;
    const auto* image = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto size = image->OptionalHeader.SizeOfImage;
    if (image->Signature != IMAGE_NT_SIGNATURE || image->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        image->FileHeader.TimeDateStamp != timestamp ||
        size != expectedSize || rva < resourceCallBefore ||
        static_cast<std::uintptr_t>(rva) + (resourceCallWindow - resourceCallBefore) > size ||
        ResourceFingerprintAt(base, rva - resourceCallBefore) != fingerprint) return false;
    return true;
}

std::optional<ExternalResourceSite> VerifyExternalResourceSite(const Json& row)
{
    if (!row.is_object() || row.size() != (row.contains("method_key") ? 8 : 7)) return std::nullopt;
    std::string methodKey;
    if (const auto method = row.find("method_key"); method != row.end()) {
        if (!method->is_string() || !ValidResourceKey(method->get_ref<const std::string&>(), "resource.method."))
            return std::nullopt;
        methodKey = method->get<std::string>();
    }
    for (const auto key : {"module", "fingerprint", "av", "cause"}) {
        if (!row.contains(key) || !row.at(key).is_string()) return std::nullopt;
    }
    for (const auto key : {"timestamp", "image_size", "return_rva"}) {
        if (!row.contains(key) || !row.at(key).is_number_unsigned() || row.at(key).get<std::uint64_t>() > UINT32_MAX)
            return std::nullopt;
    }
    const auto& name = row.at("module").get_ref<const std::string&>();
    if (name.size() > 96 || !ValidModuleFilename(name) ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") != std::string::npos)
        return std::nullopt;
    const auto& av = row.at("av");
    const auto value = av == "magicka" ? AV::kMagicka : av == "stamina" ? AV::kStamina :
        av == "health" ? AV::kHealth : AV::kNone;
    const auto origin = ExternalOrigin(av.get_ref<const std::string&>(), row.at("cause").get_ref<const std::string&>());
    if (origin == ResourceOrigin::unknown) return std::nullopt;

    const auto& hex = row.at("fingerprint").get_ref<const std::string&>();
    if (hex.size() != 16) return std::nullopt;
    std::uint64_t fingerprint{};
    const auto end = hex.data() + hex.size();
    const auto parsed = std::from_chars(hex.data(), end, fingerprint, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;

    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleA(name.c_str()));
    const auto rva = row.at("return_rva").get<std::uint32_t>();
    if (!VerifiedModuleWrite(base, row.at("timestamp"), row.at("image_size"), rva, fingerprint)) return std::nullopt;
    return ExternalResourceSite{base + rva, value, origin, fmt::format("{}+{:#x}", name, rva), name, std::move(methodKey)};
}

// Audited in the distributed Valhalla 1.3.2 image. A helper alone cannot
// distinguish block from attack, or which participant recovered stamina.
void LoadCombatResourcePaths()
{
    const auto module = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(L"valhallaCombat.dll"));
    if (!module) return;
    constexpr std::array parentRules{
        std::tuple{0x31938u, 0xe43bdd25b43703d6ULL, ResourceOrigin::blockCost},
        std::tuple{0x31c52u, 0xf84f08ae55b1f12eULL, ResourceOrigin::blockCost},
        std::tuple{0x31c7bu, 0xce461651cddf1affULL, ResourceOrigin::blockCost},
        std::tuple{0x48493u, 0xee3dcf7a2dbf1746ULL, ResourceOrigin::attackCost},
        std::tuple{0x3df70u, 0x52f1bcc9c343516fULL, ResourceOrigin::struckRecovery},
        std::tuple{0x48440u, 0xf9fd04b860f11dffULL, ResourceOrigin::hitRecovery}
    };
    unsigned count{};
    for (unsigned gain = 0; gain <= 1; ++gain) {
        const auto rva = gain ? 0x4b299u : 0x4afe0u;
        const auto hash = gain ? 0xe9a283f35dfc70ceULL : 0x278aec3cddf7134fULL;
        if (!VerifiedModuleWrite(module, 1670755194u, 618496u, rva, hash)) continue;
        combatResourceWriters[gain] = module + rva;
        for (const auto& [parent, fingerprint, origin] : parentRules) {
            if (ResourceMeaning(origin).gain != bool(gain) ||
                ResourceFingerprintAt(module, parent - resourceCallBefore) != fingerprint) continue;
            combatPathAvailable[gain] = true;
            combatResourcePaths[count++] = {module + rva, module + parent, origin,
                fmt::format("valhallaCombat.dll+{:#x}<-{:#x}", rva, parent),
                std::string("resource.method.valhalla.") + ResourceMeaning(origin).id};
        }
    }
    SKSE::log::info("[compat] module=valhallaCombat.dll verified_stamina_paths={}/{}", count, parentRules.size());
}

void LoadExternalResourceSites()
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(externalResourceFile, error)) return;
    const auto size = std::filesystem::file_size(externalResourceFile, error);
    std::ifstream file(externalResourceFile, std::ios::binary);
    const auto rules = !error && size <= 16 * 1024 && file ? Json::parse(file, nullptr, false) : Json{};
    if (!rules.is_array() || rules.size() > 32) {
        SKSE::log::warn("{}", Locales().Get("log.resource_rules.invalid"));
        return;
    }
    std::map<std::uintptr_t, std::optional<ExternalResourceSite>> verified;
    for (const auto& row : rules) {
        auto site = VerifyExternalResourceSite(row);
        if (!site || std::ranges::find(combatResourceWriters, site->caller) != combatResourceWriters.end()) continue;
        auto [entry, inserted] = verified.try_emplace(site->caller, std::move(site));
        if (!inserted) entry->second.reset();
    }
    for (auto& [caller, site] : verified) {
        if (site) externalResourceSites.push_back(std::move(*site));
    }
    for (const auto& site : externalResourceSites) {
        SKSE::log::info("{}", Locales().Format("log.resource_rules.active", {site.label,
            Locales().Get(std::string{"resource.cause."} + ResourceMeaning(site.origin).id)}));
    }
    if (externalResourceSites.size() != rules.size()) {
        SKSE::log::warn("{}", Locales().Format("log.resource_rules.skipped", {std::to_string(rules.size() - externalResourceSites.size())}));
    }
}

std::uintptr_t VerifyRegenerationCaller(std::uintptr_t base)
{
    if (REL::Module::get().version() != REL::Version{1, 7, 104, 0}) return 0;
    // The per-resource update routines call the same helper. It scales the
    // positive regeneration rate by elapsed time, then invokes ModActorValue.
    const auto check = [&](std::uintptr_t rva, const auto& signature) {
        return ImagePage(base + rva, base, signature.size(), executablePage) &&
            std::memcmp(reinterpret_cast<const void*>(base + rva), signature.data(), signature.size()) == 0;
    };
    using Bytes = std::uint8_t;
    constexpr std::array<Bytes, 13> health{0xBA,0x18,0,0,0,0x48,0x8B,0xCB,0xE8,0xA8,0x02,0,0};
    constexpr std::array<Bytes, 13> stamina{0xBA,0x1A,0,0,0,0x48,0x8B,0xCE,0xE8,0xAA,0x01,0,0};
    constexpr std::array<Bytes, 13> magicka{0xBA,0x19,0,0,0,0x48,0x8B,0xCB,0xE8,0x28,0x01,0,0};
    constexpr std::array<Bytes, 23> rate{0xE8,0x85,0,0,0,0x0F,0x28,0xF0,0x0F,0x57,0xFF,0x0F,0x2F,0xF7,
        0x76,0x52,0xF3,0x41,0x0F,0x59,0xF0,0x0F,0x2F};
    constexpr std::array<Bytes, 24> dispatch{0x48,0x8D,0x8F,0xB8,0,0,0,0x0F,0x28,0xDE,0x48,0x8B,0x01,0x44,0x8B,0xC3,
        0xBA,0x02,0,0,0,0xFF,0x50,0x30};
    std::uintptr_t redirected{};
    const ResourceGuard staminaGuard{0x6C46F9, static_cast<std::uint8_t>(stamina.size()), 0, CaptureFingerprint(stamina), 0x6C48B0};
    const bool staminaRoute = ResourceGuardMatches(base, staminaGuard, 0, false, redirected);
    if (staminaRoute && redirected) SKSE::log::info("[compat] feature=regen_stamina forwarded_to={}", CaptureAddress(redirected));
    return check(0x6C45FB, health) && staminaRoute && check(0x6C477B, magicka) &&
        check(0x6C48D6, rate) && check(0x6C4920, dispatch) ? base + 0x6C4938 : 0;
}

SpellResourceCallers VerifySpellResourceCallers(std::uintptr_t base)
{
    if (REL::Module::get().version() != REL::Version{1, 7, 104, 0}) return {};
    const auto check = [&](std::uintptr_t rva, const auto& signature) {
        return ImagePage(base + rva, base, signature.size(), executablePage) &&
            std::memcmp(reinterpret_cast<const void*>(base + rva), signature.data(), signature.size()) == 0;
    };
    using B = std::uint8_t;
    // SpellCast withdraws the resolved cost directly. Update multiplies the
    // concentration cost by elapsed time. InterruptCastImpl returns paid cost.
    constexpr std::array<B, 14> castResource{0x8B,0x97,0xF4,0,0,0,0x48,0x8B,0xCB,0xE8,0x72,0x52,0x01,0};
    constexpr std::array<B, 32> castDebit{0x48,0x81,0xC1,0xB8,0,0,0,0x4C,0x8B,0x09,0x0F,0x57,0x35,0xC2,0xC7,0x59,
        0x01,0x0F,0x28,0xDE,0x44,0x8B,0xC0,0xBA,0x02,0,0,0,0x41,0xFF,0x51,0x30};
    constexpr std::array<B, 16> rate{0x48,0x8B,0xCB,0xE8,0x44,0x32,0,0,0x0F,0x28,0xF0,0xF3,0x41,0x0F,0x59,0xF0};
    constexpr std::array<B, 31> channelDebit{0x48,0x81,0xC1,0xB8,0,0,0,0x48,0x8B,0x01,0x0F,0x57,0x35,0x6F,0xCC,0x59,
        0x01,0x0F,0x28,0xDE,0x45,0x8B,0xC6,0xBA,0x02,0,0,0,0xFF,0x50,0x30};
    constexpr std::array<B, 15> refundResource{0xE8,0xCE,0x5A,0x01,0,0x8B,0xF8,0x83,0xF8,0xFF,0x74,0x27,0x48,0x8B,0x13};
    constexpr std::array<B, 30> refundCredit{0xF3,0x0F,0x10,0x9B,0xF0,0,0,0,0x44,0x8B,0xC7,0xBA,0x02,0,0,0,
        0x48,0x8D,0x88,0xB8,0,0,0,0x4C,0x8B,0x09,0x41,0xFF,0x51,0x30};
    return {
        check(0x5BFF40, castResource) && check(0x5BFF5D, castDebit) ? base + 0x5BFF7D : 0,
        check(0x5BFA74, rate) && check(0x5BFAB0, channelDebit) ? base + 0x5BFACF : 0,
        check(0x5BF6ED, refundResource) && check(0x5BF702, refundCredit) ? base + 0x5BF720 : 0
    };
}

bool AttachAuditedCall([[maybe_unused]] std::uintptr_t base, [[maybe_unused]] std::uintptr_t site,
    [[maybe_unused]] std::uintptr_t target, [[maybe_unused]] std::uintptr_t observer)
{
#if defined(_MSC_VER) && defined(_M_X64)
    const auto block = site - site % callBlockSize;
    const auto skip = [&](const char* reason) {
        SKSE::log::warn("[compat-attach] rva={:#x} state=skipped reason={}", site-base, reason);
        return false;
    };
    if (!IsProcessorFeaturePresent(PF_COMPARE_EXCHANGE128)) return skip("cpu_atomic128");
    if (!ImagePage(block, base, callBlockSize, executablePage)) return skip("page_unavailable");

    CallBlock before{};
    std::memcpy(before.data(), reinterpret_cast<const void*>(block), callBlockSize);
    auto& trampoline = SKSE::GetTrampoline();
    // x64 RIP-relative indirect jump through the pointer following the instruction.
    constexpr std::array<unsigned char, 6> jump{0xFF, 0x25, 0, 0, 0, 0};
    constexpr auto stubSize = jump.size() + sizeof(observer);
    if (!RedirectCall(before, site, target, target)) return skip("call_alignment_or_target");
    if (trampoline.free_size() < stubSize) return skip("trampoline_capacity");
    auto* stub = static_cast<unsigned char*>(trampoline.allocate(stubSize));
    const auto replacement = RedirectCall(before, site, target, reinterpret_cast<std::uintptr_t>(stub));
    if (!replacement) return skip("trampoline_range");
    std::memcpy(stub, jump.data(), jump.size());
    std::memcpy(stub + jump.size(), &observer, sizeof(observer));
    const auto process = GetCurrentProcess();
    if (!FlushInstructionCache(process, stub, stubSize)) return skip("trampoline_flush");

    DWORD protection{};
    if (!VirtualProtect(reinterpret_cast<void*>(block), callBlockSize, PAGE_EXECUTE_READWRITE, &protection)) return skip("page_protection");
    // Compare the instruction and its neighbors in the operation that commits the patch.
    // A later-loaded independent writer can still replace this hook.
    const bool attached = PublishCallBlock(reinterpret_cast<volatile std::int64_t*>(block), before, *replacement);
    if (attached) FlushInstructionCache(process, reinterpret_cast<const void*>(block), callBlockSize);
    DWORD unused{};
    if (!VirtualProtect(reinterpret_cast<void*>(block), callBlockSize, protection, &unused))
        SKSE::log::error("[compat-attach] kind=call restore_failed rva={:#x} error={}", site-base, GetLastError());
    return attached || skip("call_changed_before_commit");
#else
    return false;
#endif
}

std::uintptr_t ContactDestination(std::uintptr_t target)
{
    MEMORY_BASIC_INFORMATION memory{};
    const auto executable = [&](std::uintptr_t address) {
        return VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) &&
            memory.State == MEM_COMMIT && (memory.Protect & executablePage) && !(memory.Protect & PAGE_GUARD);
    };
    if (!executable(target)) return false;
    if (memory.Type == MEM_IMAGE) return target;
    // A standard x64 jump relay can live outside its DLL's image. Validate the
    // relay and its destination, then forward to the relay the engine called.
    constexpr std::array<std::uint8_t, 6> jump{0xFF, 0x25, 0, 0, 0, 0};
    if (memory.Type != MEM_PRIVATE ||
        reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize - target < jump.size() + sizeof(target) ||
        std::memcmp(reinterpret_cast<const void*>(target), jump.data(), jump.size())) return false;
    std::uintptr_t downstream{};
    std::memcpy(&downstream, reinterpret_cast<const void*>(target + jump.size()), sizeof(downstream));
    return executable(downstream) && memory.Type == MEM_IMAGE ? downstream : 0;
}

bool InstallContact(std::uintptr_t base, const CallSites& calls)
{
    const auto skip = [](std::string_view reason) {
        SKSE::log::warn("{}", Locales().Format("log.hit.contact_skipped", {Locales().Get(reason)}));
        return false;
    };
    const auto attach = [&](std::uintptr_t site, std::uintptr_t target) {
        NativeContact::original = reinterpret_cast<decltype(NativeContact::original)>(target);
        return AttachAuditedCall(base, site, target, reinterpret_cast<std::uintptr_t>(&NativeContact::Run)) ||
            skip("log.hit.contact_patch");
    };
    const auto version = REL::Module::get().version();
    const bool se = version.minor() == 5;
    const auto callRva = se ? 0x627409 : calls.hitHandler + 0xFA;
    const auto site = base + callRva;
    if (se) {
        // The outer handler passes Actor and HitData to a helper. Only the inner
        // call receives the AIProcess pointer expected by NativeContact::Run.
        constexpr std::array<std::uint8_t, 15> outer{
            0x49,0x8b,0xd7,0x49,0x8b,0xce,0xe8,0xfa,0x0e,0,0,0x41,0x8b,0x47,0x18};
        constexpr std::array<std::uint8_t, 12> inner{
            0x48,0x8b,0x89,0xf0,0,0,0,0x48,0x85,0xc9,0x74,0x06};
        constexpr std::array<std::uint8_t, 3> resume{0x90,0x89,0x1f};
        constexpr std::array<std::uint8_t, 7> field{0x48,0x8b,0x89,0x90,0x01,0,0};
        constexpr std::array<std::uint8_t, 5> size{0xba,0x90,0,0,0};
        if (!AllChecked({CodeMatches(base, calls.hitHandler + 0xbb, outer, "contact.outer"),
            CodeMatches(base, callRva - inner.size(), inner, "contact.process"),
            CodeMatches(base, callRva + 5, resume, "contact.resume"),
            CodeMatches(base, calls.contactTarget + 0x23, field, "contact.saved_field"),
            CodeMatches(base, calls.contactTarget + 0x51, size, "contact.copy_size")}))
            return skip("log.hit.contact_context");
    } else {
        std::array<std::uint8_t, 15> setup{0x49,0x8B,0x8F,0xF8,0,0,0,0x48,0x85,0xC9,0x74,0x09,0x49,0x8B,0xD5};
        if (version < REL::Version{1,6,629,0}) setup[3] = 0xf0;
        constexpr std::array<std::uint8_t, 9> resume{0x90,0x42,0x89,0x1C,0x37,0x41,0x8B,0x45,0x18};
        if (!AllChecked({CodeMatches(base, callRva - setup.size(), setup, "contact.setup"),
            CodeMatches(base, callRva + 5, resume, "contact.resume")}))
            return skip("log.hit.contact_context");
    }
    CallBlock block{};
    const auto aligned = site - site % callBlockSize;
    if (!ImagePage(aligned, base, callBlockSize, executablePage)) return skip("log.hit.contact_context");
    std::memcpy(block.data(), reinterpret_cast<const void*>(aligned), callBlockSize);
    const auto target = RelativeCallTarget(block, site);
    const auto destination = target ? ContactDestination(*target) : 0;
    if (!destination) return skip("log.hit.contact_destination");
    if (*target != base + calls.contactTarget) {
        if (ImagePage(*target, base, 1, executablePage)) return skip("log.hit.contact_destination");
        SKSE::log::info("[compat] feature=contact chain={} relay={}", CaptureAddress(destination), destination != *target);
    }
    return attach(site, *target);
}

bool InstallPhysicalWrite(std::uintptr_t base, const CallSites& calls)
{
#ifdef PARTY_PHYSICAL_ENTRY
    if (!calls.physicalTarget) return false;
    const bool se = REL::Module::get().version().minor() == 5;
    const auto handler = calls.hitHandler;
    const auto call = handler + (se ? 0x397 : 0x4A7);
    const std::array<std::uint8_t,6> savedArguments = se ?
        std::array<std::uint8_t,6>{0x4c,0x8b,0xfa,0x4c,0x8b,0xf1} :
        std::array<std::uint8_t,6>{0x4c,0x8b,0xea,0x4c,0x8b,0xf9};
    const std::array<std::uint8_t,18> hitFields = se ?
        std::array<std::uint8_t,18>{0xf3,0x45,0x0f,0x10,0x57,0x50,0xf3,0x45,0x0f,0x10,0x6f,0x54,0xf3,0x45,0x0f,0x10,0x67,0x5c} :
        std::array<std::uint8_t,18>{0xf3,0x45,0x0f,0x10,0x55,0x50,0xf3,0x45,0x0f,0x10,0x75,0x54,0xf3,0x45,0x0f,0x10,0x6d,0x5c};
    std::array<std::uint8_t,13> dispatch{0x45,0x33,0xC9,0x4C,0x8B,0xC3,0x41,0x0F,0x28,0xCA,0x49,0x8B,0xCF};
    if (se) dispatch.back() = 0xce;
    constexpr std::array<std::uint8_t,2> checkResult{0x84,0xC0};
    constexpr std::array<std::uint8_t,16> callee{0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,
        0x57,0x48,0x83,0xEC,0x50,0x48};
    if (!AllChecked({CodeMatches(base, handler + (se ? 0x5a : 0x62), savedArguments, "physical.saved_arguments"),
        CodeMatches(base, handler + (se ? 0x177 : 0x290), hitFields, "physical.hit_fields"),
        CodeMatches(base, call - dispatch.size(), dispatch, "physical.dispatch"),
        CodeMatches(base, call + 5, checkResult, "physical.resume"),
        CodeMatches(base, calls.physicalTarget, callee, "physical.callee")})) return false;
    const auto target = base + calls.physicalTarget;
    physicalOriginal = reinterpret_cast<decltype(physicalOriginal)>(target);
    return AttachAuditedCall(base, base + call, target, reinterpret_cast<std::uintptr_t>(se ? &PartyPhysicalEntrySE : &PartyPhysicalEntry));
#else
    return false;
#endif
}

bool InstallHealthWrite(std::uintptr_t base, const CallSites& calls)
{
    if (!calls.healthSetup || !calls.healthTarget) return false;
    constexpr std::array<std::uint8_t, 17> context{0x0F, 0x28, 0xDE, 0x48, 0x89, 0x6C, 0x24, 0x20,
        0x41, 0x0F, 0x28, 0xD1, 0x8B, 0xD6, 0x48, 0x8B, 0xCB};
    constexpr std::array<std::uint8_t, 16> entry{0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
        0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x70, 0x0F};
    const auto setup = base + calls.healthSetup, site = setup + context.size(), target = base + calls.healthTarget;
    if (!AllChecked({CodeMatches(base, calls.healthSetup, context, "health_write.arguments"),
        CodeMatches(base, calls.healthTarget, entry, "health_write.callee")})) return false;
    HealthWrite::original = reinterpret_cast<decltype(HealthWrite::original)>(target);
    return AttachAuditedCall(base, site, target, reinterpret_cast<std::uintptr_t>(&HealthWrite::Run));
}

std::optional<std::uintptr_t> ReadCaptureHop(const CaptureHop& hop, std::uintptr_t address)
{
    const auto& expected = captureModules[static_cast<std::size_t>(hop.owner)];
    const auto image = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(expected.file));
    if (!image || address != image + hop.entry) return std::nullopt;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    const auto original = image + hop.savedOriginal;
    if (pe->FileHeader.TimeDateStamp != expected.timestamp || pe->OptionalHeader.SizeOfImage != expected.imageSize ||
        !ImagePage(address, image, hop.length, executablePage) ||
        !ImagePage(original, image, sizeof(std::uintptr_t), readablePage) ||
        CaptureFingerprint({reinterpret_cast<const std::uint8_t*>(address), hop.length}) != hop.fingerprint) return std::nullopt;
    return *reinterpret_cast<const std::uintptr_t*>(original);
}

HMODULE CaptureModuleFor(std::uintptr_t address)
{
    HMODULE module{};
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(address), &module);
    return module;
}

std::string CaptureModuleBasename(HMODULE module)
{
    std::array<wchar_t, 4096> path{};
    const auto length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    const std::wstring_view name(path.data(), length);
    const auto basename = name.substr(name.find_last_of(L"/\\") + 1);
    const auto count = static_cast<int>(basename.size());
    const auto size = WideCharToMultiByte(CP_UTF8, 0, basename.data(), count, nullptr, 0, nullptr, nullptr);
    if (!size) return {};
    std::string utf8(size, '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, basename.data(), count, utf8.data(), size, nullptr, nullptr)) return {};
    return utf8;
}

std::string CaptureAddress(std::uintptr_t address)
{
    const auto module = CaptureModuleFor(address);
    const auto name = module ? CaptureModuleBasename(module) : std::string{};
    if (name.empty()) return Locales().Get("log.capture.unmapped_owner");
    return fmt::format("{}+{:#x}", name, address - reinterpret_cast<std::uintptr_t>(module));
}

std::uintptr_t Ready(const RuntimeAudit& audit, std::uintptr_t base, std::size_t index)
{
    const auto& site = audit.sites[index];
    const auto slot = base + site.slot;
    if (slot % alignof(std::uintptr_t) || !ImagePage(slot, base, sizeof(std::uintptr_t), readablePage)) return 0;
    const auto address = *reinterpret_cast<const std::uintptr_t*>(slot);
    const auto native = base + site.target;
    const auto seat = std::to_string(index);
    const bool hasOnDiskCode = std::ranges::any_of(site.entry, [](auto byte) { return byte != 0; });
    if (!ImagePage(native, base, site.entry.size(), executablePage) ||
        (hasOnDiskCode && std::memcmp(reinterpret_cast<const void*>(native), site.entry.data(), site.entry.size()) != 0)) {
        SKSE::log::warn("{}", Locales().Format("log.capture.native_mismatch", {seat, CaptureAddress(native)}));
        return 0;
    }
    bool brokenForwarder{};
    const auto chain = ResolveCaptureChain(index, address, native, [&](const CaptureHop& hop, std::uintptr_t entry) {
        const auto next = ReadCaptureHop(hop, entry);
        if (next && (!*next || *next == entry || *next == address)) brokenForwarder = true;
        return next;
    });
    if (!chain) {
        // The running vtable supplies the callback at the engine's verified ABI.
        // Call its current owner directly, without interpreting its private forwarding state.
        const auto owner = reinterpret_cast<std::uintptr_t>(CaptureModuleFor(address));
        const auto self = reinterpret_cast<std::uintptr_t>(CaptureModuleFor(reinterpret_cast<std::uintptr_t>(&Ready)));
        if (!brokenForwarder && owner && owner != base && owner != self && ImagePage(address, owner, 1, executablePage)) {
            SKSE::log::info("{}", Locales().Format("log.capture.chain_generic", {seat, CaptureAddress(address)}));
            return address;
        }
        SKSE::log::warn("{}", Locales().Format("log.capture.chain_unverified", {seat, CaptureAddress(address)}));
        return 0;
    }
    if (chain->first) {
        std::string path = captureModules[static_cast<std::size_t>(chain->first->owner)].label;
        if (chain->second) path += Locales().Format("log.capture.chain_next", {captureModules[static_cast<std::size_t>(chain->second->owner)].label});
        SKSE::log::info("{}", Locales().Format("log.capture.chain_verified", {seat, path}));
    }
    return address;
}

#include "RuntimeValidation.inl"

unsigned InstallCapture()
{
    const auto* audit = AuditFor(REL::Module::get().version());
    if (!audit) return 0;
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* image = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    SKSE::log::info("[compat-image] timestamp={:#x} image_size={:#x} expected={:#x}/{:#x}", image->FileHeader.TimeDateStamp,
        image->OptionalHeader.SizeOfImage, audit->timestamp, audit->imageSize);
    if (!CompatibleImage(*audit,base,*image)) {
        SKSE::log::error("{}", Locales().Get("log.capture.exe_mismatch"));
        return 0;
    }
    if (GetModuleHandleW(L"FloatingDamageNG.dll")) {
        SKSE::log::warn("{}", Locales().Get("log.capture.conflict"));
        return 0;
    }
    if (audit->version == REL::Version{1, 7, 104, 0}) {
        regenReturnAddress = VerifyRegenerationCaller(base);
        spellResourceCallers = VerifySpellResourceCallers(base);
        extraResourceCallers = VerifyExtraNativeResourceCallers(base);
        for (const auto& rule : resourceRules) {
            if (rule.build != 104 || rule.route != ResourceRoute::block) continue;
            std::uintptr_t redirected{};
            if (std::ranges::all_of(rule.guards, [&](const auto& g) {
                return !g.length || ResourceGuardMatches(base, g, 0, false, redirected);
            })) extraResourceCallers.block = base + rule.caller;
        }
    } else {
        VerifyPortableResources(base, audit->version);
    }
    LoadCombatResourcePaths();
    LoadExternalResourceSites();
    std::array<std::uintptr_t, captureSeatCount> originals{};
    for (std::size_t i = 0; i < originals.size(); ++i) {
        originals[i] = Ready(*audit, base, i);
    }
    unsigned installed{};
    const auto install = [&]<SettlementSeat Seat, template <SettlementSeat> class Hook>() {
        constexpr auto index = Index(Seat);
        const auto& site = audit->sites[index];
        const auto slot = base + site.slot;
        const auto original = originals[index];
        const auto result = original ? ReplaceCaptureSlot(base, slot, reinterpret_cast<void*>(original),
            reinterpret_cast<void*>(&Hook<Seat>::Run), [original]() noexcept {
                Hook<Seat>::original = reinterpret_cast<decltype(Hook<Seat>::original)>(original);
            }) : SlotResult{};
        const bool ok = result.installed;
        if (ok) ++installed;
        if (result.restoreError)
            SKSE::log::error("[compat-attach] index={} restore_failed error={}", index, result.restoreError);
        const auto readable = slot % alignof(std::uintptr_t) == 0 && ImagePage(slot, base, sizeof(std::uintptr_t), readablePage);
        const auto callback = ok ? originals[index] : readable ? *reinterpret_cast<const std::uintptr_t*>(slot) : 0;
        SKSE::log::info("[compat-seat] index={} slot_rva={:#x} native_rva={:#x} callback={} state={} reason={} protect={:#x} error={}",
            index, site.slot, site.target, callback ? CaptureAddress(callback) : "unavailable",
            ok ? "active" : original ? "attach_failed" : "validation_failed", result.reason, result.protection, result.error);
    };
    install.template operator()<SettlementSeat::characterHealth, ObserveHealthDamage>();
    install.template operator()<SettlementSeat::playerHealth, ObserveHealthDamage>();
    install.template operator()<SettlementSeat::characterValue, ObserveValueChange>();
    install.template operator()<SettlementSeat::playerValue, ObserveValueChange>();
    install.template operator()<SettlementSeat::valueEffect, ObserveEffectChange>();
    install.template operator()<SettlementSeat::dualValueEffect, ObserveEffectChange>();
    install.template operator()<SettlementSeat::peakValueEffect, ObserveEffectChange>();
    install.template operator()<SettlementSeat::absorbEffect, ObserveEffectChange>();
    install.template operator()<SettlementSeat::accumulatingEffect, ObserveEffectChange>();
    install.template operator()<SettlementSeat::targetEffect, ObserveEffectChange>();
    install.template operator()<SettlementSeat::conditionsEffect, ObserveEffectChange>();
    if (installed) {
        const bool se = audit->version.minor() == 5;
        const auto reportCall = [&](std::string_view feature, std::uintptr_t rva, std::uintptr_t expected) {
            const auto addr = base + rva;
            CallBlock block{};
            const auto aligned = addr - addr % callBlockSize;
            if (ImagePage(aligned, base, callBlockSize, executablePage))
                std::memcpy(block.data(), reinterpret_cast<const void*>(aligned), callBlockSize);
            const auto target = RelativeCallTarget(block, addr);
            SKSE::log::info("[compat-call] feature={} rva={:#x} expected={:#x} owner={} bytes={}",
                feature, rva, expected, target ? CaptureAddress(*target) : "no_rel32", CodeWindow(base, rva, 10));
        };
        reportCall("contact", se ? 0x627409 : audit->calls.hitHandler + 0xfa, audit->calls.contactTarget);
        reportCall("physical", audit->calls.hitHandler + (se ? 0x397 : 0x4a7), audit->calls.physicalTarget);
        reportCall("health_write", audit->calls.healthSetup + 17, audit->calls.healthTarget);
        hitDataReady = InstallContact(base, audit->calls);
        const auto bound = InstallPhysicalWrite(base, audit->calls);
        SKSE::log::info("{}", Locales().Get(bound ? "log.hit.bound" : "log.hit.unbound"));
        SKSE::log::info("{}", Locales().Get(hitDataReady ? "log.hit.active" : "log.hit.unavailable"));
        SKSE::log::info("{}", Locales().Get(regenReturnAddress ? "log.regen.active" : "log.regen.unavailable"));
        SKSE::log::info("{}", Locales().Format("log.cast.resources", {
            std::to_string(static_cast<unsigned>(spellResourceCallers.cast != 0) +
                static_cast<unsigned>(spellResourceCallers.concentration != 0) +
                static_cast<unsigned>(spellResourceCallers.refund != 0))}));
        SKSE::log::info("{}", Locales().Format("log.resource_calls.extra", {
            std::to_string(static_cast<unsigned>(extraResourceCallers.spellAbsorption != 0) +
                static_cast<unsigned>(extraResourceCallers.sprint != 0) + static_cast<unsigned>(extraResourceCallers.attack != 0))}));
        healthWriteReady = InstallHealthWrite(base, audit->calls);
        SKSE::log::info("[compat-result] seats={}/{} contact={} physical={} health_write={} regen={} regen_stamina={} cast={} concentration={} refund={} absorption={} sprint={} attack={} block_cost={}",
            installed, captureSeatCount, hitDataReady, bound, healthWriteReady, regenReturnAddress != 0,
            regenReturnAddress && (!sharedRegenWriter || regenParents[2]),
            spellResourceCallers.cast != 0, spellResourceCallers.concentration != 0, spellResourceCallers.refund != 0,
            extraResourceCallers.spellAbsorption != 0, extraResourceCallers.sprint != 0, extraResourceCallers.attack != 0, extraResourceCallers.block != 0);
        if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
            events->AddEventSink<RE::TESDeathEvent>(&deathEvents);
            events->AddEventSink<RE::TESFormDeleteEvent>(&deletedForms);
            events->AddEventSink<RE::TESHitEvent>(&hitEvents);
            events->AddEventSink<RE::TESMagicEffectApplyEvent>(&effectApplications);
            events->AddEventSink<RE::TESActiveEffectApplyRemoveEvent>(&effectLifetimes);
        }
        if (auto* events = SKSE::GetActionEventSource()) events->AddEventSink(&attackAttempts);
        if (auto* events = SKSE::GetModCallbackEventSource()) events->AddEventSink(&followerEvents);
    }
    return installed;
}

bool captureAttempted{};

void StartCapture()
{
    if (captureAttempted) return;
    captureAttempted = true;
    // Never install process-lifetime hooks without a way to drain their output.
    if (!PreparePolling()) { captureAttempted = false; return; }
    try {
        queue.reserve(captureCapacity);
        drainBuffer.reserve(captureCapacity);
    } catch (const std::bad_alloc&) {
        captureAttempted = false;
        SKSE::log::error("{}", Locales().Get("log.capture.buffer_failed"));
        return;
    }
    captureSeats = InstallCapture();
    captureReady = captureSeats != 0;
    if (!hudReady) SKSE::log::warn("{}", Locales().Get("log.hud.framework_missing"));
    SKSE::log::info("{}", Locales().Format("log.hud.status", {
        Locales().Get(hudReady ? "log.flag.yes" : "log.flag.no"),
        Locales().Get(captureReady ? "log.flag.yes" : "log.flag.no")}));
    SKSE::log::info("{}", Locales().Format("log.capture.seats_active", {
        std::to_string(captureSeats), std::to_string(captureSeatCount)}));
    if (captureReady) SKSE::log::info("{}", Locales().Get(healthWriteReady ?
        "log.capture.health_write_active" : "log.capture.health_write_unavailable"));
    if (captureReady) {
        IndexForms();
        if (const auto dir = SKSE::log::log_directory()) {
            const auto name = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(
                std::chrono::system_clock::now().time_since_epoch().count());
            SKSE::log::info("[resource-clock] session={} t={} uptime_ms={}", name, Now(), GetTickCount64());
            const auto sessions = *dir / "SkyrimPartyMeter";
            std::error_code error;
            std::filesystem::create_directories(sessions, error);
            if (!error) archive = ArchiveWorker::Start(sessions / battleArchiveName, name);
        }
        Record({{"type", "header"}, {"schema", 1}, {"runtime", REL::Module::get().version().string()},
            {"capture_seats", captureSeats}, {"expected_capture_seats", captureSeatCount}, {"native_health_write", healthWriteReady},
            {"native_hit_data", hitDataReady}, {"native_regeneration", regenReturnAddress != 0}});
        meter.NoteCaptureStatus(captureSeats, captureSeatCount, healthWriteReady);
        if (!archive) SKSE::log::warn("{}", Locales().Get("log.archive.write_failed"));
        else CollectArchive();
    }
}

void Message(SKSE::MessagingInterface::Message* message)
{
    std::scoped_lock guard(meterMutex);
    switch (message->type) {
    case SKSE::MessagingInterface::kDataLoaded:
        RegisterMenu();
        break;
    case SKSE::MessagingInterface::kSaveGame:
        if (tracking && captureReady && meter.Current()) {
            Drain();
            CollectArchive(true);
        }
        break;
    case SKSE::MessagingInterface::kPreLoadGame:
        tracking.store(false);
        if (pollTimer) SetThreadpoolTimer(pollTimer, nullptr, 0, 0);
        if (captureReady) {
            Drain();
            Record({{"type", "boundary"}, {"t", Now()}, {"reason", "load_game"}});
            CollectArchive(true);
        }
        lastArea = 0;
        lastSnapshot = 0;
        evidence.Clear();
        ClearMeleeWatches();
        firstSample = true;
        break;
    case SKSE::MessagingInterface::kNewGame:
    case SKSE::MessagingInterface::kPostLoadGame:
        if (message->type == SKSE::MessagingInterface::kPostLoadGame && !message->data) break;
        // MFD's DataLoaded callback has completed by the time a save starts.
        RegisterMenu();
        StartCapture();
        if (captureReady && message->type == SKSE::MessagingInterface::kNewGame) {
            tracking.store(false);
            {
                std::scoped_lock lock(queueMutex);
                queue.clear();
                dropped = 0;
            }
            evidence.Clear();
            ClearMeleeWatches();
            lastArea = 0;
            lastSnapshot = 0;
            firstSample = true;
            Record({{"type", "boundary"}, {"t", Now()}, {"reason", "new_game"}});
            CollectArchive(true);
        }
        hudSnapshot.store(std::make_shared<const HudSnapshot>(CaptureHudSnapshot(meter, captureSeats, healthWriteReady)),
            std::memory_order_release);
        returnedToTitle.store(false);
        desktopRequested.store(false);
        {
            std::scoped_lock lock(exitMutex);
            desktopCommitted = false;
        }
        menuCheckpoint.store(false);
        tracking.store(true, std::memory_order_release);
        if (!StartPolling()) tracking.store(false, std::memory_order_release);
        break;
    default:
        break;
    }
}
}

constexpr REL::Version meterPluginVersion{PARTY_METER_VERSION};

SKSE_PLUGIN_VERSION = [] {
    SKSE::PluginVersionData metadata{};
    metadata.PluginName("SkyrimPartyMeter");
    metadata.PluginVersion(meterPluginVersion);
    // The loader skips CompatibleVersions when a version-independence flag
    // is set. This plugin audits specific executables on both sides of 1.6.629.
    metadata.versionIndependenceEx = 0;
    metadata.CompatibleVersions(auditedVersions);
    return metadata;
}();

SKSE_PLUGIN_QUERY(const SKSE::QueryInterface* skse, SKSE::PluginInfo* info)
{
    info->infoVersion = SKSE::PluginInfo::kVersion;
    info->name = "SkyrimPartyMeter";
    info->version = meterPluginVersion.pack();
    return !skse->IsEditor() && AuditFor(skse->RuntimeVersion());
}

SKSE_PLUGIN_LOAD(const SKSE::LoadInterface* skse)
{
    const auto runtime = skse->RuntimeVersion();
    if (!AuditFor(runtime)) return false;
    std::filesystem::path executableFolder;
    std::array<wchar_t, 32768> executable{};
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) return false;
    executableFolder = std::filesystem::path(executable.data()).parent_path();
    const auto dir = SKSE::log::log_directory();
    char displayLanguage[LOCALE_NAME_MAX_LENGTH]{};
    const auto displayLocale = MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT);
    const bool haveLanguage = GetLocaleInfoA(displayLocale, LOCALE_SNAME, displayLanguage, LOCALE_NAME_MAX_LENGTH) > 0;
    Locales().Configure(haveLanguage ? displayLanguage : "en",
        executableFolder / L"Data/SKSE/Plugins/SkyrimPartyMeter/locales",
        dir ? *dir / "SkyrimPartyMeter" / "settings.json" : std::filesystem::path{});
    bindingPluginsFolder = executableFolder / L"Data/SKSE/Plugins";
    ConfigureOverlay(dir ? *dir / "SkyrimPartyMeter" : std::filesystem::path{}, RequestBindingCheck);
    if (dir) {
        auto file = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "SkyrimPartyMeter.log").string(), true);
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("SkyrimPartyMeter", file));
        spdlog::flush_on(spdlog::level::info);
    }
    SKSE::log::info("[compat-runtime] meter={} runtime={} skse_packed={:#x}", PARTY_METER_BUILD_LABEL, runtime.string("."), skse->SKSEVersion());
    compatibilitySamples = runtime.minor() == 5 || runtime.minor() == 6;
    const auto addressLibraryName = (runtime >= REL::Version{1, 6, 0, 0} ? "versionlib-" : "version-") +
        runtime.string() + ".bin";
    std::error_code error;
    if (!std::filesystem::is_regular_file(executableFolder / L"Data/SKSE/Plugins" / addressLibraryName, error)) {
        SKSE::log::error("{}", Locales().Format("log.capture.address_library_missing", {addressLibraryName}));
        return false;
    }
    fieldProbeEnabled = dir && std::filesystem::is_regular_file(
        executableFolder / L"Data/SKSE/Plugins/SkyrimPartyMeter/FieldProbe.enabled", error);
    if (fieldProbeEnabled) vmClockAudit.Configure(runtime);
    if (fieldProbeEnabled) SKSE::log::info("[field-gap] enabled limit={} max_interval_ms=2000",HealthGapProbe::limit);
    resourceProbeEnabled = dir && std::filesystem::is_regular_file(
        executableFolder / L"Data/SKSE/Plugins/SkyrimPartyMeter/ResourceWriteProbe.enabled", error);
    externalResourceFile = executableFolder / L"Data/SKSE/Plugins/SkyrimPartyMeter/resource-write-sources.json";
    if (resourceProbeEnabled) {
        SKSE::log::info("[resource-write-probe] enabled t={} uptime_ms={} max_samples={} summary_interval_ms={}",
            Now(), GetTickCount64(), ResourceWriteProbe::sampleLimit, resourceProbeWindow);
    }
    SKSE::Init(skse, SKSE::InitInfo{.log = false, .trampoline = true, .trampolineSize = 64u});
    const auto* messaging = SKSE::GetMessagingInterface();
    return SKSE::GetTaskInterface() && messaging && messaging->RegisterListener(Message);
}
