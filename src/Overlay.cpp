#include "Overlay.h"
#include "BindingIndex.h"
#include "CaptureChain.h"
#include "DetailFilter.h"
#include "HudInput.h"
#include "HudSnapshot.h"
#include "JournalHistory.h"
#include "Localization.h"
#include "Meter.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <ranges>
#include <string_view>

namespace party {
namespace {
struct Vec2 { float x{}, y{}; };
struct DrawList;
struct SizeData;

// The Menu Framework DLL owns ImGui and its backend. These are its exported
// C entry points and the two public fields of SDK WindowInterface.
struct Window {
    std::atomic_bool IsOpen, BlockUserInput;
};
using DrawCallback = void (__stdcall*)();

#define MENU_EXPORTS(X) \
    X(Window*, addWindow, AddWindow, DrawCallback) \
    X(Window*, mainWindow, GetMainWindow) \
    X(void, addPage, AddSectionItem, const char*, DrawCallback) \
    X(bool, blocking, IsAnyBlockingWindowOpened) \
    X(bool, begin, igBegin, const char*, bool*, int) \
    X(void, end, igEnd) \
    X(void, nextPosition, igSetNextWindowPos, Vec2, int, Vec2) \
    X(void, nextSize, igSetNextWindowSize, Vec2, int) \
    X(void, constrainSize, igSetNextWindowSizeConstraints, Vec2, Vec2, void (*)(SizeData*), void*) \
    X(void, getPosition, igGetWindowPos, Vec2*) \
    X(void, getSize, igGetWindowSize, Vec2*) \
    X(void, opacity, igSetNextWindowBgAlpha, float) \
    X(bool, mouseDown, igIsMouseDown_Nil, int) \
    X(void, text, igTextUnformatted, const char*, const char*) \
    X(void, pushWrap, igPushTextWrapPos, float) \
    X(void, popWrap, igPopTextWrapPos) \
    X(void, separator, igSeparator) \
    X(void, sameLine, igSameLine, float, float) \
    X(bool, button, igButton, const char*, Vec2) \
    X(bool, checkbox, igCheckbox, const char*, bool*) \
    X(bool, slider, igSliderFloat, const char*, float*, float, float, const char*, int) \
    X(bool, combo, igBeginCombo, const char*, const char*, int) \
    X(void, endCombo, igEndCombo) \
    X(bool, select, igSelectable_Bool, const char*, bool, int, Vec2) \
    X(bool, tree, igTreeNode_Str, const char*) \
    X(void, treePop, igTreePop) \
    X(bool, table, igBeginTable, const char*, int, int, Vec2, float) \
    X(void, endTable, igEndTable) \
    X(void, columnSetup, igTableSetupColumn, const char*, int, float, unsigned) \
    X(void, tableHeaders, igTableHeadersRow) \
    X(void, nextRow, igTableNextRow, int, float) \
    X(bool, nextColumn, igTableNextColumn) \
    X(void, bar, igProgressBar, float, Vec2, const char*) \
    X(bool, hovered, igIsItemHovered, int) \
    X(bool, beginTooltip, igBeginTooltip) \
    X(void, endTooltip, igEndTooltip) \
    X(float, fontSize, igGetFontSize) \
    X(void, fontScale, igSetWindowFontScale, float) \
    X(void, styleFloat, igPushStyleVar_Float, int, float) \
    X(void, styleVec, igPushStyleVar_Vec2, int, Vec2) \
    X(void, popStyle, igPopStyleVar, int) \
    X(void, styleColor, igPushStyleColor_U32, int, unsigned) \
    X(void, popColor, igPopStyleColor, int) \
    X(void, available, igGetContentRegionAvail, Vec2*) \
    X(void, cursor, igGetCursorScreenPos, Vec2*) \
    X(void, mousePosition, igGetMousePos, Vec2*) \
    X(bool, invisible, igInvisibleButton, const char*, Vec2, int) \
    X(bool, itemActive, igIsItemActive) \
    X(void, dummy, igDummy, Vec2) \
    X(DrawList*, drawList, igGetWindowDrawList) \
    X(void, textSize, igCalcTextSize, Vec2*, const char*, const char*, bool, float) \
    X(void, rectangle, ImDrawList_AddRectFilled, DrawList*, Vec2, Vec2, unsigned, float, int) \
    X(void, paintText, ImDrawList_AddText_Vec2, DrawList*, Vec2, unsigned, const char*, const char*)

struct MenuApi {
#define DECLARE(result, member, symbol, ...) result (*member)(__VA_ARGS__){};
    MENU_EXPORTS(DECLARE)
#undef DECLARE
    int (*frameCount)(){};
    bool Bind()
    {
        const auto module = GetModuleHandleW(L"SKSEMenuFramework.dll");
        if (!module) return false;
#define BIND(result, member, symbol, ...) \
        member = reinterpret_cast<decltype(member)>(GetProcAddress(module, #symbol)); \
        if (!member) return false;
        frameCount = reinterpret_cast<decltype(frameCount)>(GetProcAddress(module, "igGetFrameCount"));
        MENU_EXPORTS(BIND)
#undef BIND
        return true;
    }
} ui;
#undef MENU_EXPORTS
Window* overlay{};

constexpr int noResize = 1 << 1, noMove = 1 << 2, noCollapse = 1 << 5, noSavedSettings = 1 << 8;
constexpr int noMouse = 1 << 9, noFocusOnAppearing = 1 << 12, noNavInputs = 1 << 16, noNavFocus = 1 << 17;
constexpr int noInput = noMouse | noNavInputs | noNavFocus;
constexpr int noTitle = 1 << 0, noScrollbar = 1 << 3, noScrollWithMouse = 1 << 4;
constexpr int rowBackground = 1 << 6, stretchProportional = 3 << 13, widthStretch = 1 << 3;
constexpr int condAlways = 1 << 0;

constexpr std::array modes{"hud.tab.damage", "hud.tab.taken", "hud.tab.healing", "hud.tab.received", "hud.tab.resources"};
constexpr std::array metricNames{"menu.metric.damage", "menu.metric.taken", "menu.metric.healing", "menu.metric.received", "menu.metric.resources"};
constexpr std::array partySummaries{"hud.summary.damage", "hud.summary.taken", "hud.summary.healing",
    "hud.summary.received", "hud.summary.resources"};
constexpr std::array prefixes{"damage/", "taken/", "healing/", "received/", ""};
constexpr std::array totals{"hud.column.damage.total", "hud.column.taken.total", "hud.column.healing.total",
    "hud.column.received.total", "hud.column.resources.total"};
constexpr std::array peaks{"hud.column.damage.max", "hud.column.taken.max", "hud.column.healing.max", "hud.column.received.max",
    "menu.resource_breakdown"};
constexpr Vec2 defaultPosition{26, 140}, defaultSize{520, 247};
constexpr float minScale = 0.75F, maxScale = 2.0F;

struct Preferences {
    Vec2 position{defaultPosition}, size{defaultSize};
    bool shown{true};
    unsigned key{7}, modifier{}, defaultMode{};
    float alpha{0.94F};
    float scale{1.F};
    ArchiveLimits archive;
} preferences;
std::filesystem::path preferenceFile;
bool dirtyLayout{}, resetLayout{true}, saveFailed{}, livePrevious{}, dragging{};
Vec2 dragOffset{};
unsigned liveMode{};
Id liveMember{};
HudKeyGesture hudKey;
std::atomic_bool cancelHudKey{};
enum class HudPage { ranking, member, enemies };
HudPage hudPage{};
std::size_t hudPageIndex{};
unsigned hudFightId{};
Time hudFightStart{};

bool KeyDown(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }

bool GameHasFocus()
{
    DWORD process{};
    GetWindowThreadProcessId(GetForegroundWindow(), &process);
    return process == GetCurrentProcessId();
}

void ShowHudPage(HudPage page, Id member = 0)
{
    hudPage = page;
    liveMember = member;
    hudPageIndex = 0;
}

JournalHistory sessions;
bool listed{}, scanFailed{};
std::filesystem::path selectedJournal;
unsigned selectedFight{}, browserMode{};
Id browserMember{};
std::size_t eventPage{};
struct EventIndex {
    std::size_t size{};
    std::array<std::uint64_t, 2> edges{};
    std::vector<std::size_t> rows;
    double total{};
};

struct BrowserBreakdown {
    unsigned fight{}, mode{};
    Time start{};
    Id member{};
    std::string skill;
    std::optional<Id> actor;
    std::size_t page{};
    EventIndex filtered, raw;

    void ClearFilters()
    {
        skill.clear();
        actor.reset();
        page = 0;
        filtered = {};
    }
} browserBreakdown;
struct DetailLoad {
    std::filesystem::path database;
    std::string session;
    unsigned fight{};
    std::size_t page{};
    std::optional<ArchivedDetail> data;
    std::atomic_bool ready{};
};
std::shared_ptr<DetailLoad> detailLoad;
unsigned unavailableDetail{};

void CALLBACK LoadArchivedDetail(PTP_CALLBACK_INSTANCE, void* context)
{
    std::unique_ptr<std::shared_ptr<DetailLoad>> request(static_cast<std::shared_ptr<DetailLoad>*>(context));
    auto& load = **request;
    try { load.data = BattleArchive(load.database).Detail(load.session, load.fight, load.page); }
    catch (const std::exception&) {}
    load.ready.store(true, std::memory_order_release);
}

const char* T(std::string_view key) { return Locales().Get(key).c_str(); }

std::string Label(std::string_view key)
{
    return Locales().Get(key) + "###" + std::string(key);
}

void Text(std::string_view line)
{
    if (!line.empty()) ui.text(line.data(), line.data() + line.size());
}

std::string Number(double amount)
{
    const char* unit{};
    if (std::abs(amount) >= 1000000) {
        unit = "number.millions";
        amount /= 1000000;
    } else if (std::abs(amount) >= 10000) {
        unit = "number.thousands";
        amount /= 1000;
    }
    char buffer[48]{};
    std::snprintf(buffer, sizeof(buffer), amount != 0.0 && std::abs(amount) < 0.1 ? "%.3f" : "%.1f", amount);
    return unit ? Locales().Format(unit, {buffer}) : std::string{buffer};
}

std::string Percent(double numerator, double denominator)
{
    if (denominator <= 0) return T("detail.no_data");
    return Locales().Format("number.percent", {Number(100 * numerator / denominator)});
}

std::string SkillCount(const Skill& skill)
{
    return Locales().Format(skill.OnlyTicks() ? "detail.tick_count" : "detail.event_count",
        {std::to_string(skill.Count())});
}

std::string Average(const Skill& skill)
{
    return skill.Count() ? Number(skill.total / skill.Count()) : T("detail.no_data");
}

std::string Minimum(const Skill& skill)
{
    return skill.minimum ? Number(*skill.minimum) : T("detail.no_data");
}

std::string UnarmedAccuracy(const Member& member)
{
    const auto count = [&](const char* key) {
        const auto it = member.melee.find(key);
        return it == member.melee.end() ? 0u : it->second;
    };
    const auto misses = count("miss");
    const auto resolved = count("resolved_releases");
    if (!resolved || misses > resolved)
        return misses ? Locales().Format("detail.unarmed_misses", {std::to_string(misses)}) : std::string{};
    return Locales().Format("detail.unarmed_accuracy", {Percent(resolved - misses, resolved),
        std::to_string(resolved - misses), std::to_string(resolved), std::to_string(misses)});
}

std::string ActorName(const Actor& actor)
{
    return actor.name.empty() ? Locales().Format("combat.actor.unnamed", {std::to_string(actor.id)}) : actor.name;
}

constexpr std::array modifierNames{"menu.key.none", "menu.key.ctrl", "menu.key.shift", "menu.key.ctrl_shift"};

std::string FunctionKey(unsigned key)
{
    if (!key) return T("menu.key.disabled");
    if (key > 12) return std::string(1, static_cast<char>(key));
    return Locales().Format("menu.hotkey.function", {std::to_string(key)});
}

std::string Hotkey(unsigned key)
{
    const auto name = FunctionKey(key);
    return preferences.modifier ? Locales().Format("menu.key.chord", {T(modifierNames[preferences.modifier]), name}) : name;
}

double Metric(const Member& member, unsigned mode)
{
    switch (mode) {
    case 0: return member.damage;
    case 1: return member.taken;
    case 2: return member.healing;
    case 3: return member.received;
    default:
        double total = 0;
        for (const auto& [key, value] : member.resources) total += value;
        return total;
    }
}

std::string ResourceLabel(const std::string& key)
{
    const auto first = key.find('/');
    const auto last = key.rfind('/');
    if (first == last || last == std::string::npos) return key;
    const auto av = T("resource.av." + key.substr(0, first));
    const auto direction = key.substr(first + 1, last - first - 1);
    if (direction == "outgoing") return Locales().Format("resource.damage_dealt", {av});
    return Locales().Format("hud.resource.description", {
        av,
        T("resource.direction." + direction),
        T("resource.cause." + key.substr(last + 1))});
}

std::array<double, 3> ResourceTotals(const Member& member)
{
    std::array<double, 3> amounts{};
    for (const auto& [key, value] : member.resources) {
        const auto index = key.starts_with("health/") ? 0 : key.starts_with("magicka/") ? 1 : 2;
        amounts[index] += value;
    }
    return amounts;
}

std::string ResourceValues(const Member& member)
{
    const auto amounts = ResourceTotals(member);
    return Locales().Format("menu.resource.values", {Number(amounts[0]), Number(amounts[1]), Number(amounts[2])});
}

const Skill* LargestSkill(const Member& member, unsigned mode)
{
    const Skill* largest{};
    for (const auto& [key, skill] : member.skills) {
        if (key.starts_with(prefixes[mode]) && skill.maximum > (largest ? largest->maximum : 0)) largest = &skill;
    }
    return largest;
}

std::string SkillName(const Skill& skill)
{
    return Locales().Resolve(skill.nameText, skill.name);
}

std::string MaximumName(const Skill& skill)
{
    const auto name = Locales().Resolve(skill.maximumNameText, skill.maximumName);
    return name.empty() ? SkillName(skill) : name;
}

void SavePreferences()
{
    if (preferenceFile.empty()) return;
    std::error_code error;
    std::filesystem::create_directories(preferenceFile.parent_path(), error);
    saveFailed = true;
    if (error) return;
    auto staged = preferenceFile;
    staged += ".tmp";
    std::ofstream file(staged, std::ios::binary);
    file << Json{{"shown", preferences.shown}, {"hotkey", preferences.key}, {"modifier", preferences.modifier}, {"default_mode", preferences.defaultMode},
        {"opacity", preferences.alpha}, {"scale", preferences.scale},
        {"position", {preferences.position.x, preferences.position.y}},
        {"size", {preferences.size.x, preferences.size.y}}, {"archive_summaries", preferences.archive.summaries},
        {"archive_detailed", preferences.archive.detailed}}.dump(2) << '\n';
    file.close();
    if (!file) return;
    std::filesystem::rename(staged, preferenceFile, error);
    saveFailed = !!error;
}

void SetVisible(bool visible)
{
    preferences.shown = visible;
    if (!visible) CancelOverlayInput();
    if (overlay) overlay->IsOpen.store(visible);
}

void ViewPicker(std::string_view key, unsigned& mode)
{
    if (!ui.combo(Label(key).c_str(), T(metricNames[mode]), 0)) return;
    for (unsigned i = 0; i < modes.size(); ++i) {
        if (ui.select(Label(metricNames[i]).c_str(), mode == i, 0, {})) mode = i;
    }
    ui.endCombo();
}

void FightRows(const Encounter& fight, unsigned mode, bool interactive, Id& selected)
{
    std::vector<const Member*> ranked;
    for (const auto& [id, member] : fight.members) ranked.push_back(&member);
    std::ranges::stable_sort(ranked, std::greater{}, [mode](const Member* member) { return Metric(*member, mode); });
    const auto top = ranked.empty() ? 0.0 : Metric(*ranked.front(), mode);
    const auto seconds = fight.RateSeconds(mode == 2);
    const char* rateKey = mode == 0 ? "hud.column.damage.rate" : mode == 2 ? "hud.column.healing.rate" : nullptr;
    if (!ui.table("##ranking", 3, rowBackground | stretchProportional, {}, 0)) return;
    ui.columnSetup(T("hud.column.member"), widthStretch, 1.15F, 0);
    ui.columnSetup(T(totals[mode]), widthStretch, 1.2F, 0);
    ui.columnSetup(T(peaks[mode]), widthStretch, 1.35F, 0);
    ui.tableHeaders();
    for (const auto* member : ranked) {
        const auto actor = ActorName(member->actor);
        const auto value = Metric(*member, mode);
        ui.nextRow(0, 0);
        ui.nextColumn();
        if (interactive) {
            const auto label = actor + "###actor" + std::to_string(member->actor.id);
            if (ui.select(label.c_str(), selected == member->actor.id, 0, {})) {
                selected = selected == member->actor.id ? 0 : member->actor.id;
                eventPage = 0;
            }
        } else Text(actor);
        ui.nextColumn();
        const auto total = Number(value);
        const auto bar = rateKey && seconds > 0 ? Locales().Format("menu.metric.rate", {total, Number(value / seconds), T(rateKey)}) : total;
        ui.bar(top > 0 ? static_cast<float>(value / top) : 0, {-FLT_MIN, 0}, bar.c_str());
        ui.nextColumn();
        if (mode == 4) Text(ResourceValues(*member));
        else if (const auto* max = LargestSkill(*member, mode)) {
            const auto label = MaximumName(*max);
            Text(Locales().Format("menu.maximum.row", {Number(max->maximum), label}));
            if (interactive && ui.hovered(0) && ui.beginTooltip()) {
                Text(label);
                ui.endTooltip();
            }
        }
    }
    ui.endTable();
}

std::string Reference(Id id)
{
    if (!id) return T("menu.event.unknown_id");
    char text[12]{};
    std::snprintf(text, sizeof(text), "%08X", id);
    return text;
}

template<class Match>
void RefreshEventIndex(EventIndex& index, const Encounter& fight, Match match)
{
    if (fight.events.empty()) {
        index = {};
        return;
    }
    const std::array edges{fight.events.front().value("seq", std::uint64_t{}),
        fight.events.back().value("seq", std::uint64_t{})};
    if (index.size == fight.events.size() && index.edges == edges) return;
    const bool appended = index.size && index.size < fight.events.size() && index.edges[0] == edges[0] &&
        fight.events[index.size - 1].value("seq", std::uint64_t{}) == index.edges[1];
    const auto start = appended ? index.size : 0;
    if (!appended) {
        index.rows.clear();
        index.total = 0;
    }
    index.size = fight.events.size();
    index.edges = edges;
    for (auto i = start; i < fight.events.size(); ++i) {
        const auto& record = fight.events[i];
        if (!match(record)) continue;
        index.rows.push_back(i);
        index.total += std::abs(record.value("delta", 0.0));
    }
}

std::pair<std::size_t, std::size_t> EventPage(std::size_t count, std::size_t& page)
{
    constexpr std::size_t perPage = 24;
    const auto pages = std::max<std::size_t>(1, (count + perPage - 1) / perPage);
    page = std::min(page, pages - 1);
    if (pages > 1) {
        if (page > 0) {
            if (ui.button(Label("menu.page.previous").c_str(), {})) --page;
            ui.sameLine(0, -1);
        }
        if (page + 1 < pages) {
            if (ui.button(Label("menu.page.next").c_str(), {})) ++page;
            ui.sameLine(0, -1);
        }
        Text(Locales().Format("menu.page.count", {std::to_string(page + 1), std::to_string(pages)}));
    }
    return {page * perPage, std::min(count, (page + 1) * perPage)};
}

void SettlementRows(const Encounter& fight, Id member)
{
    if (fight.events.empty()) return;
    if (!ui.tree(Label("menu.detail.raw").c_str())) return;
    auto& index = browserBreakdown.raw;
    RefreshEventIndex(index, fight, [member](const Json& record) {
        return record.value("credit_source", 0u) == member || record.value("credit_target", 0u) == member;
    });
    const auto [first, last] = EventPage(index.rows.size(), eventPage);
    for (auto i = first; i < last; ++i) {
        const auto& record = fight.events[index.rows[i]];
        const auto name = Locales().Resolve(record.value("skill_text", Json{}), record.value("skill", std::string{}));
        const auto av = record.value("av", std::string{});
        const auto delta = Locales().Format("menu.event.delta_label",
            {T("resource.av." + av), Number(record.value("delta", 0.0))});
        const auto seq = record.value("seq", std::uint64_t{});
        const auto title = record.value("type",std::string{}) == "contact" ?
            Locales().Format("detail.contact.event",{std::to_string(seq), Reference(record.value("source",0u)), Reference(record.value("target",0u))}) :
            Locales().Format("hud.detail.event", {std::to_string(seq), delta,
            Reference(record.value("source", 0u)), Reference(record.value("target", 0u))});
        if (ui.tree((title + "###event" + std::to_string(seq)).c_str())) {
            Text(name);
            ui.pushWrap(0);
            Text(record.dump(-1, ' ', false, Json::error_handler_t::replace));
            ui.popWrap();
            ui.treePop();
        }
    }
    ui.treePop();
}

template<class NameOf>
void MemberBreakdown(const Encounter& fight, const Member& member, unsigned mode, bool detailAvailable, NameOf nameOf)
{
    auto& state = browserBreakdown;
    const auto& actors = mode == 0 ? member.damageByTarget : mode == 1 ? member.takenBySource :
        mode == 2 ? member.healingByTarget : member.receivedBySource;
    const auto total = Metric(member, mode);
    if (!actors.empty()) {
        const auto title = mode == 0 || mode == 2 ? "menu.breakdown.target" : "menu.breakdown.source";
        const auto selected = state.actor ? nameOf(*state.actor) : T("menu.breakdown.all_actors");
        if (ui.combo(Label(title).c_str(), selected.c_str(), 0)) {
            const auto pick = [&](std::optional<Id> actor, const std::string& label) {
                if (!ui.select(label.c_str(), state.actor == actor, 0, {})) return;
                state.actor = actor;
                state.page = 0;
                state.filtered = {};
            };
            pick(std::nullopt, Label("menu.breakdown.all_actors"));
            std::vector<Id> ranked;
            for (const auto& [id, value] : actors) ranked.push_back(id);
            std::ranges::stable_sort(ranked, std::greater{}, [&](Id id) { return actors.at(id); });
            for (auto id : ranked) {
                const auto name = id ? Locales().Format("menu.breakdown.named_ref", {nameOf(id), Reference(id)}) : nameOf(id);
                pick(id, name + " · " + Number(actors.at(id)) + "###counterpart" + std::to_string(id));
            }
            ui.endCombo();
        }
    }

    using SkillEntry = std::map<std::string, Skill>::value_type;
    std::vector<const SkillEntry*> skills;
    for (const auto& entry : member.skills) if (entry.first.starts_with(prefixes[mode])) skills.push_back(&entry);
    std::ranges::stable_sort(skills, std::greater{}, [](const SkillEntry* entry) { return entry->second.total; });
    const bool damage = mode < 2;
    if (!skills.empty() && ui.table("##member-skills", damage ? 8 : 7, rowBackground | stretchProportional, {}, 0)) {
        ui.columnSetup(T("menu.breakdown.skills"), widthStretch, 2.6F, 0);
        for (auto key : {"menu.breakdown.total", "menu.breakdown.share", "menu.breakdown.count",
                 "menu.breakdown.average", "menu.breakdown.minimum", "menu.breakdown.maximum"})
            ui.columnSetup(T(key), widthStretch, 1.0F, 0);
        if (damage) ui.columnSetup(T("menu.breakdown.crit"), widthStretch, 1.1F, 0);
        ui.tableHeaders();
        for (const auto* entry : skills) {
            const auto& [key, skill] = *entry;
            ui.nextRow(0, 0);
            ui.nextColumn();
            const auto label = SkillName(skill) + "###breakdown-skill" + key;
            if (ui.select(label.c_str(), state.skill == key, 0, {})) {
                state.skill = state.skill == key ? std::string{} : key;
                state.page = 0;
                state.filtered = {};
            }
            ui.nextColumn();
            Text(Number(skill.total));
            ui.nextColumn();
            Text(Percent(skill.total, total));
            ui.nextColumn();
            Text(SkillCount(skill));
            ui.nextColumn();
            Text(Average(skill));
            ui.nextColumn();
            Text(Minimum(skill));
            ui.nextColumn();
            Text(Number(skill.maximum));
            if (ui.hovered(0) && ui.beginTooltip()) {
                Text(MaximumName(skill));
                ui.endTooltip();
            }
            if (damage) {
                ui.nextColumn();
                Text(Percent(skill.criticalHits, skill.physicalHits));
            }
        }
        ui.endTable();
    }
    if (skills.empty() && actors.empty()) {
        Text(T("menu.breakdown.empty"));
        return;
    }
    if (state.skill.empty() && !state.actor) {
        if (!fight.events.empty() || detailAvailable) Text(T("menu.breakdown.pick"));
        else Text(T("menu.breakdown.no_detail"));
        return;
    }
    if (ui.button(Label("menu.breakdown.clear").c_str(), {})) {
        state.ClearFilters();
        return;
    }
    std::string_view legacyName;
    if (const auto it = member.skills.find(state.skill); it != member.skills.end()) {
        const auto& skill = it->second;
        Text(Locales().Format("menu.breakdown.peak", {MaximumName(skill), Number(skill.maximum)}));
        if (skill.physicalHits) Text(Locales().Format("detail.skill_crit", {
            Number(100.0 * skill.criticalHits / skill.physicalHits), std::to_string(skill.criticalHits), std::to_string(skill.physicalHits)}));
        if (std::ranges::count_if(skills, [&](const SkillEntry* entry) { return entry->second.name == skill.name; }) == 1)
            legacyName = skill.name;
    }
    if (fight.events.empty()) {
        if (!detailAvailable) Text(T("menu.breakdown.no_detail"));
        return;
    }
    Text(T("menu.breakdown.evidence"));
    const auto key = state.skill.empty() ? std::string_view{} : std::string_view(state.skill).substr(std::string_view(prefixes[mode]).size());
    auto& index = state.filtered;
    RefreshEventIndex(index, fight, [&](const Json& record) {
        return MatchesDetail(record, member.actor.id, mode, state.actor, key, legacyName);
    });
    if (index.rows.empty()) {
        Text(T(detailAvailable && sessions.DetailPages() > 1 ?
            "menu.archive.segment_empty" : "menu.breakdown.no_matches"));
        return;
    }
    const auto seconds = [&](const Json& record) {
        return Number((std::max(fight.start, record.value("t", fight.start)) - fight.start) / 1000.0);
    };
    Text(Locales().Format(detailAvailable && sessions.DetailPages() > 1 ?
        "menu.archive.segment_matches" : "menu.breakdown.coverage", {std::to_string(index.rows.size()), Number(index.total), seconds(fight.events.front())}));
    const auto [first, last] = EventPage(index.rows.size(), state.page);
    for (auto i = first; i < last; ++i) {
        const auto& row = fight.events[index.rows[i]];
        const auto name = Locales().Resolve(row.value("skill_text", Json{}), row.value("skill", std::string{}));
        const auto title = Locales().Format("menu.breakdown.event", {seconds(row), name, nameOf(SettlementSource(row)),
            nameOf(row.value("target", 0u)), Number(std::abs(row.value("delta", 0.0)))});
        if (ui.tree((title + "###settlement" + std::to_string(row.value("seq", std::uint64_t{}))).c_str())) {
            ui.pushWrap(0);
            Text(row.dump(-1, ' ', false, Json::error_handler_t::replace));
            ui.popWrap();
            ui.treePop();
        }
    }
}

void MemberDetails(const Encounter& fight, Id selected, unsigned mode, bool detailAvailable)
{
    const auto found = fight.members.find(selected);
    if (found == fight.members.end()) return;
    const auto& member = found->second;
    if (browserBreakdown.fight != fight.id || browserBreakdown.start != fight.start ||
        browserBreakdown.member != selected || browserBreakdown.mode != mode) {
        browserBreakdown = {.fight = fight.id, .mode = mode, .start = fight.start, .member = selected};
        eventPage = 0;
    }
    ui.separator();
    Text(ActorName(member.actor));
    if (mode == 0) {
        if (member.contacts) {
            Text(Locales().Format("detail.contact.rate", {Number(100.0 * member.critical / member.contacts),
                std::to_string(member.critical), std::to_string(member.contacts), std::to_string(member.blocked),
                std::to_string(member.sneak)}));
        } else if (const auto bound = member.BoundDamageHits(); bound.hits) {
            Text(Locales().Format("detail.contact.bound_only", {Number(100.0 * bound.critical / bound.hits),
                std::to_string(bound.critical), std::to_string(bound.hits)}));
        } else {
            Text(T("detail.contact.empty"));
        }
        Text(UnarmedAccuracy(member));
        if (member.swings || member.releases)
            Text(Locales().Format("detail.attempts",{std::to_string(member.swings),std::to_string(member.releases)}));
        if (member.contacts) Text(Locales().Format("detail.mitigation",{Number(member.resistedPhysical),
            Number(member.resistedTyped),Number(member.reflected)}));
        if (member.activeSeconds) Text(Locales().Format("detail.active", {Number(member.damage / member.activeSeconds),
            std::to_string(member.activeSeconds), Number(member.peakSecond)}));
    }
    const auto nameOf = [&](Id id) {
        if (const auto it = fight.members.find(id); it != fight.members.end()) return ActorName(it->second.actor);
        if (const auto it = fight.enemies.find(id); it != fight.enemies.end()) return ActorName(it->second);
        if (const auto it = fight.otherActors.find(id); it != fight.otherActors.end()) return ActorName(it->second);
        return id ? Reference(id) : T("menu.event.unknown_id");
    };
    if (mode < 4) MemberBreakdown(fight, member, mode, detailAvailable, nameOf);
    if (mode == 0 && !member.timeline.empty() && ui.tree(Label("detail.timeline").c_str())) {
        for (const auto& [ms,value] : member.timeline) {
            const auto start = std::max(fight.start,ms) - fight.start;
            Text(Locales().Format("detail.bin",{Number(start / 1000.0),
                Number((ms + 5000 - fight.start) / 1000.0),Number(value)}));
        }
        ui.treePop();
    }
    if (!fight.unknownEnemyDamage.empty() && ui.tree(Label("detail.enemy_unknown").c_str())) {
        for (const auto& [id,value] : fight.unknownEnemyDamage) Text(nameOf(id) + " · " + Number(value));
        ui.treePop();
    }
    if (!fight.deaths.empty() && ui.tree(Label("detail.deaths").c_str())) {
        for (const auto& death : fight.deaths) {
            Text(Locales().Format("detail.death",{Number((death.at("t").get<Time>()-fight.start)/1000.0),
                nameOf(death.at("target")), nameOf(death.value("source",0u))}));
            for (const auto& event : death.at("recent"))
                Text(Locales().Format("detail.recap",{Number((event.at("t").get<double>()-death.at("t").get<double>())/1000),
                    nameOf(event.at("source")),Locales().Resolve(event.at("skill_text"),event.at("skill").get<std::string>()),
                    Number(event.at("delta"))}));
        }
        ui.treePop();
    }
    Text(Locales().Format("hud.detail.excess", {Number(member.friendly), Number(member.overkill), Number(member.overheal)}));
    Text(Locales().Format("hud.detail.unknown", {Number(member.unknownLoss), Number(member.unknownGain)}));
    if (mode == 4) {
        for (const auto& [key, amount] : member.resources) {
            Text(Locales().Format("hud.resource.amount", {ResourceLabel(key), Number(amount)}));
            if (const auto writers = member.unknownWriters.find(key); writers != member.unknownWriters.end())
                for (const auto& [module, part] : writers->second)
                    Text(Locales().Format("hud.resource.writer_amount", {module, Number(part)}));
        }
        std::map<std::string, std::array<double, 2>> differences;
        for (const auto& sample : fight.reconciliation) {
            if (sample.value("target", 0u) != selected) continue;
            const auto delta = sample.value("difference", 0.0);
            differences[sample.value("av", std::string{})][delta < 0 ? 0 : 1] += std::abs(delta);
        }
        for (const auto& [av, amounts] : differences) {
            Text(Locales().Format("hud.resource.reconciliation", {T("resource.av." + av), Number(amounts[0]), Number(amounts[1])}));
        }
    }
    SettlementRows(fight, selected);
}

std::string JournalLabel(const SavedJournal& file)
{
    const auto modified = std::chrono::clock_cast<std::chrono::system_clock>(file.modified);
    const auto time = std::chrono::system_clock::to_time_t(modified);
    std::tm local{};
    char stamp[32]{};
    const auto utf8 = file.filename.u8string();
    std::string name(utf8.begin(), utf8.end());
    if (!localtime_s(&local, &time) && std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M", &local)) {
        return Locales().Format("menu.session.name", {stamp, name});
    }
    return name;
}

void ResetBrowserSelection()
{
    selectedFight = 0;
    browserMember = 0;
    eventPage = 0;
    browserBreakdown = {};
    detailLoad.reset();
    unavailableDetail = 0;
}

void PickSession()
{
    if (!listed || ui.button(Label("menu.session.refresh").c_str(), {})) {
        scanFailed = !sessions.Refresh();
        listed = true;
    }
    if (scanFailed) Text(T("menu.session.scan_failed"));
    std::string current = T("menu.session.live");
    const auto& files = sessions.Files();
    const auto selected = std::ranges::find(files, selectedJournal, &SavedJournal::filename);
    if (!selectedJournal.empty()) {
        if (selected != files.end()) current = JournalLabel(*selected);
        else {
            const auto name = selectedJournal.u8string();
            current.assign(name.begin(), name.end());
        }
    }
    if (!ui.combo(Label("menu.session.label").c_str(), current.c_str(), 0)) return;
    if (ui.select(Label("menu.session.live").c_str(), selectedJournal.empty(), 0, {})) {
        selectedJournal.clear();
        sessions.Reset();
        ResetBrowserSelection();
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto label = JournalLabel(files[i]) + "###saved" + std::to_string(i);
        if (ui.select(label.c_str(), files[i].filename == selectedJournal, 0, {})) {
            selectedJournal = files[i].filename;
            sessions.Select(i);
            ResetBrowserSelection();
        }
    }
    ui.endCombo();
}

const Encounter* PickFight(const Meter& meter)
{
    const Encounter* selected = meter.Current() ? &*meter.Current() : nullptr;
    if (selectedFight) {
        const auto found = std::ranges::find(meter.History(), selectedFight, &Encounter::id);
        if (found != meter.History().end()) selected = &*found;
    }
    if (!selected && !meter.History().empty()) selected = &meter.History().back();
    if (!selected || !ui.combo(Label("menu.fight.label").c_str(), selected->Title().c_str(), 0)) return selected;
    if (meter.Current() && ui.select(Label("hud.control.current").c_str(), selected == &*meter.Current(), 0, {})) {
        ResetBrowserSelection();
        selected = &*meter.Current();
    }
    for (const auto& fight : std::views::reverse(meter.History())) {
        const auto id = std::to_string(fight.id);
        const auto label = Locales().Format(fight.reason == "checkpoint" ? "hud.history.checkpoint" : "hud.history.item",
            {id, fight.Title()}) + "###fight" + id;
        if (ui.select(label.c_str(), selected == &fight, 0, {})) {
            ResetBrowserSelection();
            selectedFight = fight.id;
            selected = &fight;
        }
    }
    ui.endCombo();
    return selected;
}

void LegacyBindingPicker()
{
    if (ui.combo(Label("menu.config.hotkey").c_str(), FunctionKey(preferences.key).c_str(), 0)) {
        for (unsigned key = 0; key <= 12; ++key) {
            if (ui.select(FunctionKey(key).c_str(), preferences.key == key, 0, {})) {
                preferences.key = key;
                hudKey.Update(true, false, GetTickCount64());
                SavePreferences();
            }
        }
        ui.endCombo();
    }
    if (preferences.key && ui.combo(Label("menu.config.modifier").c_str(), T(modifierNames[preferences.modifier]), 0)) {
        for (unsigned i = 0; i < modifierNames.size(); ++i) {
            if (ui.select(Label(modifierNames[i]).c_str(), preferences.modifier == i, 0, {})) {
                preferences.modifier = i;
                hudKey.Update(true, false, GetTickCount64());
                SavePreferences();
            }
        }
        ui.endCombo();
    }
}

int BindingVirtualKey(unsigned key)
{
    return key && key <= 12 ? VK_F1 + static_cast<int>(key) - 1 : static_cast<int>(key);
}

void DrawBindingRecorder()
{
    static HudKeyRecorder recorder;
    const int frame = ui.frameCount();
    const bool active = recorder.Active();
    const auto caption = active ? Locales().Get("menu.key.wait") :
        Locales().Format("menu.key.button", {preferences.key ? Hotkey(preferences.key) : T("menu.key.disabled")});
    const bool click = ui.button((caption + "###meterBind").c_str(), {});
    if (active || click) {
        unsigned primary{};
        bool multiple{};
        for (unsigned key = 1; key <= 'Z'; ++key) {
            if (!HudBindingKey(key) || !KeyDown(BindingVirtualKey(key))) continue;
            multiple = primary != 0;
            primary = key;
        }
        if (!active) recorder.Begin(frame, primary != 0);
        else {
            const bool cancel = click || !GameHasFocus() || KeyDown(VK_ESCAPE) || KeyDown(VK_MENU) ||
                KeyDown(VK_LWIN) || KeyDown(VK_RWIN) || ui.mouseDown(0);
            if (const auto key = recorder.Poll(frame, cancel, primary, multiple)) {
                preferences.key = key;
                preferences.modifier = unsigned(KeyDown(VK_CONTROL)) | (unsigned(KeyDown(VK_SHIFT)) << 1);
                hudKey.Update(true, false, GetTickCount64());
                SavePreferences();
            }
        }
    }
    if (preferences.key) {
        ui.sameLine(0, 8);
        if (ui.button(Label("menu.key.clear").c_str(), {})) {
            recorder.Cancel();
            preferences.key = preferences.modifier = 0;
            hudKey.Update(true, false, GetTickCount64());
            SavePreferences();
        }
    }
    if (recorder.Active()) {
        ui.pushWrap(0);
        Text(T("menu.key.help"));
        ui.popWrap();
    }
}

std::shared_ptr<const BindingIndex> bindingIndex;
std::atomic<std::shared_ptr<const BindingIndex>> refreshedBindings;
void (*requestBindings)(){};
bool bindingsPending{};
ULONGLONG lastSettingsDraw{};

void DrawBindingCheck()
{
    if (!requestBindings || !preferences.key) return;
    if (bindingsPending) {
        if (auto ready = refreshedBindings.exchange(nullptr)) {
            bindingIndex = std::move(ready);
            bindingsPending = false;
        }
    }
    const auto now = GetTickCount64();
    const bool reopened = !lastSettingsDraw || now - lastSettingsDraw > 1500;
    lastSettingsDraw = now;
    const bool refresh = ui.button(Label("menu.binding.check").c_str(), {});
    if (!bindingsPending && (reopened || refresh || !bindingIndex)) {
        bindingsPending = true;
        requestBindings();
    }
    ui.pushWrap(0);
    if (bindingsPending || !bindingIndex) Text(T("menu.binding.checking"));
    else {
        const auto thread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
        const auto scan = MapVirtualKeyExW(BindingVirtualKey(preferences.key), MAPVK_VK_TO_VSC_EX, GetKeyboardLayout(thread));
        unsigned matches{};
        for (const auto& item : bindingIndex->rows) {
            const auto match = item.Match(scan, preferences.modifier);
            if (match == BindingMatch::none) continue;
            ++matches;
            std::string action;
            switch (item.source) {
            case BindingSource::gameplay: action = Locales().Format("menu.binding.game", {item.action}); break;
            case BindingSource::framework: action = T("menu.binding.framework"); break;
            case BindingSource::lifecast: action = T(item.defaultOnly ? "menu.binding.lifecast_default" : "menu.binding.lifecast"); break;
            case BindingSource::quickslot: action = Locales().Format("menu.binding.quickslot", {item.action}); break;
            }
            Text(Locales().Format(match == BindingMatch::exact ? "menu.binding.conflict" : "menu.binding.possible",
                {Hotkey(preferences.key), action}));
        }
        if (!matches && scan && (bindingIndex->gameplayAvailable || !bindingIndex->rows.empty())) Text(T("menu.binding.no_match"));
        if (!scan || !bindingIndex->gameplayAvailable || bindingIndex->incomplete) Text(T("menu.binding.incomplete"));
        Text(T("menu.binding.coverage"));
    }
    ui.popWrap();
}

void Settings()
{
    const auto languageLabel = Locales().LanguageControl("menu.config.language") + "###meterLanguage";
    const auto& packs = Locales().Packs();
    if (ui.combo(languageLabel.c_str(), packs.find(Locales().Language())->second.name.c_str(), 0)) {
        for (const auto& [id, pack] : packs) {
            const auto name = pack.name + "###lang" + id;
            if (ui.select(name.c_str(), id == Locales().Language(), 0, {})) {
                saveFailed = !Locales().Select(id);
            }
        }
        ui.endCombo();
    }
    ui.separator();
    bool shown = preferences.shown;
    if (ui.checkbox(Label("menu.config.visible").c_str(), &shown)) {
        SetVisible(shown);
        SavePreferences();
    }
    if (ui.frameCount) DrawBindingRecorder();
    else LegacyBindingPicker();
    ui.pushWrap(0);
    Text(T("menu.config.hotkey.gestures"));
    ui.popWrap();
    DrawBindingCheck();
    const auto previous = preferences.defaultMode;
    ViewPicker("menu.config.default_view", preferences.defaultMode);
    if (preferences.defaultMode != previous) {
        liveMode = preferences.defaultMode;
        ShowHudPage(HudPage::ranking);
        SavePreferences();
    }
    float percent = preferences.scale * 100.F;
    if (ui.slider(Label("menu.config.scale").c_str(), &percent, minScale * 100, maxScale * 100, "%.0f%%", 0)
        && std::isfinite(percent)) {
        preferences.scale = std::clamp(std::round(percent) / 100.F, minScale, maxScale);
        resetLayout = true;
        SavePreferences();
    }
    float opacity = preferences.alpha * 100.F;
    if (ui.slider(Label("menu.config.opacity").c_str(), &opacity, 30.F, 100.F, "%.0f%%", 0)) {
        preferences.alpha = opacity / 100.F;
        SavePreferences();
    }
    if (ui.button(Label("menu.config.reset_layout").c_str(), {})) {
        preferences.position = defaultPosition;
        preferences.size = defaultSize;
        preferences.scale = 1.F;
        resetLayout = true;
        SavePreferences();
    }
    ui.separator();
    Text(T("menu.config.storage"));
    const auto retention = [](std::string_view key, unsigned& value, auto choices) {
        if (!ui.combo(Label(key).c_str(), std::to_string(value).c_str(), 0)) return;
        for (const auto count : choices) {
            if (ui.select(std::to_string(count).c_str(), value == count, 0, {})) {
                value = count;
                SavePreferences();
            }
        }
        ui.endCombo();
    };
    retention("menu.config.archive_summaries", preferences.archive.summaries, std::array{200u, 500u, 1000u, 1500u, 2000u});
    retention("menu.config.archive_detailed", preferences.archive.detailed, std::array{0u, 5u, 10u, 20u, 50u, 100u});
    if (saveFailed) Text(T("menu.config.save_failed"));
}

// Keep layout and saved dimensions in 100% units. Window position and dragging use screen pixels.
Vec2 Pixels(Vec2 units)
{
    return {units.x * preferences.scale, units.y * preferences.scale};
}

Vec2 LayoutUnits(Vec2 pixels)
{
    return {pixels.x / preferences.scale, pixels.y / preferences.scale};
}

void RecordLayout(bool mouseDown, bool useFramework)
{
    if (useFramework) {
        Vec2 position, size;
        ui.getPosition(&position);
        ui.getSize(&size);
        const auto changed = [](Vec2 a, Vec2 b) { return std::abs(a.x - b.x) > 1 || std::abs(a.y - b.y) > 1; };
        if (changed(position, preferences.position)) {
            preferences.position = position;
            dirtyLayout = true;
        }
        if (changed(size, Pixels(preferences.size))) {
            preferences.size = LayoutUnits(size);
            dirtyLayout = true;
        }
    }
    if (dirtyLayout && !mouseDown) {
        dirtyLayout = false;
        SavePreferences();
    }
}

constexpr unsigned Color(unsigned r, unsigned g, unsigned b, unsigned a = 255)
{
    return r | (g << 8) | (b << 16) | (a << 24);
}

constexpr float hudFont = 15, headingHeight = 30, columnHeight = 22, rowHeight = 25;
constexpr float hudInset = 9, enemiesHeight = 23, footerHeight = 29, tabHeight = 23, tabGap = 5;
constexpr unsigned ink = Color(234, 240, 246), muted = Color(171, 185, 200), border = Color(56, 67, 84);
constexpr unsigned surface = Color(17, 21, 27), headerFill = Color(36, 47, 61);
constexpr unsigned rowFill = Color(22, 27, 35), alternateFill = Color(28, 34, 44);
constexpr unsigned hoverFill = Color(42, 54, 70), selectionFill = Color(38, 53, 68);
constexpr unsigned activeSignal = Color(173, 211, 163);
constexpr std::array accents{Color(131, 197, 240), Color(242, 173, 130), Color(139, 212, 180),
    Color(142, 209, 181), Color(196, 183, 241)};

Vec2 HudCursor()
{
    Vec2 pos;
    ui.cursor(&pos);
    return LayoutUnits(pos);
}

void HudSpace(Vec2 size)
{
    ui.dummy(Pixels(size));
}

void HudRect(DrawList* list, Vec2 start, Vec2 end, unsigned color, float radius)
{
    ui.rectangle(list, Pixels(start), Pixels(end), color, radius * preferences.scale, 0);
}

struct HudHit { bool clicked{}, hovered{}, held{}; };

HudHit HudItem(const char* id, Vec2 size, bool interactive)
{
    if (!interactive) {
        HudSpace(size);
        return {};
    }
    const bool clicked = ui.invisible(id, Pixels(size), 0);
    return {clicked, ui.hovered(0), ui.itemActive()};
}
float TextWidth(std::string_view text)
{
    Vec2 size;
    if (!text.empty()) ui.textSize(&size, text.data(), text.data() + text.size(), false, -1);
    return size.x / preferences.scale;
}

bool HudCell(DrawList* list, Vec2 pos, float width, float height, std::string_view text, unsigned color, bool right = false)
{
    if (text.empty() || width <= 0) return false;
    auto measured = TextWidth(text);
    const bool clipped = measured > width;
    std::string shortened;
    if (clipped) {
        const std::string_view suffix = T("hud.ellipsis");
        const auto suffixWidth = TextWidth(suffix);
        if (width < suffixWidth) return true;
        std::size_t low = 0, high = text.size();
        while (low < high) {
            auto cut = low + (high - low + 1) / 2;
            while (cut < text.size() && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) ++cut;
            if (TextWidth(text.substr(0, cut)) + suffixWidth <= width) low = cut;
            else {
                high = cut - 1;
                while (high && (static_cast<unsigned char>(text[high]) & 0xC0) == 0x80) --high;
            }
        }
        text = text.substr(0, low);
        shortened = std::string(text) + std::string(suffix);
        text = shortened;
        measured = TextWidth(text);
    }
    if (right) pos.x += std::max(0.0F, width - measured);
    pos.y += std::floor((height - ui.fontSize() / preferences.scale) * 0.5F);
    ui.paintText(list, Pixels(pos), color, text.data(), text.data() + text.size());
    return clipped;
}

std::string Duration(const Encounter& encounter)
{
    const auto seconds = (std::max(encounter.start, encounter.end) - encounter.start) / 1000;
    char minutes[24]{}, remainder[8]{};
    std::snprintf(minutes, sizeof(minutes), "%02llu", static_cast<unsigned long long>(seconds / 60));
    std::snprintf(remainder, sizeof(remainder), "%02u", static_cast<unsigned>(seconds % 60));
    return Locales().Format("hud.live.duration", {minutes, remainder});
}

void HudHeading(const Encounter* encounter, const HudSnapshot& snapshot, bool partial, bool interactive, float width)
{
    auto pos = HudCursor();
    auto* list = ui.drawList();
    const bool canSwitch = interactive && snapshot.current && snapshot.previous;
    const auto control = canSwitch ? Locales().Get(livePrevious ? "hud.live.show_current" : "hud.live.show_previous") :
        interactive || !preferences.key ? std::string{} : Hotkey(preferences.key);
    const auto duration = encounter ? Duration(*encounter) : std::string{};
    const auto title = !snapshot.activeSeats ? T("hud.status.disabled") : partial ? T("hud.live.partial") :
        !encounter ? T("hud.status.idle") : encounter->reason.empty() ? encounter->Title() :
        Locales().Format("hud.live.last", {encounter->Title()});
    const unsigned signal = !snapshot.activeSeats || partial ? accents[1] : encounter && encounter->reason.empty() ? activeSignal : muted;
    const float center = pos.y + headingHeight * 0.5F;
    HudRect(list, {pos.x + 2, center - 3}, {pos.x + 8, center + 3}, signal, 3);
    const auto durationWidth = TextWidth(duration);
    const float titleX = pos.x + 16 + (duration.empty() ? 0 : durationWidth + 12);
    const float actionWidth = control.empty() ? 0 : std::min(TextWidth(control) + 14, width * 0.32F);
    const float headingWidth = actionWidth > 0 ? width - actionWidth - 8 : width;
    HudCell(list, {pos.x + 16, pos.y}, durationWidth, headingHeight, duration, signal);
    const bool clipped = HudCell(list, {titleX, pos.y}, pos.x + headingWidth - titleX - 4, headingHeight, title, ink);
    HudRect(list, {pos.x, pos.y + headingHeight - 1}, {pos.x + width, pos.y + headingHeight}, border, 0);

    if (!interactive) {
        HudCell(list, {pos.x + width - actionWidth, pos.y}, actionWidth - 4, headingHeight, control, muted, true);
        HudSpace({width, headingHeight});
        return;
    }
    const auto header = HudItem("##dragHeader", {headingWidth, headingHeight}, interactive);
    if (header.held && !dragging) {
        Vec2 mouse, window;
        ui.mousePosition(&mouse);
        ui.getPosition(&window);
        dragOffset = {mouse.x - window.x, mouse.y - window.y};
        dragging = true;
    }
    if (clipped && header.hovered && ui.beginTooltip()) {
        Text(title);
        ui.endTooltip();
    }
    if (canSwitch) {
        ui.sameLine(0, 8 * preferences.scale);
        const auto left = pos.x + width - actionWidth;
        const auto hit = HudItem("##switchEncounter", {actionWidth, headingHeight}, interactive);
        if (hit.clicked) {
            livePrevious = !livePrevious;
            ShowHudPage(HudPage::ranking);
        }
        HudRect(list, {left, pos.y + 3}, {pos.x + width, pos.y + headingHeight - 4},
            hit.hovered ? hoverFill : headerFill, 4);
        HudCell(list, {left + 7, pos.y}, actionWidth - 14, headingHeight, control, ink);
    }
}

std::size_t PageCount(std::size_t items, std::size_t capacity)
{
    return std::max<std::size_t>(1, (items + capacity - 1) / capacity);
}

double HudRanking(const Encounter& fight, bool interactive, float width, std::size_t capacity)
{
    constexpr std::array shares{"hud.column.damage.share", "hud.column.taken.share", "", "hud.column.received.share", ""};
    constexpr std::array rates{"hud.column.damage.rate", "hud.column.taken.rate", "hud.column.healing.rate",
        "hud.column.received.rate", ""};
    std::vector<const Member*> members;
    double total{};
    for (const auto& [id, member] : fight.members) {
        members.push_back(&member);
        total += Metric(member, liveMode);
    }
    std::ranges::stable_sort(members, std::greater{}, [](const Member* member) { return Metric(*member, liveMode); });
    const auto top = members.empty() ? 0.0 : Metric(*members.front(), liveMode);
    const double seconds = fight.RateSeconds(liveMode == 2);
    const bool resources = liveMode == 4;
    const bool healing = liveMode == 2;
    const bool wide = width >= 410;
    const bool showPeak = !resources && width >= 350;
    const auto x = resources ? (wide ? std::array{0.F, .28F, .46F, .64F, .82F, 1.F} : std::array{0.F, .43F, .62F, .81F, 1.F, 1.F})
        : wide ? std::array{0.F, .235F, .37F, .515F, .67F, 1.F}
        : showPeak ? std::array{0.F, .32F, .51F, .69F, 1.F, 1.F} : std::array{0.F, .45F, .73F, 1.F, 1.F, 1.F};
    constexpr auto member = "hud.column.member";
    using ColumnLabels = std::array<const char*, 5>;
    const auto columns = resources ? ColumnLabels{member, "hud.column.resources.health",
        "hud.column.resources.magicka", "hud.column.resources.stamina", wide ? "hud.column.resources.total" : nullptr}
        : wide ? ColumnLabels{member, healing ? totals[liveMode] : shares[liveMode], healing ? rates[liveMode] : totals[liveMode],
            healing ? "hud.column.healing.overheal" : rates[liveMode], peaks[liveMode]}
        : ColumnLabels{member, totals[liveMode], rates[liveMode], showPeak ? peaks[liveMode] : nullptr, nullptr};
    const auto peakColumn = showPeak ? (wide ? 4u : 3u) : 0u;
    auto* list = ui.drawList();
    auto pos = HudCursor();
    const auto cell = [&](unsigned column, float height, std::string_view value, unsigned color) {
        const bool right = column != 0;
        return HudCell(list, {pos.x + x[column] * width + 6, pos.y},
            width * (x[column + 1] - x[column]) - 12, height, value, color, right);
    };
    HudRect(list, pos, {pos.x + width, pos.y + columnHeight}, headerFill, 0);
    for (unsigned i = 0; i < columns.size() && columns[i]; ++i) cell(i, columnHeight, T(columns[i]), muted);
    HudSpace({width, columnHeight});
    bool alternate{};
    const auto first = hudPageIndex * capacity;
    const auto last = std::min(members.size(), first + capacity);
    for (auto index = first; index < last; ++index) {
        const auto* row = members[index];
        pos = HudCursor();
        const auto hit = HudItem(("##member" + std::to_string(row->actor.id)).c_str(), {width, rowHeight}, interactive);
        if (hit.clicked && fight.id) ShowHudPage(HudPage::member, row->actor.id);
        const bool hovered = hit.hovered;
        const auto value = Metric(*row, liveMode);
        const auto fraction = static_cast<float>(top > 0 ? value / top : 0);
        HudRect(list, pos, {pos.x + width, pos.y + rowHeight},
            hovered ? hoverFill : alternate ? alternateFill : rowFill, 0);
        alternate = !alternate;
        if (fraction > 0) {
            const auto barWidth = (width - 12) * fraction;
            HudRect(list, {pos.x + 6, pos.y + rowHeight - 4}, {pos.x + 6 + barWidth, pos.y + rowHeight - 2},
                (accents[liveMode] & 0x00ffffffu) | 0x99000000u, 1);
        }
        const auto actor = ActorName(row->actor);
        const bool nameClipped = cell(0, rowHeight, actor, ink);
        const auto tone = value ? ink : muted;
        if (resources) {
            const auto amounts = ResourceTotals(*row);
            for (unsigned i = 0; i < amounts.size(); ++i) cell(i + 1, rowHeight, Number(amounts[i]), amounts[i] ? ink : muted);
            if (wide) cell(4, rowHeight, Number(value), value ? accents[liveMode] : muted);
        } else {
            const auto rateColumn = wide && !healing ? 3u : 2u;
            const auto rate = Number(seconds > 0 ? value / seconds : 0);
            cell(rateColumn - 1, rowHeight, Number(value), tone);
            cell(rateColumn, rowHeight, rate, value ? accents[liveMode] : muted);
            if (wide && healing) cell(3, rowHeight, Number(row->overheal), row->overheal ? ink : muted);
            if (wide && !healing) cell(1, rowHeight, Locales().Format("number.percent",
                {Number(total > 0 ? 100 * value / total : 0)}), tone);
        }
        const auto* largest = !resources && (showPeak || hovered) ? LargestSkill(*row, liveMode) : nullptr;
        bool peakClipped = largest && !showPeak;
        std::string peakName;
        if (showPeak) {
            const auto amount = Number(largest ? largest->maximum : 0);
            cell(peakColumn, rowHeight, amount, largest ? ink : muted);
            if (largest) {
                peakName = MaximumName(*largest);
                const auto left = pos.x + width * x[peakColumn] + 6;
                const auto room = width * (1 - x[peakColumn]) - TextWidth(amount) - 20;
                peakClipped = HudCell(list, {left, pos.y}, room, rowHeight, peakName, muted);
            }
        }
        if (hovered && (nameClipped || peakClipped) && ui.beginTooltip()) {
            if (nameClipped) Text(actor);
            if (peakClipped) Text(Locales().Format("menu.maximum.row",
                {Number(largest->maximum), peakName.empty() ? MaximumName(*largest) : peakName}));
            ui.endTooltip();
        }
    }
    return total;
}

void HudPageControls(const Encounter* fight, HudPage page, std::size_t count, bool interactive, float width)
{
    auto pos = HudCursor();
    auto* list = ui.drawList();
    const auto left = page != HudPage::ranking ? std::string(T("hud.page.back")) :
        fight && !fight->enemies.empty() ? Locales().Format("hud.live.enemies", {std::to_string(fight->enemies.size())}) : std::string{};
    const auto leftWidth = left.empty() ? 1.F : std::min(width * .48F, TextWidth(left) + 14);
    const auto nav = HudItem("##hudPageNavigate", {leftWidth, enemiesHeight}, interactive && !left.empty());
    if (nav.clicked && !left.empty()) ShowHudPage(page == HudPage::ranking ? HudPage::enemies : HudPage::ranking);
    if (!left.empty()) {
        HudRect(list, {pos.x, pos.y + 1}, {pos.x + leftWidth, pos.y + enemiesHeight - 2},
            nav.hovered ? hoverFill : headerFill, 4);
        HudCell(list, {pos.x + 6, pos.y}, leftWidth - 12, enemiesHeight, left, ink);
    }
    if (count < 2 || hudPage != page) return;
    const auto index = Locales().Format("hud.page.count", {std::to_string(hudPageIndex + 1), std::to_string(count)});
    constexpr float arrowWidth = 26;
    const auto indexWidth = TextWidth(index) + 14;
    const auto rightWidth = indexWidth + arrowWidth * 2;
    if (rightWidth > width - leftWidth) return;
    ui.sameLine(0, (width - leftWidth - rightWidth) * preferences.scale);
    const auto arrow = [&](const char* id, const char* key, float x, bool enabled) {
        const Vec2 start{x, pos.y};
        const auto hit = HudItem(id, {arrowWidth, enemiesHeight}, interactive && enabled);
        if (hit.hovered && enabled) HudRect(list, start, {x + arrowWidth, pos.y + enemiesHeight}, hoverFill, 4);
        HudCell(list, {x + 7, pos.y}, arrowWidth - 12, enemiesHeight, T(key), enabled ? ink : muted);
        return hit.clicked && enabled;
    };
    const float x = pos.x + width - rightWidth;
    const bool previous = arrow("##hudPrevious", "hud.page.previous", x, hudPageIndex > 0);
    ui.sameLine(0, 0);
    HudSpace({indexWidth, enemiesHeight});
    HudCell(list, {x + arrowWidth + 6, pos.y}, indexWidth - 12, enemiesHeight, index, muted);
    ui.sameLine(0, 0);
    const bool next = arrow("##hudNext", "hud.page.next", pos.x + width - arrowWidth, hudPageIndex + 1 < count);
    if (previous) --hudPageIndex;
    else if (next) ++hudPageIndex;
}

struct HudDetailRow {
    std::string label, amount, detail;
    const Skill* skill{};
};

constexpr float skillHeight = 40;

std::vector<HudDetailRow> HudDetailRows(const Encounter& fight, HudPage page)
{
    std::vector<HudDetailRow> rows;
    if (page == HudPage::enemies) {
        for (const auto& [id, enemy] : fight.enemies)
            rows.push_back({ActorName(enemy), {}, Locales().Format("hud.page.level", {std::to_string(enemy.level)})});
    } else if (const auto it = fight.members.find(liveMember); it != fight.members.end()) {
        const auto& member = it->second;
        if (liveMode == 4) {
            for (const auto& [key, amount] : member.resources) {
                rows.push_back({ResourceLabel(key), Number(amount), {}});
                if (const auto writers = member.unknownWriters.find(key); writers != member.unknownWriters.end())
                    for (const auto& [module, part] : writers->second)
                        rows.push_back({Locales().Format("hud.resource.writer_amount", {module, Number(part)}), {}, {}});
            }
        } else {
            std::vector<const Skill*> skills;
            for (const auto& [key, skill] : member.skills) if (key.starts_with(prefixes[liveMode])) skills.push_back(&skill);
            std::ranges::stable_sort(skills, std::greater{}, &Skill::total);
            for (const auto* skill : skills) rows.push_back({{}, {}, {}, skill});
            if (liveMode == 0) {
                auto accuracy = UnarmedAccuracy(member);
                if (!accuracy.empty()) rows.push_back({std::move(accuracy), {}, {}});
            }
            if (const auto* peak = LargestSkill(member, liveMode))
                rows.push_back({Locales().Format("hud.breakdown.peak", {MaximumName(*peak), Number(peak->maximum)}), {}, {}});
            if (liveMode == 0 && member.contacts) rows.push_back({Locales().Format("detail.contact.rate", {
                Number(100.0 * member.critical / member.contacts), std::to_string(member.critical), std::to_string(member.contacts),
                std::to_string(member.blocked), std::to_string(member.sneak)}), {}, {}});
            if (member.friendly || member.overkill || member.overheal)
                rows.push_back({Locales().Format("hud.detail.excess", {Number(member.friendly), Number(member.overkill), Number(member.overheal)}), {}, {}});
            if (member.unknownLoss || member.unknownGain)
                rows.push_back({Locales().Format("hud.detail.unknown", {Number(member.unknownLoss), Number(member.unknownGain)}), {}, {}});
        }
    }
    return rows;
}

struct HudSkillText {
    std::string label, count, share, amount;
};

struct HudSkillColumns {
    float label{}, count{}, share{}, amount{};

    void Measure(const HudSkillText& text)
    {
        label = std::max(label, TextWidth(text.label));
        count = std::max(count, TextWidth(text.count));
        share = std::max(share, TextWidth(text.share));
        amount = std::max(amount, TextWidth(text.amount));
    }

    void Fit(float width)
    {
        // Reserve at least a third of a narrow row for the name, even with long translations.
        const float available = width - 12;
        const float budget = available * .66F;
        const float sum = count + share + amount;
        // Tighten spacing before shortening a name. Leave one unit for rounding at fractional scales.
        const float gap = std::clamp((std::min(budget, available - label - 1) - sum) / 3, 7.F, 14.F);
        const float scale = sum > 0 ? std::min(1.F, (budget - 3 * gap) / sum) : 1.F;
        count = count * scale + gap;
        share = share * scale + gap;
        amount = amount * scale + gap;
    }
};

void DrawHudSkill(DrawList* list, Vec2 pos, float width, const Skill& skill, double total,
    const HudSkillText& text, const HudSkillColumns& columns, std::size_t index, bool interactive)
{
    const auto hit = HudItem(("##detail" + std::to_string(index)).c_str(), {width, skillHeight}, interactive);
    HudRect(list, pos, {pos.x + width, pos.y + skillHeight},
        hit.hovered ? hoverFill : (index % 2 ? alternateFill : rowFill), 0);
    const auto& [label, count, share, amount] = text;
    const auto accent = accents[liveMode];
    const float end = pos.x + width - 6;
    const float amountX = end - columns.amount;
    const float shareX = amountX - columns.share;
    const float countX = shareX - columns.count;
    bool clipped = HudCell(list, {pos.x + 6, pos.y}, countX - pos.x - 6, 20, label, ink);
    clipped |= HudCell(list, {countX + 4, pos.y}, columns.count - 4, 20, count, muted, true);
    clipped |= HudCell(list, {shareX + 4, pos.y}, columns.share - 4, 20, share, accent, true);
    clipped |= HudCell(list, {amountX + 4, pos.y}, columns.amount - 4, 20, amount, ink, true);
    const auto stats = Locales().Format("hud.skill.range", {Average(skill), Minimum(skill), Number(skill.maximum)});
    const auto crit = liveMode < 2 ? Locales().Format("hud.skill.crit", {Percent(skill.criticalHits, skill.physicalHits)}) : std::string{};
    const float critWidth = crit.empty() ? 0 : std::min(width * .33F, TextWidth(crit) + 8);
    clipped |= HudCell(list, {pos.x + 6, pos.y + 19}, width - 12 - critWidth, 18, stats, muted);
    clipped |= HudCell(list, {end - critWidth, pos.y + 19}, critWidth, 18, crit, muted, true);
    if (total > 0 && skill.total > 0) {
        const float bar = (width - 12) * static_cast<float>(std::min(1.0, skill.total / total));
        HudRect(list, {pos.x + 6, pos.y + skillHeight - 3}, {pos.x + 6 + bar, pos.y + skillHeight - 1}, accent, 0);
    }
    if (hit.hovered && (clipped || skill.physicalHits) && ui.beginTooltip()) {
        Text(label);
        Text(count + "   " + share + "   " + amount);
        Text(stats);
        if (skill.physicalHits) Text(Locales().Format("detail.skill_crit", {
            Number(100.0 * skill.criticalHits / skill.physicalHits), std::to_string(skill.criticalHits),
            std::to_string(skill.physicalHits)}));
        ui.endTooltip();
    }
}

void DrawHudDetail(const Encounter& fight, HudPage page, const std::vector<HudDetailRow>& rows, float width,
    std::size_t capacity, bool interactive)
{
    auto* list = ui.drawList();
    auto pos = HudCursor();
    HudRect(list, pos, {pos.x + width, pos.y + columnHeight}, headerFill, 0);
    const auto title = page == HudPage::enemies ? Locales().Format("hud.live.enemies", {std::to_string(fight.enemies.size())}) :
        ActorName(fight.members.at(liveMember).actor) + "  ·  " + T(metricNames[liveMode]);
    HudCell(list, {pos.x + 6, pos.y}, width - 12, columnHeight, title, accents[liveMode]);
    HudSpace({width, columnHeight});
    const auto first = hudPageIndex * capacity;
    const auto last = std::min(rows.size(), first + capacity);
    const auto total = page == HudPage::member ? Metric(fight.members.at(liveMember), liveMode) : 0.0;
    HudSkillColumns columns;
    std::vector<HudSkillText> values;
    for (auto index = first; index < last; ++index) {
        if (const auto* skill = rows[index].skill) {
            if (values.empty()) values.resize(last - first);
            auto& text = values[index - first];
            text.label = SkillName(*skill);
            text.count = skill->OnlyTicks() ? SkillCount(*skill) :
                Locales().Format("hud.skill.events", {std::to_string(skill->Count())});
            text.share = Percent(skill->total, total);
            text.amount = Number(skill->total);
            columns.Measure(text);
        }
    }
    columns.Fit(width);
    for (auto index = first; index < last; ++index) {
        pos = HudCursor();
        const auto& row = rows[index];
        if (row.skill) {
            DrawHudSkill(list, pos, width, *row.skill, total, values[index - first], columns, index, interactive);
            continue;
        }
        HudRect(list, pos, {pos.x + width, pos.y + rowHeight}, index % 2 ? alternateFill : rowFill, 0);
        const float detailWidth = row.detail.empty() ? 0 : std::min(width * .46F, TextWidth(row.detail) + 12);
        const float amountWidth = row.amount.empty() ? 0 : std::min(width * .21F, TextWidth(row.amount) + 20);
        HudCell(list, {pos.x + 6, pos.y}, width - detailWidth - amountWidth - 12, rowHeight, row.label, ink);
        HudCell(list, {pos.x + width - detailWidth - amountWidth, pos.y}, amountWidth - 7, rowHeight, row.amount, accents[liveMode], true);
        HudCell(list, {pos.x + width - detailWidth + 5, pos.y}, detailWidth - 10, rowHeight, row.detail, muted, true);
        HudSpace({width, rowHeight});
    }
    if (rows.empty()) {
        pos = HudCursor();
        HudCell(list, {pos.x + 6, pos.y}, width - 12, rowHeight, T("hud.breakdown.empty"), muted);
        HudSpace({width, rowHeight});
    }
}

void HudFooter(const Encounter* fight, double total, bool interactive, float width)
{
    auto start = HudCursor();
    auto* list = ui.drawList();
    HudRect(list, start, {start.x + width, start.y + 1}, border, 0);
    HudSpace({1, footerHeight - tabHeight});
    const auto selected = liveMode;
    std::array<float, modes.size()> widths{};
    float tabsWidth{};
    for (unsigned i = 0; i < modes.size(); ++i) {
        widths[i] = TextWidth(T(modes[i])) + 14;
        tabsWidth += widths[i];
    }
    constexpr auto allGaps = static_cast<float>(modes.size() - 1) * tabGap;
    const float scale = std::min(1.F, (width - allGaps) / tabsWidth);
    for (unsigned i = 0; i < modes.size(); ++i) {
        auto pos = HudCursor();
        const float box = widths[i] * scale;
        const auto hit = HudItem(("##hudMode" + std::to_string(i)).c_str(), {box, tabHeight}, interactive);
        if (hit.clicked) {
            liveMode = i;
            ShowHudPage(HudPage::ranking);
        }
        const bool hovered = hit.hovered;
        if (i == selected || hovered) HudRect(list, pos, {pos.x + box, pos.y + tabHeight},
            hovered ? hoverFill : selectionFill, 4);
        HudCell(list, {pos.x + 6, pos.y}, box - 12, tabHeight, T(modes[i]), i == selected ? accents[i] : muted);
        if (i + 1 < modes.size()) ui.sameLine(0, tabGap * preferences.scale);
    }
    if (!fight) return;
    const float room = width - tabsWidth * scale - allGaps - 10;
    const double seconds = fight->RateSeconds(selected == 2);
    if (selected == 0 || selected == 2) total = seconds > 0 ? total / seconds : 0;
    const auto summary = Locales().Format(partySummaries[selected], {Number(total)});
    if (TextWidth(summary) <= room) {
        HudCell(list, {start.x + width - room, start.y + footerHeight - tabHeight}, room, tabHeight, summary, muted, true);
    }
}
}

void PublishBindings(BindingIndex index)
{
    refreshedBindings.store(std::make_shared<const BindingIndex>(std::move(index)));
}

void ConfigureOverlay(std::filesystem::path journalFolder, void (*request)())
{
    requestBindings = request;
    sessions.Configure(journalFolder);
    preferenceFile = journalFolder.empty() ? std::filesystem::path{} : journalFolder / "hud.json";
    if (preferenceFile.empty()) return;
    std::ifstream file(preferenceFile, std::ios::binary);
    if (!file) return;
    const auto saved = Json::parse(file, nullptr, false);
    if (!saved.is_object()) return;
    const auto number = [](const Json& item, float fallback, float lo, float hi) {
        if (!item.is_number()) return fallback;
        const auto value = item.get<float>();
        return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
    };
    const auto field = [&](std::string_view key) { return saved.value(key, Json{}); };
    const auto pair = [&](std::string_view key, Vec2 fallback, float low) {
        const auto value = field(key);
        if (!value.is_array() || value.size() != 2) return fallback;
        return Vec2{number(value[0], fallback.x, low, 16384), number(value[1], fallback.y, low, 16384)};
    };
    preferences.position = pair("position", defaultPosition, 0);
    preferences.size = pair("size", defaultSize, 100);
    preferences.alpha = number(field("opacity"), preferences.alpha, 0.30F, 1.0F);
    preferences.scale = number(field("scale"), 1.F, minScale, maxScale);
    const auto modifier = field("modifier");
    if (modifier.is_number_integer() && modifier >= 0 && modifier < modifierNames.size()) preferences.modifier = modifier.get<unsigned>();
    const auto hotkey = field("hotkey");
    const auto mode = field("default_mode");
    if (hotkey.is_number_integer() && hotkey >= 0 && hotkey <= 90 &&
        (hotkey == 0 || HudBindingKey(hotkey.get<unsigned>()))) preferences.key = hotkey.get<unsigned>();
    if (mode.is_number_integer() && mode >= 0 && mode < modes.size()) preferences.defaultMode = mode.get<unsigned>();
    const auto shown = field("shown");
    if (shown.is_boolean()) preferences.shown = shown.get<bool>();
    const auto summaries = field("archive_summaries"), detailed = field("archive_detailed");
    if (summaries.is_number_integer() && summaries >= 200 && summaries <= 2000) preferences.archive.summaries = summaries.get<unsigned>();
    if (detailed.is_number_integer() && detailed >= 0 && detailed <= 100) preferences.archive.detailed = detailed.get<unsigned>();
    liveMode = preferences.defaultMode;
}

bool RegisterOverlay(void (*hud)(), void (*settings)(), void (*history)())
{
    if (overlay) return true;
    if (!ui.Bind()) return false;
    overlay = ui.addWindow(hud);
    if (!overlay) return false;
    overlay->BlockUserInput.store(false);
    overlay->IsOpen.store(preferences.shown);
    const auto section = Locales().Get("menu.framework.section") + "/";
    const auto settingsPath = section + Locales().Get("menu.framework.settings");
    const auto historyPath = section + Locales().Get("menu.framework.history");
    ui.addPage(settingsPath.c_str(), settings);
    ui.addPage(historyPath.c_str(), history);
    return true;
}

bool OverlayShown() { return overlay && overlay->IsOpen.load(); }

ArchiveLimits StorageLimits() { return preferences.archive; }

void AdvanceJournalHistory()
{
    sessions.Pump();
}

void CancelOverlayInput()
{
    cancelHudKey.store(true);
    if (overlay) overlay->BlockUserInput.store(false);
}

bool DrawOverlay(const HudSnapshot& snapshot, bool nativeMenuOpen)
{
    const auto key = BindingVirtualKey(preferences.key);
    const auto* main = ui.mainWindow();
    const bool mainOpen = main && main->IsOpen.load();
    const bool wasHolding = overlay->BlockUserInput.load();
    const bool otherBlock = !wasHolding && ui.blocking();
    const bool canceled = cancelHudKey.exchange(false);
    const bool down = preferences.key && KeyDown(key);
    const bool allowed = preferences.key && !canceled && !nativeMenuOpen && !mainOpen && !otherBlock && GameHasFocus() &&
        !KeyDown(VK_MENU) && !KeyDown(VK_LWIN) && !KeyDown(VK_RWIN) &&
        (!down || HudModifiersMatch(preferences.modifier, KeyDown(VK_CONTROL), KeyDown(VK_SHIFT)));
    const auto gesture = hudKey.Update(down, allowed, GetTickCount64());
    const bool holding = gesture == HudGesture::hold;
    overlay->BlockUserInput.store(holding);
    if (nativeMenuOpen) {
        dragging = false;
        RecordLayout(false, false);
        return false;
    }
    if (gesture == HudGesture::tap) {
        liveMode = (liveMode + 1) % modes.size();
        ShowHudPage(HudPage::ranking);
    }
    const bool interactive = holding || (mainOpen && main->BlockUserInput.load());
    const bool mouseDown = interactive && ui.mouseDown(0);
    const auto* fight = snapshot.current && !(livePrevious && snapshot.previous) ? &*snapshot.current :
        snapshot.previous ? &*snapshot.previous : nullptr;
    const auto& rows = fight ? *fight : snapshot.waiting;
    if (rows.id != hudFightId || rows.start != hudFightStart || (hudPage == HudPage::member && !rows.members.contains(liveMember))) {
        hudFightId = rows.id;
        hudFightStart = rows.start;
        ShowHudPage(HudPage::ranking);
    }
    constexpr Vec2 minSize{300, 176};
    if (!mouseDown) dragging = false;
    if (dragging) {
        Vec2 mouse;
        ui.mousePosition(&mouse);
        preferences.position = {std::max(0.F, mouse.x - dragOffset.x), std::max(0.F, mouse.y - dragOffset.y)};
        dirtyLayout = true;
    }
    if (resetLayout || dragging) ui.nextPosition(preferences.position, condAlways, {});
    if (!interactive || resetLayout) ui.nextSize(Pixels(preferences.size), condAlways);
    resetLayout = false;
    ui.constrainSize(Pixels(minSize), {FLT_MAX, FLT_MAX}, nullptr, nullptr);
    ui.opacity(preferences.alpha);
    const auto baseFont = ui.fontSize();
    ui.styleColor(2, surface);           // ImGuiCol_WindowBg
    ui.styleColor(5, border);            // ImGuiCol_Border
    ui.styleVec(2, Pixels({hudInset, hudInset})); // ImGuiStyleVar_WindowPadding
    ui.styleFloat(3, 6 * preferences.scale); // ImGuiStyleVar_WindowRounding
    ui.styleFloat(4, 1);                 // ImGuiStyleVar_WindowBorderSize
    ui.styleVec(14, {0, 0});             // ImGuiStyleVar_ItemSpacing
    const int flags = noTitle | noSavedSettings | noMove | noCollapse | noFocusOnAppearing | noScrollbar | noScrollWithMouse |
        (interactive ? 0 : noInput | noResize);
    const bool visible = ui.begin(Label("hud.window").c_str(), nullptr, flags);
    if (visible) {
        if (baseFont > 0) ui.fontScale(hudFont * preferences.scale / baseFont);
        Vec2 available;
        ui.available(&available);
        available = LayoutUnits(available);
        const bool partial = snapshot.activeSeats && (snapshot.activeSeats < captureSeatCount || !snapshot.nativeHealthWrite);
        HudHeading(fight, snapshot, partial, interactive, available.x);
        if (snapshot.activeSeats) {
            const auto page = hudPage;
            const auto detail = page == HudPage::ranking ? std::vector<HudDetailRow>{} : HudDetailRows(rows, page);
            const float bodyHeight = available.y - headingHeight - enemiesHeight - footerHeight;
            const auto height = page == HudPage::member && liveMode < 4 ? skillHeight : rowHeight;
            const auto capacity = static_cast<std::size_t>(std::max(1.F, std::floor((bodyHeight - columnHeight) / height)));
            const auto pages = PageCount(page == HudPage::ranking ? rows.members.size() : detail.size(), capacity);
            hudPageIndex = std::min(hudPageIndex, pages - 1);
            const auto begin = HudCursor();
            double total{};
            if (page == HudPage::ranking) total = HudRanking(rows, interactive, available.x, capacity);
            else {
                DrawHudDetail(rows, page, detail, available.x, capacity, interactive);
                for (const auto& [id, member] : rows.members) total += Metric(member, liveMode);
            }
            const auto end = HudCursor();
            const float remaining = bodyHeight - (end.y - begin.y);
            if (remaining > 0) HudSpace({1, remaining});
            if (page == hudPage) HudPageControls(fight, page, pages, interactive, available.x - 15);
            else HudSpace({1, enemiesHeight});
            HudFooter(fight, total, interactive, available.x - 15);
        } else Text(T("hud.hint.log"));
    }
    RecordLayout(mouseDown, interactive);
    ui.end();
    ui.popStyle(4);
    ui.popColor(2);
    return visible;
}

void DrawSettings()
{
    Text(T("menu.config.title"));
    Settings();
}

void DrawHistory(const Meter& live, unsigned activeSeats)
{
    Text(T("menu.history.title"));
    PickSession();
    const Meter* view = &live;
    if (!selectedJournal.empty()) {
        switch (sessions.State()) {
        case JournalState::loading:
            Text(Locales().Format("menu.session.loading", {std::to_string(sessions.LinesRead())}));
            return;
        case JournalState::openFailed:
            Text(T("menu.session.open_failed"));
            return;
        case JournalState::damaged:
            Text(Locales().Format("menu.session.damaged", {std::to_string(sessions.LinesRead())}));
            break;
        default: break;
        }
        view = sessions.Loaded();
    } else if (!activeSeats) Text(T("hud.status.disabled"));
    else if (activeSeats < captureSeatCount) Text(T("hud.status.partial_capture"));
    const auto* fight = view ? PickFight(*view) : nullptr;
    if (!fight) {
        Text(T("menu.history.empty"));
        return;
    }
    if (detailLoad && detailLoad->ready.load(std::memory_order_acquire)) {
        if (detailLoad->session == sessions.ArchiveSession() && detailLoad->fight == fight->id) {
            if (detailLoad->data) {
                sessions.SetArchiveDetail(fight->id, std::move(*detailLoad->data));
                browserBreakdown.filtered = {};
                browserBreakdown.raw = {};
                browserBreakdown.page = eventPage = 0;
                unavailableDetail = 0;
            } else unavailableDetail = fight->id;
        }
        detailLoad.reset();
    }
    ViewPicker("menu.view.history", browserMode);
    Text(Locales().Format("menu.fight.title",
        {fight->Title(), Locales().Format("menu.unit.seconds",
            {Number(static_cast<double>(std::max(fight->end, fight->start) - fight->start) / 1000.0)})}));
    if (fight->disputedDamage > 0) Text(Locales().Format("hud.detail.disputed_damage", {Number(fight->disputedDamage)}));
    if (!fight->enemies.empty() && ui.tree(Label("hud.detail.enemies").c_str())) {
        for (const auto& [id, enemy] : fight->enemies) {
            Text(Locales().Format("hud.detail.enemy_level", {ActorName(enemy), std::to_string(enemy.level)}));
        }
        ui.treePop();
    }
    if (!fight->members.contains(browserMember)) {
        browserMember = 0;
        FightRows(*fight, browserMode, true, browserMember);
        return;
    }
    if (ui.button(Label("hud.page.back").c_str(), {})) {
        browserMember = 0;
        browserBreakdown = {};
        return;
    }
    const bool archivedDetail = view != &live && sessions.HasArchivedDetail(fight->id);
    if (archivedDetail && browserMember) {
        std::optional<std::size_t> requested;
        if (detailLoad) Text(T("menu.archive.detail_loading"));
        else if (!sessions.DetailOpen(fight->id)) {
            if (ui.button(Label("menu.archive.load_detail").c_str(), {})) requested = 0;
        } else if (sessions.DetailPages() > 1) {
            const auto page = sessions.DetailPage();
            Text(Locales().Format("menu.archive.segment", {std::to_string(page + 1), std::to_string(sessions.DetailPages())}));
            if (page && ui.button(Label("menu.archive.earlier").c_str(), {})) requested = page - 1;
            if (page + 1 < sessions.DetailPages()) {
                if (page) ui.sameLine(0, -1);
                if (ui.button(Label("menu.archive.later").c_str(), {})) requested = page + 1;
            }
        }
        if (unavailableDetail == fight->id && !requested) Text(T("menu.archive.detail_unavailable"));
        if (requested) {
            auto load = std::make_shared<DetailLoad>();
            load->database = sessions.ArchivePath();
            load->session = sessions.ArchiveSession();
            load->fight = fight->id;
            load->page = *requested;
            unavailableDetail = 0;
            auto request = std::make_unique<std::shared_ptr<DetailLoad>>(load);
            if (TrySubmitThreadpoolCallback(LoadArchivedDetail, request.get(), nullptr)) {
                request.release();
                detailLoad = std::move(load);
            } else unavailableDetail = fight->id;
        }
    }
    MemberDetails(*fight, browserMember, browserMode, archivedDetail);
}
}
