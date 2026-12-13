#include "Overlay.h"
#include "BindingIndex.h"
#include "CaptureChain.h"
#include "DetailFilter.h"
#include "HudInput.h"
#include "HudIdle.h"
#include "HudRankLayout.h"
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
    // Enhancements are optional on older hosts. Keep capture and the basic HUD independent.
    void (*gradient)(DrawList*, Vec2, Vec2, unsigned, unsigned, unsigned, unsigned){};
    void (*line)(DrawList*, Vec2, Vec2, unsigned, float){};
    void (*triangle)(DrawList*, Vec2, Vec2, Vec2, unsigned){};
    void (*itemWidth)(float){};
    unsigned (*widgetId)(const char*){};
    bool (*editing)(unsigned){};
    bool (*child)(const char*, Vec2, int, int){};
    void (*endChild)(){};
    float (*scrollY)(){};
    void (*nextScroll)(Vec2){};
    void (*contentSize)(Vec2){};
    bool Bind()
    {
        const auto module = GetModuleHandleW(L"SKSEMenuFramework.dll");
        if (!module) return false;
#define BIND(result, member, symbol, ...) \
        member = reinterpret_cast<decltype(member)>(GetProcAddress(module, #symbol)); \
        if (!member) return false;
        frameCount = reinterpret_cast<decltype(frameCount)>(GetProcAddress(module, "igGetFrameCount"));
#define METER_OPTIONAL(member, symbol) member = reinterpret_cast<decltype(member)>(GetProcAddress(module, #symbol))
        METER_OPTIONAL(gradient, ImDrawList_AddRectFilledMultiColor);
        METER_OPTIONAL(line, ImDrawList_AddLine);
        METER_OPTIONAL(triangle, ImDrawList_AddTriangleFilled);
        METER_OPTIONAL(itemWidth, igSetNextItemWidth);
        METER_OPTIONAL(widgetId, igGetID_Str);
        METER_OPTIONAL(editing, igTempInputIsActive);
        METER_OPTIONAL(child, igBeginChild_Str);
        METER_OPTIONAL(endChild, igEndChild);
        METER_OPTIONAL(scrollY, igGetScrollY);
        METER_OPTIONAL(nextScroll, igSetNextWindowScroll);
        METER_OPTIONAL(contentSize, igSetNextWindowContentSize);
#undef METER_OPTIONAL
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
constexpr Vec2 defaultPosition{26, 140}, defaultSize{564, 324};
constexpr float minScale = 0.75F, maxScale = 2.0F;

struct CompactLayout {
    Vec2 position{-1,-1};
    float width{};
};
constexpr CompactLayout smallDefault{{-1,-1},306}, microDefault{{-1,-1},238};
constexpr std::array idleLabels{"menu.idle.always","menu.idle.small","menu.idle.micro","menu.idle.hide"};
constexpr std::array shapeLabels{"hud.shape.full","hud.shape.small","hud.shape.micro"};
constexpr Id playerRef = 0x14;
HudIdle idleHud;
HudMotion hudMotion;
bool resizingCompact{};
float resizeOffset{};
struct Preferences {
    CompactLayout small{smallDefault}, micro{microDefault};
    HudDisplay display;
    Id pin{};
    std::string pinName;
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
std::size_t hudFirstRow{};
bool resetScroll{true};
float resolutionScale{1.F};
Vec2 clientSize{};
float motionScale = 1.F, drawAlpha = 1.F;
float HudScale() { return resolutionScale * preferences.scale * motionScale; }
unsigned Faded(unsigned color)
{
    if (drawAlpha >= 1) return color;
    return (color & 0xffffffu) | (static_cast<unsigned>((color >> 24) * drawAlpha + .5F) << 24);
}

void SetClientSize(Vec2 size)
{
    if (size.x < 640 || size.y < 480 || (size.x == clientSize.x && size.y == clientSize.y)) return;
    clientSize = size;
    resolutionScale = std::clamp(std::min(size.x / 1920.F, size.y / 1080.F), .85F, 2.F);
    resetLayout = resetScroll = true;
}

void RefreshClientSize()
{
    static ULONGLONG next{};
    const auto now = GetTickCount64();
    if (now < next) return;
    next = now + 750;
    DWORD pid{};
    const auto window = GetForegroundWindow();
    GetWindowThreadProcessId(window, &pid);
    RECT rect{};
    if (pid == GetCurrentProcessId() && GetClientRect(window, &rect))
        SetClientSize({static_cast<float>(rect.right), static_cast<float>(rect.bottom)});
}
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
    hudFirstRow = 0;
    resetScroll = true;
}

JournalHistory sessions;
bool listed{}, scanFailed{};
std::filesystem::path selectedJournal;
unsigned selectedFight{}, browserMode{};
Id browserMember{};
std::size_t eventPage{};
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
    return Locales().Format(skill.applications ? "detail.applications" : skill.OnlyTicks() ? "detail.tick_count" : "detail.event_count",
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
    return actor.name.empty() ? Locales().Format("combat.actor.unnamed", {std::to_string(actor.RuntimeId())}) : actor.name;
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
        for (const auto& [key, value] : member.resources)
            if (key != "health/loss/summon_zero") total += value;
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
        if (key == "health/loss/summon_zero") continue;  // Evidence only, not the owner's loss.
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
    if (skill.recipients == 1u || skill.recipients == 2u)
        return Locales().Resolve(skill.DisplayText(), skill.name);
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
        {"layout_revision", 4}, {"combat_mode", static_cast<unsigned>(preferences.display.combat)},
        {"report_mode", static_cast<unsigned>(preferences.display.report)},
        {"idle_mode", static_cast<unsigned>(preferences.display.idle)},
        {"report_seconds", preferences.display.reportSeconds}, {"peek_seconds", preferences.display.peekSeconds},
        {"micro_actor", preferences.pin}, {"micro_name", preferences.pinName},
        {"small_position", {preferences.small.position.x,preferences.small.position.y}}, {"small_width",preferences.small.width},
        {"micro_position", {preferences.micro.position.x,preferences.micro.position.y}}, {"micro_width",preferences.micro.width}, {"opacity", preferences.alpha}, {"scale", preferences.scale},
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

constexpr unsigned Color(unsigned r, unsigned g, unsigned b, unsigned a = 255)
{
    return r | (g << 8) | (b << 16) | (a << 24);
}

constexpr unsigned ink = Color(243, 245, 242), muted = Color(178, 197, 206), border = Color(73, 91, 101);
constexpr unsigned surface = Color(10, 17, 24), headerFill = Color(25, 38, 49), brass = Color(239, 205, 147);
constexpr unsigned rowFill = Color(18, 29, 38), alternateFill = Color(21, 33, 43);
constexpr unsigned hoverFill = Color(46, 65, 76), selectionFill = Color(55, 72, 80);
constexpr unsigned activeSignal = Color(121, 229, 194);
constexpr std::array accents{Color(139, 212, 255), Color(255, 159, 131), Color(123, 234, 184),
    Color(119, 219, 222), Color(204, 182, 255)};
constexpr std::array series{Color(105, 193, 250), Color(121, 220, 185), Color(192, 164, 252),
    Color(246, 173, 116), Color(246, 151, 177), Color(123, 212, 220),
    Color(223, 207, 126), Color(154, 184, 250)};

// Allocate before sorting so changing ranks never swaps the colours.
struct RankedMember {
    const Member* member;
    unsigned hue;
    const Member* operator->() const { return member; }
    const Member& operator*() const { return *member; }
};

std::vector<RankedMember> Ranking(const Encounter& fight, unsigned mode)
{
    std::vector<RankedMember> ranked;
    ranked.reserve(fight.members.size());
    for (const auto& [id, member] : fight.members)
        ranked.push_back({&member, series[ranked.size() % series.size()]});
    std::ranges::stable_sort(ranked, std::greater{}, [mode](RankedMember entry) { return Metric(*entry, mode); });
    return ranked;
}

unsigned Tint(unsigned color, unsigned alpha) { return (color & 0xffffffu) | (alpha << 24); }

void Wash(DrawList* list, Vec2 a, Vec2 b, unsigned from, unsigned to)
{
    if (b.x <= a.x || b.y <= a.y) return;
    if (ui.gradient) ui.gradient(list, a, b, Faded(from), Faded(to), Faded(to), Faded(from));
    else ui.rectangle(list, a, b, Faded(from), 0, 0);
}

// A raised fist drawn on a 22-unit grid. Finger gaps stay transparent even on
// hosts that lack line drawing or a symbol font.
void Fist(DrawList* list, Vec2 center, float radius, unsigned color)
{
    const auto unit = radius / 11;
    const auto block = [&](float x, float y, float right, float bottom, float round = 0.F) {
        ui.rectangle(list, {center.x+(x-11)*unit, center.y+(y-11)*unit},
            {center.x+(right-11)*unit, center.y+(bottom-11)*unit}, Faded(color), round*unit, 0);
    };
    block(3, 2, 6.5F, 8, 1);
    block(7.5F, 0, 11, 8, 1);
    block(12, 1, 15.5F, 8.5F, 1);
    block(16.5F, 3, 20, 9.5F, 1);
    block(1, 9, 11, 12, 1);
    block(1, 10, 5, 14, 1);
    block(2, 12, 7, 15, 1);
    block(3, 13, 8, 16, 1);
    block(12, 10, 17, 14, 1);
    block(16, 11, 20, 14, 1);
    block(11, 12, 19, 15, 1);
    block(10, 13.5F, 18, 16, 1);
    block(4, 15, 17, 17, 1);
    block(5, 16, 16, 18, 1);
    block(6, 19, 16, 22, .6F);
}

void Band(DrawList* list, Vec2 a, Vec2 b, float fraction, unsigned hue, bool hovered, float scale)
{
    ui.rectangle(list, a, b, Faded(hovered ? hoverFill : rowFill), 0, 0);
    if (fraction <= 0) return;
    const auto edge = std::lerp(a.x, b.x, std::min(1.F, fraction));
    Wash(list, a, {edge, b.y}, Tint(hue, 79), Tint(hue, 36));
    ui.rectangle(list, a, {std::min(a.x + 3*scale, edge), b.y}, Faded(hue), 0, 0);
    ui.rectangle(list, {a.x, b.y-scale}, {edge,b.y}, Faded(Tint(hue, 105)), 0, 0);
}

float Room()
{
    Vec2 available;
    ui.available(&available);
    return available.x;
}

float Measure(std::string_view text)
{
    Vec2 size;
    ui.textSize(&size, text.data(), text.data()+text.size(), false, -1);
    return size.x;
}

// Limit the theme to the two pages. The framework owns the outer window.
struct MenuSheet {
    bool child{};
    explicit MenuSheet(const char* id)
    {
        RefreshClientSize();
        child = ui.child && ui.endChild;
        const float em = child ? std::max(ui.fontSize(), 16*resolutionScale) : ui.fontSize();
        ui.styleVec(2, {em, em * .75F});
        ui.styleVec(11, {em * .65F, em * .34F});
        ui.styleVec(14, {em * .65F, em * .60F});
        ui.styleFloat(12, em * .30F); // FrameRounding
        ui.styleColor(0, ink);
        ui.styleColor(3, surface);
        ui.styleColor(4, rowFill);
        ui.styleColor(5, border);
        ui.styleColor(7, Color(29, 44, 56));
        ui.styleColor(8, hoverFill);
        ui.styleColor(9, selectionFill);
        ui.styleColor(18, brass);
        ui.styleColor(19, brass);
        ui.styleColor(20, Color(255, 225, 171));
        ui.styleColor(21, Color(29, 44, 56));
        ui.styleColor(22, Color(69, 92, 107));
        ui.styleColor(23, Color(91, 90, 81));
        ui.styleColor(24, headerFill);
        ui.styleColor(25, hoverFill);
        ui.styleColor(26, selectionFill);
        if (child) {
            ui.child(id, {}, 1 << 1, noSavedSettings); // AlwaysUseWindowPadding
            ui.fontScale(1);
            if (ui.fontSize() > 0 && em > ui.fontSize()) ui.fontScale(em / ui.fontSize());
        }
    }
    ~MenuSheet()
    {
        if (child) ui.endChild();
        ui.popColor(16);
        ui.popStyle(4);
    }
};

// Menu controls use the framework's native focus and activation behavior.
// Dimensions are in menu font units, independent of the floating meter scale.
enum class MenuMark { none, reset, refresh, edit, remove, back, next, keys, archive, clock, check, alert };

void MenuIcon(MenuMark mark, Vec2 center, unsigned color)
{
    if (!ui.line || mark == MenuMark::none) return;
    const float u = ui.fontSize() / 16;
    auto* list = ui.drawList();
    auto line = [&](float x, float y, float a, float b) {
        ui.line(list, {center.x+x*u, center.y+y*u}, {center.x+a*u, center.y+b*u}, color, 1.5F*u);
    };
    auto box = [&](float x, float y, float a, float b) {
        line(x,y,a,y); line(a,y,a,b); line(a,b,x,b); line(x,b,x,y);
    };
    switch (mark) {
    case MenuMark::keys:
        box(-9,-6,9,6);
        for (float i = -6; i <= 6; i += 3) { line(i,-3,i+1,-3); line(i,0,i+1,0); }
        line(-4,3,4,3);
        break;
    case MenuMark::archive:
        box(-8,-7,8,-3); box(-7,-3,7,7); line(-3,0,3,0);
        break;
    case MenuMark::edit:
        line(-6,6,-5,2); line(-5,2,3,-6); line(3,-6,6,-3);
        line(6,-3,-2,5); line(-2,5,-6,6); line(1,-4,4,-1);
        break;
    case MenuMark::remove:
        line(-4,-4,4,4); line(4,-4,-4,4);
        break;
    case MenuMark::back:
    case MenuMark::next: {
        const float d = mark == MenuMark::back ? -1.F : 1.F;
        line(-2*d,-5,3*d,0); line(3*d,0,-2*d,5);
        break;
    }
    case MenuMark::check:
        line(-6,0,-2,4); line(-2,4,6,-5);
        break;
    case MenuMark::alert:
        line(0,-6,0,2); line(0,4,0,6);
        break;
    case MenuMark::clock:
    case MenuMark::reset:
    case MenuMark::refresh: {
        const float d = mark == MenuMark::refresh ? -1.F : 1.F;
        const int segments = mark == MenuMark::clock ? 16 : 13;
        for (int i = 0; i < segments; ++i) {
            const float t = (i + 10) * .39269908F, end = t + .39269908F;
            line(d*6*std::cos(t),6*std::sin(t),d*6*std::cos(end),6*std::sin(end));
        }
        if (mark == MenuMark::clock) { line(0,-4,0,0); line(0,0,3,2); }
        else { line(-5*d,-7,-5*d,-3); line(-5*d,-3,-1*d,-3); }
        break;
    }
    default: break;
    }
}

float MenuSpan() { return std::min(Room(), ui.fontSize()*42); }

void MenuTip(std::string_view tip)
{
    if (tip.empty() || !ui.hovered(0) || !ui.beginTooltip()) return;
    ui.pushWrap(ui.fontSize()*28);
    Text(tip);
    ui.popWrap();
    ui.endTooltip();
}

float ActionWidth(std::string_view caption, MenuMark icon)
{
    return std::ceil(Measure(caption) + ui.fontSize() * (icon != MenuMark::none && ui.line ? 2.75F : 1.5F));
}

bool MenuButton(const char* id, MenuMark icon = MenuMark::none, float width = 0,
    std::string_view caption = {}, bool primary = false, bool recording = false)
{
    if (caption.empty()) caption = T(id);
    const auto em = ui.fontSize();
    const float w = std::max(1.F, std::min(Room(), width > 0 ? width : ActionWidth(caption, icon)));
    const float h = em*1.9F;
    const float label = Measure(caption);
    const bool symbol = ui.line && icon != MenuMark::none && w >= label + em*1.8F;
    const float gap = symbol ? em*1.25F : 0.F;
    Vec2 pos;
    ui.cursor(&pos);
    const auto tone = recording ? surface : primary ? brass : ink;
    ui.styleFloat(13, 1); // FrameBorderSize
    ui.styleColor(5, primary ? brass : Color(64,85,100));
    ui.styleColor(21, recording ? brass : primary ? Color(50,44,35) : Color(23,36,47));
    ui.styleColor(22, recording ? brass : primary ? Color(72,60,43) : hoverFill);
    ui.styleColor(23, recording ? brass : primary ? Color(89,70,42) : selectionFill);
    ui.styleColor(0, tone);
    const bool fits = label + em*.6F <= w;
    const auto name = (fits ? std::string{} : std::string(caption)) + "###" + id;
    const bool clicked = ui.button(name.c_str(), {w,h});
    ui.popColor(5);
    ui.popStyle(1);
    if (fits) {
        const float x = pos.x + (w-label-gap)*.5F;
        if (symbol) MenuIcon(icon, {x+em*.46F, pos.y+h*.5F}, primary ? tone : muted);
        ui.paintText(ui.drawList(), {x+gap, pos.y+(h-em)*.5F}, tone, caption.data(), caption.data()+caption.size());
    } else MenuTip(caption);
    return clicked;
}

bool Section(std::string_view title, MenuMark mark = MenuMark::none, const char* action = nullptr,
    MenuMark icon = MenuMark::none, bool spaced = false)
{
    const float em = ui.fontSize();
    if (spaced) ui.dummy({1, em*.12F});
    Vec2 p;
    ui.cursor(&p);
    const float w = MenuSpan(), y = p.y + em*.95F;
    auto* list = ui.drawList();
    if (mark == MenuMark::none || !ui.line) Fist(list, {p.x+em*.6F, y}, em*.58F, brass);
    else MenuIcon(mark, {p.x+em*.6F, y}, brass);
    const float x = p.x + em*1.7F;
    const float actionWidth = action ? ActionWidth(T(action), icon) : 0;
    const float ruleStart = x + Measure(title) + em;
    const bool inlineAction = action && ruleStart + actionWidth + em < p.x + w;
    if (ruleStart-em <= p.x+w) {
        ui.paintText(list, {x, y-em*.5F}, brass, title.data(), title.data()+title.size());
        const float end = p.x + w - (inlineAction ? actionWidth + em : 0.F);
        Wash(list, {ruleStart,y}, {end,y+1}, Tint(brass,110), Tint(brass,25));
        ui.dummy({1,em*1.9F});
    } else {
        ui.dummy({em*1.7F,em});
        ui.sameLine(0,0);
        ui.pushWrap(0);
        Text(title);
        ui.popWrap();
    }
    if (!action) return false;
    if (inlineAction) ui.sameLine(0, w-actionWidth-1);
    return MenuButton(action, icon);
}

void Note(std::string_view note)
{
    ui.styleColor(0, muted);
    ui.pushWrap(0);
    Text(note);
    ui.popWrap();
    ui.popColor(1);
}

std::string Field(std::string_view key, std::string_view label = {}, float minControl = 0)
{
    const float width = MenuSpan(), em = ui.fontSize();
    const float axis = std::floor(std::min(width * .40F, em * 14));
    if (label.empty()) label = T(key);
    const float length = Measure(label);
    if (width > em*22 && length+em < axis && width-axis >= minControl) {
        Vec2 p;
        ui.cursor(&p);
        ui.paintText(ui.drawList(), {p.x, p.y + em*.34F}, ink, label.data(), label.data()+label.size());
        ui.dummy({axis, em});
        ui.sameLine(0, 0);
    } else Note(label);
    if (ui.itemWidth && !minControl) ui.itemWidth(std::min(Room(), em * 28));
    return "###" + std::string(key);
}

bool MenuCombo(const std::string& id, const char* preview)
{
    const float em = ui.fontSize(), width = std::min(Room(), em*28);
    if (!ui.line || !ui.itemWidth || Measure(preview) + em*3 > width) return ui.combo(id.c_str(), preview, 0);
    // Keep the arrow on the parent draw list when BeginCombo opens a popup.
    Vec2 p;
    ui.cursor(&p);
    auto* parent = ui.drawList();
    const bool open = ui.combo(id.c_str(), preview, 1 << 5); // NoArrowButton
    const float x = p.x + width - em, y = p.y + em*.84F, d = open ? -1.F : 1.F;
    for (float side : {-1.F,1.F})
        ui.line(parent, {x+em*.30F*side,y-em*.12F*d}, {x,y+em*.15F*d}, open ? brass : muted, em*.1F);
    return open;
}

void ViewPicker(std::string_view key, unsigned& mode)
{
    if (!MenuCombo(Field(key), T(metricNames[mode]))) return;
    for (unsigned i = 0; i < modes.size(); ++i) {
        if (ui.select(Label(metricNames[i]).c_str(), mode == i, 0, {})) mode = i;
    }
    ui.endCombo();
}

void FightRows(const Encounter& fight, unsigned mode, bool interactive, Id& selected)
{
    const auto ranked = Ranking(fight, mode);
    const auto top = ranked.empty() ? 0.0 : Metric(*ranked.front(), mode);
    const auto seconds = fight.RateSeconds(mode == 2);
    const char* rateKey = mode == 0 ? "hud.column.damage.rate" : mode == 2 ? "hud.column.healing.rate" : nullptr;
    if (!ui.table("##ranking", 3, rowBackground | stretchProportional, {}, 0)) return;
    ui.columnSetup(T("hud.column.member"), widthStretch, 1.15F, 0);
    ui.columnSetup(T(totals[mode]), widthStretch, 1.2F, 0);
    ui.columnSetup(T(peaks[mode]), widthStretch, 1.35F, 0);
    ui.nextRow(0, 0);
    ui.styleColor(0, muted);
    for (auto key : {"hud.column.member", totals[mode], peaks[mode]}) {
        ui.nextColumn();
        Text(T(key));
    }
    ui.popColor(1);
    for (const auto member : ranked) {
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
        Vec2 origin;
        ui.cursor(&origin);
        const float width = Room(), em = ui.fontSize();
        Band(ui.drawList(), origin, {origin.x + width, origin.y+1.55F*em}, top > 0 ? static_cast<float>(value/top) : 0,
            member.hue, false, em/16);
        const auto x = std::max(0.F, width - Measure(bar) - .5F*em);
        ui.paintText(ui.drawList(), {origin.x+x,origin.y+.25F*em}, ink, bar.data(), bar.data()+bar.size());
        ui.dummy({1, em*1.55F});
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

std::pair<std::size_t, std::size_t> EventPage(std::size_t count, std::size_t& page)
{
    constexpr std::size_t perPage = 24;
    const auto pages = std::max<std::size_t>(1, (count + perPage - 1) / perPage);
    page = std::min(page, pages - 1);
    if (pages > 1) {
        if (page > 0) {
            if (MenuButton("menu.page.previous", MenuMark::back)) --page;
            ui.sameLine(0, -1);
        }
        if (page + 1 < pages) {
            if (MenuButton("menu.page.next", MenuMark::next)) ++page;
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
        if (MenuCombo(Field(title), selected.c_str())) {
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
    const bool timed = std::ranges::any_of(skills, [](const auto* entry) { return entry->second.applications != 0; });
    if (!skills.empty() && ui.table("##member-skills", (damage ? 8 : 7) + timed, rowBackground | stretchProportional, {}, 0)) {
        ui.columnSetup(T("menu.breakdown.skills"), widthStretch, 2.6F, 0);
        for (auto key : {"menu.breakdown.total", "menu.breakdown.share", "menu.breakdown.count",
                 "menu.breakdown.average", "menu.breakdown.minimum", "menu.breakdown.maximum"})
            ui.columnSetup(T(key), widthStretch, 1.0F, 0);
        if (timed) ui.columnSetup(T("detail.layer_time"), widthStretch, 1.3F, 0);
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
            if (timed) {
                ui.nextColumn();
                Text(skill.applications && skill.durationMs ? Locales().Format("detail.span", {Number(skill.durationMs / 1000.0)}) : T("detail.no_data"));
                if (skill.applications && ui.hovered(0) && ui.beginTooltip()) {
                    Text(T("detail.layer_hint"));
                    ui.endTooltip();
                }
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
    if (MenuButton("menu.breakdown.clear", MenuMark::remove)) {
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
    }, mode >= 2, true);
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
        const auto layer = index.layers.find(row.value("effect_run", std::uint64_t{}));
        const auto* run = layer == index.layers.end() ? nullptr : &layer->second;
        auto title = Locales().Format("menu.breakdown.event", {seconds(row), name, nameOf(SettlementSource(row)),
            nameOf(row.value("target", 0u)), Number(run ? run->amount : std::abs(row.value("delta", 0.0)))});
        if (run && run->last > run->first)
            title += " · " + Locales().Format("detail.span", {Number((run->last - run->first) / 1000.0)});
        if (ui.tree((title + "###settlement" + std::to_string(row.value("seq", std::uint64_t{}))).c_str())) {
            ui.pushWrap(0);
            Text(row.dump(-1, ' ', false, Json::error_handler_t::replace));
            if (run && run->lastRow != index.rows[i])
                Text(fight.events[run->lastRow].dump(-1, ' ', false, Json::error_handler_t::replace));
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
    if (member.selfDamage) Text(Locales().Format("hud.detail.self_damage", {Number(member.selfDamage)}));
    Text(Locales().Format("hud.detail.unknown", {Number(member.unknownLoss), Number(member.unknownGain)}));
    if (mode == 4) {
        for (const auto& [key, amount] : member.resources) {
            Text(Locales().Format("hud.resource.amount", {ResourceLabel(key), Number(amount)}));
            member.VisitWriters(key, [](const auto& module, std::string_view method, double part) {
                Text(Locales().Format("hud.resource.writer_amount", {Locales().WriterLabel(module, method), Number(part)}));
            });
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

void PickSession(bool refresh)
{
    if (refresh || !listed) {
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
    if (!MenuCombo(Field("menu.session.label"), current.c_str())) return;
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
    if (!selected || !MenuCombo(Field("menu.fight.label"), selected->Title().c_str())) return selected;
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
    if (MenuCombo(Field("menu.config.hotkey"), FunctionKey(preferences.key).c_str())) {
        for (unsigned key = 0; key <= 12; ++key) {
            if (ui.select(FunctionKey(key).c_str(), preferences.key == key, 0, {})) {
                preferences.key = key;
                hudKey.Update(true, false, GetTickCount64());
                SavePreferences();
            }
        }
        ui.endCombo();
    }
    if (preferences.key && MenuCombo(Field("menu.config.modifier"), T(modifierNames[preferences.modifier]))) {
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

float BindingActionWidth()
{
    return std::max(ActionWidth(T("menu.key.clear"), MenuMark::remove),
        ActionWidth(T("menu.binding.check"), MenuMark::refresh));
}

// If the two actions would split, stack the label above both of them.
float BindingField(const char* key, float needed)
{
    Field(key, {}, std::max(needed, ui.fontSize()*11) + ui.fontSize()*.6F + BindingActionWidth());
    return std::min(Room(), ui.fontSize()*28);
}

void BindingNote(float start, float width, std::string_view message)
{
    Vec2 left;
    ui.cursor(&left);
    if (start > left.x && Measure(message) <= width) {
        ui.dummy({start-left.x,1});
        ui.sameLine(0,0);
    }
    Note(message);
}

void DrawBindingRecorder()
{
    static HudKeyRecorder recorder;
    const int frame = ui.frameCount();
    const bool active = recorder.Active();
    const auto caption = active ? Locales().Get("menu.key.wait") :
        preferences.key ? Hotkey(preferences.key) : Locales().Get("menu.key.assign");
    const float em = ui.fontSize(), gap = em*.6F, action = BindingActionWidth();
    const float needed = std::max(ActionWidth(caption, MenuMark::edit), ActionWidth(T("menu.key.wait"), MenuMark::edit));
    const float width = BindingField("menu.key.label", needed);
    const bool pair = preferences.key && width >= action + gap + needed;
    Vec2 origin;
    ui.cursor(&origin);
    const bool click = MenuButton("meterBind", MenuMark::edit, pair ? width-gap-action : width, caption, true, active);
    if (!active) MenuTip(T("menu.key.help"));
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
        if (pair) ui.sameLine(0, gap);
        if (MenuButton("menu.key.clear", MenuMark::remove, pair ? action : width)) {
            recorder.Cancel();
            preferences.key = preferences.modifier = 0;
            hudKey.Update(true, false, GetTickCount64());
            SavePreferences();
        }
    }
    if (recorder.Active() || preferences.key) {
        const auto* hint = T(recorder.Active() ? "menu.key.help" : "menu.config.hotkey.gestures");
        BindingNote(origin.x, width, hint);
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
    std::vector<std::string> matches;
    bool partial = false, exact = false;
    if (!bindingsPending && bindingIndex && !reopened) {
        const auto thread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
        const auto scan = MapVirtualKeyExW(BindingVirtualKey(preferences.key), MAPVK_VK_TO_VSC_EX, GetKeyboardLayout(thread));
        for (const auto& item : bindingIndex->rows) {
            const auto match = item.Match(scan, preferences.modifier);
            if (match == BindingMatch::none) continue;
            exact |= match == BindingMatch::exact;
            std::string action;
            switch (item.source) {
            case BindingSource::gameplay: action = Locales().Format("menu.binding.game", {item.action}); break;
            case BindingSource::framework: action = T("menu.binding.framework"); break;
            case BindingSource::lifecast: action = T(item.defaultOnly ? "menu.binding.lifecast_default" : "menu.binding.lifecast"); break;
            case BindingSource::quickslot: action = Locales().Format("menu.binding.quickslot", {item.action}); break;
            }
            matches.push_back(Locales().Format(match == BindingMatch::exact ? "menu.binding.conflict" : "menu.binding.possible",
                {Hotkey(preferences.key), action}));
        }
        partial = !scan || !bindingIndex->gameplayAvailable || bindingIndex->incomplete;
    }
    const bool pending = bindingsPending || !bindingIndex || reopened;
    const std::string_view status = T(pending ? "menu.binding.checking" : exact ? "menu.binding.taken" :
        !matches.empty() ? "menu.binding.found" :
        partial ? "menu.binding.incomplete" : "menu.binding.no_match");
    const bool warn = !matches.empty() || partial;
    const auto tone = pending ? muted : exact ? accents[1] : warn ? brass : activeSignal;
    const float em = ui.fontSize(), gap = em*.6F, action = BindingActionWidth();
    const float size = Measure(status) + em*1.5F;
    const float width = BindingField("menu.binding.label", size);
    Vec2 origin;
    ui.cursor(&origin);
    const bool pair = size + gap + action <= width;
    if (size <= width) {
        const auto p = origin;
        if (!pending) MenuIcon(warn ? MenuMark::alert : MenuMark::check, {p.x+em*.55F,p.y+em*.95F}, tone);
        ui.paintText(ui.drawList(), {p.x+(pending || !ui.line ? 0 : em*1.4F),p.y+em*.45F},
            tone, status.data(), status.data()+status.size());
        ui.dummy({pair ? width-gap-action : width,em*1.9F});
        MenuTip(T("menu.binding.coverage"));
    } else Note(status);
    if (pair) ui.sameLine(0,gap);
    const bool refresh = MenuButton("menu.binding.check", MenuMark::refresh, pair ? action : width);
    MenuTip(T("menu.binding.coverage"));
    if (!bindingsPending && (reopened || refresh || !bindingIndex)) {
        bindingsPending = true;
        requestBindings();
    }
    if (!matches.empty() && partial) matches.emplace_back(T("menu.binding.incomplete"));
    for (const auto& message : matches) BindingNote(origin.x, width, message);
}

bool MeterSwitch(bool value)
{
    const auto id = Field("menu.config.visible");
    Vec2 pos;
    ui.cursor(&pos);
    const auto em = ui.fontSize();
    const auto clicked = ui.invisible(id.c_str(), {em*2.8F, em*1.68F}, 0);
    const auto on = clicked != value;
    const float y = pos.y + em*.84F;
    const auto x = pos.x + (on ? 2.09F : .71F) * em;
    auto* list = ui.drawList();
    ui.rectangle(list, {pos.x, y-.67F*em}, {pos.x+2.8F*em, y+.67F*em},
        on ? (ui.hovered(0) ? Color(255,226,172) : brass) : (ui.hovered(0) ? border : selectionFill), em, 0);
    ui.rectangle(list, {x-em*.47F, y-em*.47F}, {x+em*.47F, y+em*.47F}, on ? surface : ink, em, 0);
    return clicked;
}

bool MeterSlider(std::string_view key, float& value, float low, float high, bool seconds = false)
{
    const auto id = Field(key);
    const float em = ui.fontSize();
    if (!ui.itemWidth || Room() < 10*em || !ui.editing || !ui.widgetId || ui.editing(ui.widgetId(id.c_str())))
        return ui.slider(id.c_str(), &value, low, high, seconds ? "%.0f" : "%.0f%%", 0);
    const auto width = std::min(Room(), em*28);
    const auto rail = width - em*4;
    Vec2 p;
    ui.cursor(&p);
    const auto y = p.y + em*.84F;
    const auto inset = em*.36F;
    const float x = p.x+inset + (rail-2*inset)*std::clamp((value-low)/(high-low), 0.F, 1.F);
    auto* list = ui.drawList();
    ui.rectangle(list, {p.x, y-2}, {p.x+rail, y+2}, border, 2, 0);
    ui.rectangle(list, {p.x, y-2}, {x, y+2}, brass, 2, 0);
    // Keep the framework's slider hit testing, keyboard input and Ctrl-click editing.
    for (int color : {0,7,8,9,19,20}) ui.styleColor(color, 0);
    ui.itemWidth(rail);
    const bool changed = ui.slider(id.c_str(), &value, low, high, seconds ? "%.0f" : "%.0f%%", 0);
    ui.popColor(6);
    if (!std::isfinite(value)) return false;
    value = std::clamp(value, low, high);
    const auto tone = ui.hovered(0) ? ink : brass;
    ui.rectangle(list, {x-inset,y-inset}, {x+inset,y+inset}, tone, inset, 0);
    const auto digits = std::to_string(static_cast<int>(std::round(value)));
    const auto caption = seconds ? digits : Locales().Format("number.percent", {digits});
    ui.paintText(list, {p.x+width-Measure(caption), y-em*.5F}, ink, caption.data(), caption.data()+caption.size());
    return changed;
}

void IdleSettings(const Meter& live)
{
    Section(T("menu.idle.title"), MenuMark::clock, nullptr, MenuMark::none, true);
    const auto choose = [](std::string_view key, HudShape& value) {
        if (!MenuCombo(Field(key), T(idleLabels[static_cast<unsigned>(value)]))) return;
        for (unsigned i = 0; i < idleLabels.size(); ++i) {
            const auto shape = static_cast<HudShape>(i);
            if (ui.select(Label(idleLabels[i]).c_str(), shape == value, 0, {})) {
                value = shape;
                SavePreferences();
            }
        }
        ui.endCombo();
    };
    const auto duration = [](std::string_view key, unsigned& value) {
        float seconds = static_cast<float>(value);
        if (!MeterSlider(key, seconds, 1, 120, true) || !std::isfinite(seconds)) return;
        const auto next = static_cast<unsigned>(std::clamp(std::round(seconds), 1.F, 120.F));
        if (value != next) {
            value = next;
            SavePreferences();
        }
    };
    auto& display = preferences.display;
    choose("menu.idle.combat", display.combat);
    choose("menu.idle.report", display.report);
    duration("menu.idle.delay", display.reportSeconds);
    choose("menu.idle.mode", display.idle);
    duration("menu.idle.peek", display.peekSeconds);
    Note(T("menu.idle.hint"));
    const auto preview = preferences.pin == playerRef ? T("menu.idle.player") :
        !preferences.pin || preferences.pinName.empty() ? T("menu.idle.top") : preferences.pinName.c_str();
    if (MenuCombo(Field("menu.idle.pin"), preview)) {
        const auto option = [](Id id, const std::string& name) {
            const auto label = name + "###pin" + std::to_string(id);
            if (!ui.select(label.c_str(), id == preferences.pin, 0, {})) return;
            preferences.pin = id;
            preferences.pinName = id && id != playerRef ? name : std::string{};
            SavePreferences();
        };
        option(0, T("menu.idle.top"));
        option(playerRef, T("menu.idle.player"));
        for (const auto& [id, actor] : live.Roster())
            if (actor.RuntimeId() != playerRef) option(actor.RuntimeId(), ActorName(actor));
        ui.endCombo();
    }
    MenuTip(T("menu.idle.pin_hint"));
    Note(T("menu.idle.resize"));
}

void Settings(const Meter& live)
{
    if (Section(T("menu.design.meter"), MenuMark::none, "menu.design.reset", MenuMark::reset)) {
        preferences.small = smallDefault;
        preferences.micro = microDefault;
        preferences.position = defaultPosition;
        preferences.size = defaultSize;
        preferences.scale = 1.F;
        resetLayout = true;
        SavePreferences();
    }
    MenuTip(T("menu.config.reset_layout"));
    const auto languageLabel = Field("menu.config.language", Locales().LanguageControl("menu.config.language"));
    const auto& packs = Locales().Packs();
    if (MenuCombo(languageLabel, packs.find(Locales().Language())->second.name.c_str())) {
        for (const auto& [id, pack] : packs) {
            const auto name = pack.name + "###lang" + id;
            if (ui.select(name.c_str(), id == Locales().Language(), 0, {})) {
                saveFailed = !Locales().Select(id);
            }
        }
        ui.endCombo();
    }
    if (MeterSwitch(preferences.shown)) {
        SetVisible(!preferences.shown);
        SavePreferences();
    }
    const auto previous = preferences.defaultMode;
    ViewPicker("menu.config.default_view", preferences.defaultMode);
    if (preferences.defaultMode != previous) {
        liveMode = preferences.defaultMode;
        ShowHudPage(HudPage::ranking);
        SavePreferences();
    }
    float percent = preferences.scale * 100.F;
    if (MeterSlider("menu.config.scale", percent, minScale * 100, maxScale * 100)
        && std::isfinite(percent)) {
        resetScroll = true;
        preferences.scale = std::clamp(std::round(percent) / 100.F, minScale, maxScale);
        resetLayout = true;
        SavePreferences();
    }
    MenuTip(T("menu.design.scale_hint"));
    float opacity = preferences.alpha * 100.F;
    if (MeterSlider("menu.config.opacity", opacity, 30.F, 100.F) && std::isfinite(opacity)) {
        preferences.alpha = std::clamp(opacity / 100.F, .30F, 1.F);
        SavePreferences();
    }
    IdleSettings(live);
    Section(T("menu.design.keys"), MenuMark::keys, nullptr, MenuMark::none, true);
    if (ui.frameCount) DrawBindingRecorder();
    else LegacyBindingPicker();
    DrawBindingCheck();
    if (!ui.frameCount && preferences.key) Note(T("menu.config.hotkey.gestures"));
    Section(T("menu.config.storage"), MenuMark::archive, nullptr, MenuMark::none, true);
    const auto retention = [](std::string_view key, unsigned& value, auto choices) {
        if (!MenuCombo(Field(key), std::to_string(value).c_str())) return;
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
    return {units.x * HudScale(), units.y * HudScale()};
}

Vec2 LayoutUnits(Vec2 pixels)
{
    return {pixels.x / HudScale(), pixels.y / HudScale()};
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

constexpr float hudFont = 16, headingHeight = 38, columnHeight = 24, rowHeight = 29;
constexpr float hudInset = 10, enemiesHeight = 30, footerHeight = 32, tabHeight = 28, tabGap = 4;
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
    ui.rectangle(list, Pixels(start), Pixels(end), Faded(color), radius * HudScale(), 0);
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
    return size.x / HudScale();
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
    pos.y += std::floor((height - ui.fontSize() / HudScale()) * 0.5F);
    ui.paintText(list, Pixels(pos), Faded(color), text.data(), text.data() + text.size());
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

void HudRule(DrawList* list, Vec2 p, float width)
{
    const auto edge = Tint(brass, 150), center = Tint(brass, 46);
    const float mid = p.x + width*.5F;
    Wash(list, Pixels(p), Pixels({mid, p.y+1}), edge, center);
    Wash(list, Pixels({mid, p.y}), Pixels({p.x+width, p.y+1}), center, edge);
}

void Stroke(DrawList* list, Vec2 origin, float x1, float y1, float x2, float y2, unsigned color, float weight = 1.5F)
{
    if (ui.line) ui.line(list, Pixels({origin.x+x1, origin.y+y1}), Pixels({origin.x+x2, origin.y+y2}),
        Faded(color), weight*HudScale());
}

constexpr float gestureWidth = 54;

void KeyHints(DrawList* list, Vec2 end, float width, std::string_view key, bool icons, HudKeyFeedback feedback)
{
    const float keyWidth = width - (icons ? gestureWidth : 0.F);
    const float x = end.x - width;
    const float y = end.y;
    const bool held = feedback.progress >= 1.F;
    const auto rim = held || feedback.tapFlash ? brass : border;
    HudRect(list, {x, y-12}, {x+keyWidth, y+12}, rim, 3);
    HudRect(list, {x+1, y-11}, {x+keyWidth-1, y+11}, headerFill, 2);
    HudCell(list, {x+6, y-12}, keyWidth - 12, 22, key, feedback.tapFlash ? brass : ink);
    if (feedback.progress > 0 && keyWidth > 4) {
        HudRect(list, {x+1, y+9}, {x+1+(keyWidth-2)*feedback.progress, y+12}, brass, 1);
    }
    if (!icons) return;

    const Vec2 swap{end.x-38, y};
    const auto cycle = feedback.tapFlash ? brass : held ? border : muted;
    for (float d : {-1.F, 1.F}) {
        Stroke(list, swap, -7*d, -3*d, 6*d, -3*d, cycle);
        Stroke(list, swap, 3*d, -6*d, 6*d, -3*d, cycle);
        Stroke(list, swap, 3*d, 0, 6*d, -3*d, cycle);
    }
    HudRect(list, {end.x-23, y-7}, {end.x-22, y+7}, border, 0);
    const Vec2 pointer{end.x-8, y};
    const auto mouse = held ? brass : feedback.progress > 0 ? muted : Color(107, 128, 141);
    Stroke(list, pointer, -5,-7, -3,6, mouse);
    Stroke(list, pointer, -5,-7, 6,0, mouse);
    Stroke(list, pointer, -3,6, 0,1, mouse);
    Stroke(list, pointer, 0,1, 6,0, mouse);
    Stroke(list, pointer, 0,1, 4,7, mouse, 2);
}

// Navigation tabs sit on the header or footer rule, with the cut facing inward.
void NavTab(DrawList* list, Vec2 pos, float width, bool right, bool hovered)
{
    const float side = right ? -1.F : 1.F;
    const float outer = pos.x + (right ? width : 0.F);
    const float top = pos.y + 2;
    const float bottom = pos.y + enemiesHeight;
    const float cut = ui.triangle && ui.line ? 13.F : 0.F;
    const float inner = outer + side*(width-cut);
    const float tip = inner + side*cut;
    const auto fill = hovered ? Color(59, 59, 53) : Color(28, 41, 51);
    const auto edge = hovered ? brass : Color(85, 99, 104);
    HudRect(list, {std::min(outer,inner), top}, {std::max(outer,inner), bottom}, fill, 0);
    if (cut) {
        // Clockwise winding keeps the antialiased edge outside either bevel.
        ui.triangle(list, Pixels({inner,top}), Pixels({std::max(inner,tip),bottom}),
            Pixels({std::min(inner,tip),bottom}), Faded(fill));
    }
    const Vec2 origin{outer,top};
    Stroke(list, origin, 0,bottom-top, 0,0, edge, 1);
    Stroke(list, origin, 0,0, inner-outer,0, edge, 1);
    Stroke(list, origin, inner-outer,0, tip-outer,bottom-top, edge, 1);
}

void HudHeading(const Encounter* encounter, const HudSnapshot& snapshot, bool partial, bool interactive, float width,
    HudKeyFeedback feedback)
{
    auto pos = HudCursor();
    auto* list = ui.drawList();
    const bool canSwitch = interactive && snapshot.current && snapshot.previous;
    const auto control = canSwitch ? T(livePrevious ? "hud.live.show_current" : "hud.live.show_previous") : "";
    const bool showKey = preferences.key && (!interactive || feedback.progress >= 1.F);
    const auto key = showKey ? FunctionKey(preferences.key) : std::string{};
    auto prefix = showKey && preferences.modifier ?
        Locales().Format("hud.key.modifier", {T(modifierNames[preferences.modifier])}) : std::string{};
    const auto duration = encounter ? Duration(*encounter) : std::string{};
    const auto title = !snapshot.activeSeats ? T("hud.status.disabled") : partial ? T("hud.live.partial") :
        !encounter ? T("hud.status.idle") : encounter->reason.empty() ? encounter->Title() :
        Locales().Format("hud.live.last", {encounter->Title()});
    const unsigned signal = !snapshot.activeSeats || partial ? accents[1] : encounter && encounter->reason.empty() ? activeSignal : muted;
    const float center = pos.y + headingHeight * 0.5F;
    Fist(list, Pixels({pos.x + 12, center - 1}), 11 * HudScale(), signal);
    const auto durationWidth = TextWidth(duration);
    const float titleX = pos.x + 31 + (duration.empty() ? 0 : durationWidth + 26);
    if (!duration.empty()) {
        const float split = titleX - 13;
        HudRect(list, {split, center-7}, {split+1, center+7}, border, 0);
    }
    // Keep the key visible while held. The previous/current control gets its
    // own hit box to the left, even with a long keyboard chord.
    const float freeWidth = width - (titleX - pos.x);
    const float capWidth = showKey ? TextWidth(key) + 14 : 0;
    float prefixWidth = prefix.empty() ? 0 : TextWidth(prefix) + 7;
    const float fullSwitch = canSwitch ? TextWidth(control) + 44 : 0;
    // Shorten the chord before sacrificing the encounter label or gesture hints.
    const float fullControls = (canSwitch ? fullSwitch + 8 : 0) + capWidth + (ui.line ? gestureWidth : 0);
    constexpr float titleRoom = 108.F;
    if (prefixWidth > 0 && fullControls + prefixWidth + titleRoom > freeWidth) {
        static constexpr std::array shortModifiers{"", "hud.key.ctrl_short", "hud.key.shift_short", "hud.key.ctrl_shift_short"};
        const auto* abbreviated = T(shortModifiers[preferences.modifier]);
        const float shortWidth = TextWidth(abbreviated) + 7;
        if (shortWidth < prefixWidth) {
            prefix = abbreviated;
            prefixWidth = shortWidth;
        }
    }
    const bool compactSwitch = canSwitch && ui.line && fullSwitch + 8 + capWidth + prefixWidth + 44 > freeWidth;
    const float switchWidth = compactSwitch ? 36.F : std::min(fullSwitch, std::max(0.F, freeWidth - 92));
    const float switchRoom = canSwitch ? switchWidth + 8 : 0;
    const float available = freeWidth - switchRoom;
    const float keyWidth = std::min(capWidth, std::max(0.F, available - 44));
    const float prefixRoom = std::min(prefixWidth, std::max(0.F, available - 44 - keyWidth));
    const bool icons = showKey && ui.line && capWidth + prefixWidth + gestureWidth <= available - (prefixWidth > 0 ? titleRoom : canSwitch ? 44.F : 96.F);
    const float hintWidth = keyWidth + (icons ? gestureWidth : 0.F);
    const float headingWidth = width - switchRoom - (hintWidth > 0 ? prefixRoom + hintWidth + 8 : 0);
    HudCell(list, {pos.x + 31, pos.y}, durationWidth + 1, headingHeight, duration, brass);
    const bool clipped = HudCell(list, {titleX, pos.y}, pos.x + headingWidth - titleX - 4, headingHeight, title, ink);
    HudRule(list, {pos.x, pos.y + headingHeight - 1}, width);

    if (hintWidth > 0) {
        if (prefixRoom > 6)
            HudCell(list, {pos.x + width - hintWidth - prefixRoom, center - 12}, prefixRoom - 6, 22, prefix, muted, true);
        KeyHints(list, {pos.x + width, center}, hintWidth, key, icons, feedback);
    }
    if (!interactive) {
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
        ui.sameLine(0, 8 * HudScale());
        const auto left = pos.x + headingWidth + 8;
        const auto hit = HudItem("##switchEncounter", {switchWidth, headingHeight}, interactive);
        const bool next = livePrevious;
        if (hit.clicked) {
            livePrevious = !livePrevious;
            ShowHudPage(HudPage::ranking);
        }
        const float tabY = pos.y + headingHeight - 1 - enemiesHeight;
        const float mid = tabY + enemiesHeight*.5F + 1;
        NavTab(list, {left,tabY}, switchWidth, true, hit.hovered || hit.held);
        const auto tone = hit.hovered ? ink : brass;
        const float arrowX = compactSwitch ? left + switchWidth*.6F : next ? left+switchWidth-12 : left+21;
        if (ui.line) {
            for (float d : {-1.F, 1.F})
                Stroke(list, {arrowX,mid}, next ? -2.F : 2.F, d*4, next ? 2.F : -2.F, 0, tone);
        }
        const auto inset = next ? 19.F : 32.F;
        const bool truncated = compactSwitch || HudCell(list, {left+inset,tabY+1}, switchWidth - 42, enemiesHeight, control, tone);
        if (truncated && hit.hovered && ui.beginTooltip()) {
            Text(control);
            ui.endTooltip();
        }
    }
}

// Only overflow rows need a wheel target. Older hosts retain the arrow controls.
struct RowViewport {
    static constexpr float barWidth = 12;
    static bool Scrolls(std::size_t count, std::size_t capacity)
    {
        return count > capacity && ui.child && ui.endChild && ui.nextScroll && ui.scrollY && ui.contentSize;
    }

    bool opened{};
    std::size_t first{}, last{};

    RowViewport(std::size_t count, std::size_t capacity, float height, float width, bool interactive)
    {
        const auto limit = count > capacity ? count - capacity : 0;
        hudFirstRow = std::min(hudFirstRow, limit);
        first = hudFirstRow;
        last = std::min(count, first + capacity);
        if (!Scrolls(count, capacity)) {
            resetScroll = true;
            return;
        }
        const auto step = std::floor(height * HudScale());
        const auto font = ui.fontSize();
        ui.contentSize({0, step * count});
        if (resetScroll) ui.nextScroll({0, step * first});
        resetScroll = false;
        ui.styleVec(2, {});
        ui.styleColor(3, 0);
        ui.styleFloat(18, barWidth * HudScale()); // ScrollbarSize
        ui.styleFloat(19, 2 * HudScale());       // ScrollbarRounding
        ui.styleColor(14, rowFill);
        ui.styleColor(15, Color(154, 140, 112));
        ui.styleColor(16, brass);
        ui.styleColor(17, ink);
        constexpr int verticalBar = 1 << 14;
        ui.child("##meterRows", {width * HudScale(), step * capacity}, 0,
            verticalBar | noSavedSettings | (interactive ? 0 : noInput | noScrollWithMouse));
        opened = true;
        ui.fontScale(1.F);
        if (ui.fontSize() > 0 && std::abs(ui.fontSize() - font) > .5F)
            ui.fontScale(font / ui.fontSize());
        const float offset = std::max(0.F, ui.scrollY() / step);
        first = std::min(limit, static_cast<std::size_t>(offset));
        hudFirstRow = std::min(limit, static_cast<std::size_t>(offset + .5F));
        // Allow continuous dragging, then align the first visible row with the
        // range label. ImGui wheel increments need not match the row height.
        if (std::abs(offset - static_cast<float>(hudFirstRow)) > .001F &&
            (!interactive || !ui.mouseDown(0))) resetScroll = true;
        last = std::min(count, first + capacity + 1);
        if (first) ui.dummy({1, step * first});
    }
    ~RowViewport()
    {
        if (!opened) return;
        ui.endChild();
        ui.popColor(5);
        ui.popStyle(3);
    }
};

// Measure formatted values once per immutable snapshot. Use the entire roster
// so scrolling cannot change the column boundaries.
struct RankLine {
    Id id{};
    unsigned hue{};
    double value{};
    std::array<std::string, 5> text;
    std::array<unsigned, 5> colors{};
    std::string peak;
    float peakValueWidth{};
};

struct RankTable {
    std::shared_ptr<const Encounter> owner;
    unsigned mode{};
    bool wide{}, showPeak{};
    float font{}, scale{};
    std::string language;
    double total{};
    std::vector<RankLine> rows;
    std::array<float, 5> need{};
    float peakRoom{};
};

double HudRanking(const Encounter& fight, const std::shared_ptr<const Encounter>& owner,
    bool interactive, float width, std::size_t capacity)
{
    constexpr std::array shares{"hud.column.damage.share", "hud.column.taken.share", "", "hud.column.received.share", ""};
    constexpr std::array rates{"hud.column.damage.rate", "hud.column.taken.rate", "hud.column.healing.rate",
        "hud.column.received.rate", ""};
    const float outerWidth = width;
    if (RowViewport::Scrolls(fight.members.size(), capacity)) width -= RowViewport::barWidth;
    const bool resources = liveMode == 4;
    const bool healing = liveMode == 2;
    const bool wide = width >= 410;
    const bool showPeak = !resources && width >= 350;
    constexpr auto member = "hud.column.member";
    using ColumnLabels = std::array<const char*, 5>;
    const auto columns = resources ? ColumnLabels{member, "hud.column.resources.health",
        "hud.column.resources.magicka", "hud.column.resources.stamina", wide ? "hud.column.resources.total" : nullptr}
        : wide ? ColumnLabels{member, healing ? totals[liveMode] : shares[liveMode], healing ? rates[liveMode] : totals[liveMode],
            healing ? "hud.column.healing.overheal" : rates[liveMode], peaks[liveMode]}
        : ColumnLabels{member, totals[liveMode], rates[liveMode], showPeak ? peaks[liveMode] : nullptr, nullptr};
    const auto peakColumn = showPeak ? (wide ? 4u : 3u) : 0u;
    static RankTable table;
    if (!owner || table.owner != owner || table.mode != liveMode || table.wide != wide ||
        table.showPeak != showPeak || table.font != ui.fontSize() || table.scale != HudScale() ||
        table.language != Locales().Language()) {
        table = {owner, liveMode, wide, showPeak, ui.fontSize(), HudScale(), std::string(Locales().Language())};
        const auto members = Ranking(fight, liveMode);
        table.rows.reserve(members.size());
        for (const auto row : members) table.total += Metric(*row, liveMode);
        const double seconds = fight.RateSeconds(healing);
        for (unsigned i = 0; i < columns.size() && columns[i]; ++i)
            table.need[i] = std::min(76.F, TextWidth(T(columns[i])) + 14);
        for (const auto row : members) {
            const auto value = Metric(*row, liveMode);
            auto& line = table.rows.emplace_back();
            line.id = row->actor.id;
            line.hue = row.hue;
            line.value = value;
            const auto put = [&](unsigned i, std::string text, unsigned color) {
                table.need[i] = std::max(table.need[i], TextWidth(text) + 14);
                line.text[i] = std::move(text);
                line.colors[i] = color;
            };
            put(0, ActorName(row->actor), ink);
            const auto tone = value ? ink : muted;
            if (resources) {
                const auto amounts = ResourceTotals(*row);
                for (unsigned i = 0; i < amounts.size(); ++i) put(i + 1, Number(amounts[i]), amounts[i] ? ink : muted);
                if (wide) put(4, Number(value), value ? accents[liveMode] : muted);
            } else {
                const auto rate = wide && !healing ? 3u : 2u;
                put(rate - 1, Number(value), tone);
                put(rate, Number(seconds > 0 ? value / seconds : 0), tone);
                if (wide && healing) put(3, Number(row->overheal), row->overheal ? ink : muted);
                if (wide && !healing) put(1, Locales().Format("number.percent",
                    {Number(table.total > 0 ? 100 * value / table.total : 0)}), tone);
                const auto* largest = LargestSkill(*row, liveMode);
                if (largest) line.peak = MaximumName(*largest);
                const auto amount = Number(largest ? largest->maximum : 0);
                if (showPeak) {
                    put(peakColumn, amount, largest ? ink : muted);
                    line.peakValueWidth = TextWidth(amount);
                    table.peakRoom = std::max(table.peakRoom, TextWidth(line.peak) + line.peakValueWidth + 22);
                } else line.text[3] = amount; // hover only
            }
        }
    }
    const unsigned count = wide ? 5u : (resources || showPeak ? 4u : 3u);
    const auto x = RankEdges(width, table.need, count, peakColumn, table.peakRoom);
    auto* list = ui.drawList();
    auto pos = HudCursor();
    const auto cell = [&](unsigned i, float height, std::string_view value, unsigned color) {
        HudCell(list, {pos.x + x[i] + 6, pos.y}, x[i + 1] - x[i] - 12, height, value, color, i != 0);
    };
    for (unsigned i = 0; i < count; ++i) cell(i, columnHeight, T(columns[i]), muted);
    HudSpace({width, columnHeight});
    const RowViewport viewport(table.rows.size(), capacity, rowHeight, outerWidth, interactive);
    list = ui.drawList();
    for (auto index = viewport.first; index < viewport.last; ++index) {
        const auto& row = table.rows[index];
        pos = HudCursor();
        const auto hit = HudItem(("##member" + std::to_string(row.id)).c_str(), {width, rowHeight}, interactive);
        if (hit.clicked && fight.id) ShowHudPage(HudPage::member, row.id);
        const auto top = table.rows.front().value;
        const auto fraction = static_cast<float>(top > 0 ? row.value / top : 0);
        Band(list, Pixels(pos), Pixels({pos.x + width, pos.y + rowHeight - 2}), fraction, row.hue, hit.hovered, HudScale());
        const bool nameClipped = HudCell(list, {pos.x+10, pos.y-1}, x[1]-13, rowHeight, row.text[0], ink);
        for (unsigned i = 1; i < count; ++i) cell(i, rowHeight, row.text[i], row.colors[i]);
        bool peakClipped = !row.peak.empty();
        if (showPeak && peakClipped) {
            const float room = width - x[peakColumn] - row.peakValueWidth - 20;
            peakClipped = room <= 0 || HudCell(list, {pos.x + x[peakColumn] + 6, pos.y}, room, rowHeight, row.peak, muted);
        }
        if (hit.hovered && (nameClipped || peakClipped) && ui.beginTooltip()) {
            if (nameClipped) Text(row.text[0]);
            if (peakClipped) Text(Locales().Format("menu.maximum.row", {row.text[showPeak ? peakColumn : 3], row.peak}));
            ui.endTooltip();
        }
    }
    return table.total;
}

void HudPageControls(const Encounter* fight, HudPage page, std::size_t count, std::size_t capacity, bool interactive, float width)
{
    auto pos = HudCursor();
    auto* list = ui.drawList();
    const bool enemies = page == HudPage::ranking;
    const auto left = !enemies ? std::string(T(ui.line ? "hud.nav.back" : "hud.page.back")) :
        fight && !fight->enemies.empty() ? Locales().Format("hud.nav.enemies", {std::to_string(fight->enemies.size())}) : std::string{};
    const bool overflow = count > capacity;
    const auto index = overflow ? Locales().Format("hud.range", {std::to_string(hudFirstRow + 1),
        std::to_string(hudFirstRow + capacity), std::to_string(count)}) : std::string{};
    constexpr float arrowWidth = 30;
    const auto indexWidth = std::min(width*.35F, TextWidth(index)+34);
    const auto rightWidth = overflow ? indexWidth + arrowWidth*2 : 0.F;
    const float inset = ui.line ? 34.F : 12.F;
    const float suffix = enemies && ui.line ? 34.F : 22.F;
    const float leftWidth = left.empty() ? 1.F : std::min(width-rightWidth-6, TextWidth(left)+inset+suffix);
    const auto nav = HudItem("##hudPageNavigate", {leftWidth, enemiesHeight}, interactive && !left.empty());
    if (nav.clicked) ShowHudPage(enemies ? HudPage::enemies : HudPage::ranking);
    const auto mid = pos.y + enemiesHeight*.5F + 1;
    if (!left.empty()) {
        const auto tone = nav.hovered ? ink : brass;
        NavTab(list, pos, leftWidth, false, nav.hovered);
        const Vec2 icon{pos.x+17, mid};
        if (enemies && ui.line) {
            // Target reticle and a forward chevron.
            for (float d : {-1.F, 1.F}) {
                Stroke(list, icon, 0, d*6, 6, 0, tone);
                Stroke(list, icon, 0, d*6, -6, 0, tone);
                Stroke(list, icon, d*5, 0, d*9, 0, tone);
                Stroke(list, icon, 0, d*5, 0, d*9, tone);
                Stroke(list, {pos.x+leftWidth-21, mid}, -2, d*4, 2, 0, tone);
            }
            HudRect(list, {icon.x-1,mid-1}, {icon.x+1,mid+1}, tone, 0);
        } else if (ui.line) {
            Stroke(list, icon, -7, 0, 7, 0, tone);
            for (float d : {-1.F, 1.F}) Stroke(list, icon, -7,0, -2,d*5, tone);
        }
        const bool clipped = HudCell(list, {pos.x+inset, pos.y+1}, leftWidth-inset-suffix+1, enemiesHeight, left, tone);
        if (clipped && nav.hovered && ui.beginTooltip()) {
            Text(left);
            ui.endTooltip();
        }
    }
    if (!overflow || hudPage != page) return;

    // The vertical scrollbar owns position feedback. Leave the footer rule uninterrupted.
    ui.sameLine(0, (width-leftWidth-rightWidth)*HudScale());
    const auto x = pos.x + width - rightWidth;
    NavTab(list, {x,pos.y}, rightWidth, true, false);
    HudSpace({indexWidth, enemiesHeight});
    HudCell(list, {x+21, pos.y+1}, indexWidth-29, enemiesHeight, index, ink);
    HudRect(list, {x+indexWidth,mid-6}, {x+indexWidth+1,mid+6}, border, 0);
    const auto arrow = [&](const char* id, float center, float direction, bool enabled) {
        ui.sameLine(0, 0);
        const auto hit = HudItem(id, {arrowWidth, enemiesHeight}, interactive && enabled);
        const auto tone = !enabled ? Color(100, 121, 133) : hit.hovered ? ink : brass;
        if (hit.hovered) Wash(list, Pixels({center-12, mid-11}), Pixels({center+12,mid+11}),
            Tint(brass, 40), Tint(brass, 16));
        if (ui.line) {
            for (float d : {-1.F, 1.F})
                Stroke(list, {center,mid}, d*5, -direction*2, 0, direction*3, tone, 1.8F);
        } else {
            HudCell(list, {center-4,pos.y}, 12, enemiesHeight,
                T(direction < 0 ? "hud.page.previous" : "hud.page.next"), tone);
        }
        return hit.clicked && enabled;
    };
    const bool previous = arrow("##hudPrevious", pos.x+width-1.5F*arrowWidth, -1, hudFirstRow > 0);
    HudRect(list, {pos.x+width-arrowWidth,mid-5}, {pos.x+width-arrowWidth+1,mid+5}, border, 0);
    const bool next = arrow("##hudNext", pos.x+width-.5F*arrowWidth, 1, hudFirstRow + capacity < count);
    if (previous || next) {
        hudFirstRow = previous ? (hudFirstRow > capacity ? hudFirstRow - capacity : 0) :
            std::min(hudFirstRow + capacity, count - capacity);
        resetScroll = true;
    }
}

struct HudDetailRow {
    std::string label, amount, detail;
    const Skill* skill{};
};

constexpr float skillHeight = 44;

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
                member.VisitWriters(key, [&](const auto& module, std::string_view method, double part) {
                    rows.push_back({Locales().Format("hud.resource.writer", {Locales().WriterLabel(module, method)}), Number(part), {}});
                });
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
            if (member.selfDamage)
                rows.push_back({Locales().Format("hud.detail.self_damage", {Number(member.selfDamage)}), {}, {}});
            if (member.unknownLoss || member.unknownGain)
                rows.push_back({Locales().Format("hud.detail.unknown", {Number(member.unknownLoss), Number(member.unknownGain)}), {}, {}});
        }
    }
    return rows;
}

// The rows borrow Skill pointers. Pin exactly the immutable fight they reference until invalidation.
const std::vector<HudDetailRow>& CachedHudDetails(const std::shared_ptr<const Encounter>& fight, HudPage page)
{
    struct Cache {
        std::shared_ptr<const Encounter> owner;
        HudPage page{};
        Id member{};
        unsigned mode{};
        std::string language;
        std::vector<HudDetailRow> rows;
    };
    static Cache cache;
    if (!fight || page == HudPage::ranking) {
        if (cache.owner) cache = {};
    } else if (cache.owner != fight || cache.page != page || cache.member != liveMember ||
        cache.mode != liveMode || cache.language != Locales().Language()) {
        cache = {fight, page, liveMember, liveMode, std::string(Locales().Language()), HudDetailRows(*fight, page)};
    }
    return cache.rows;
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
        const float available = width - 12;
        const float sum = count + share + amount;
        // Tighten the gaps first. Never scale a measured number below its text width.
        const float gap = std::clamp((available - label - 1 - sum) / 3, 6.F, 14.F);
        count += gap;
        share += gap;
        amount += gap;
        if (count + share + amount > available - 48) count = 0;
        if (share + amount > available - 48) share = 0;
    }
};

void DrawHudSkill(DrawList* list, Vec2 pos, float width, const Skill& skill, double total,
    const HudSkillText& text, const HudSkillColumns& columns, std::size_t index, bool interactive)
{
    const auto hit = HudItem(("##detail" + std::to_string(index)).c_str(), {width, skillHeight}, interactive);
    Band(list, Pixels(pos), Pixels({pos.x+width, pos.y+skillHeight-2}),
        total > 0 ? static_cast<float>(skill.total/total) : 0.F, accents[liveMode], hit.hovered, HudScale());
    pos.x += 4;
    pos.y += 2;
    width -= 4;
    const auto& [label, count, share, amount] = text;
    const auto accent = accents[liveMode];
    const float end = pos.x + width - 6;
    const float amountX = end - columns.amount;
    const float shareX = amountX - columns.share;
    const float countX = shareX - columns.count;
    bool clipped = HudCell(list, {pos.x + 6, pos.y}, countX - pos.x - 6, 20, label, ink);
    clipped |= !columns.count || !columns.share;
    clipped |= HudCell(list, {countX + 4, pos.y}, columns.count - 4, 20, count, muted, true);
    clipped |= HudCell(list, {shareX + 4, pos.y}, columns.share - 4, 20, share, accent, true);
    clipped |= HudCell(list, {amountX + 4, pos.y}, columns.amount - 4, 20, amount, ink, true);
    const auto stats = Locales().Format("hud.skill.range", {Average(skill), Minimum(skill), Number(skill.maximum)});
    const auto crit = skill.applications ? (skill.durationMs ?
        Locales().Format("hud.skill.layer_time", {Number(skill.durationMs / 1000.0)}) : std::string{}) :
        liveMode < 2 ? Locales().Format("hud.skill.crit", {Percent(skill.criticalHits, skill.physicalHits)}) : std::string{};
    const float critWidth = crit.empty() ? 0 : std::min(width * .33F, TextWidth(crit) + 8);
    clipped |= HudCell(list, {pos.x + 6, pos.y + 19}, width - 12 - critWidth, 18, stats, muted);
    clipped |= HudCell(list, {end - critWidth, pos.y + 19}, critWidth, 18, crit, muted, true);
    if (hit.hovered && (clipped || skill.physicalHits || skill.applications) && ui.beginTooltip()) {
        Text(label);
        Text(count + "   " + share + "   " + amount);
        Text(stats);
        if (skill.applications) {
            Text(crit);
            Text(T("detail.layer_hint"));
        }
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
    const auto title = page == HudPage::enemies ? Locales().Format("hud.live.enemies", {std::to_string(fight.enemies.size())}) :
        ActorName(fight.members.at(liveMember).actor) + "  ·  " + T(metricNames[liveMode]);
    HudCell(list, {pos.x + 6, pos.y}, width - 12, columnHeight, title, brass);
    HudSpace({width, columnHeight});
    const auto height = page == HudPage::member && liveMode < 4 ? skillHeight : rowHeight;
    const RowViewport viewport(rows.size(), capacity, height, width, interactive);
    if (viewport.opened) width -= RowViewport::barWidth;
    list = ui.drawList();
    const auto first = viewport.first;
    const auto last = viewport.last;
    const auto total = page == HudPage::member ? Metric(fight.members.at(liveMember), liveMode) : 0.0;
    HudSkillColumns columns;
    std::vector<HudSkillText> values;
    for (auto index = first; index < last; ++index) {
        if (const auto* skill = rows[index].skill) {
            if (values.empty()) values.resize(last - first);
            auto& text = values[index - first];
            text.label = SkillName(*skill);
            text.count = skill->OnlyTicks() || skill->applications ? SkillCount(*skill) :
                Locales().Format("hud.skill.events", {std::to_string(skill->Count())});
            text.share = Percent(skill->total, total);
            text.amount = Number(skill->total);
            columns.Measure(text);
        }
    }
    columns.Fit(width - 4);
    for (auto index = first; index < last; ++index) {
        pos = HudCursor();
        const auto& row = rows[index];
        if (row.skill) {
            DrawHudSkill(list, pos, width, *row.skill, total, values[index - first], columns, index, interactive);
            continue;
        }
        // Supplemental rows share the same stride as skills inside a scrolled
        // list. Otherwise the scrollbar and the virtual first row drift apart.
        const float stride = viewport.opened ? height : rowHeight;
        HudRect(list, pos, {pos.x + width, pos.y + stride}, index % 2 ? alternateFill : rowFill, 0);
        const float detailWidth = row.detail.empty() ? 0 : std::min(width * .46F, TextWidth(row.detail) + 12);
        const float amountWidth = row.amount.empty() ? 0 : std::min(width * .21F, TextWidth(row.amount) + 20);
        HudCell(list, {pos.x + 6, pos.y}, width - detailWidth - amountWidth - 12, stride, row.label, ink);
        HudCell(list, {pos.x + width - detailWidth - amountWidth, pos.y}, amountWidth - 7, stride, row.amount, accents[liveMode], true);
        HudCell(list, {pos.x + width - detailWidth + 5, pos.y}, detailWidth - 10, stride, row.detail, muted, true);
        HudSpace({width, stride});
    }
    if (rows.empty()) {
        pos = HudCursor();
        HudCell(list, {pos.x + 6, pos.y}, width - 12, rowHeight, T("hud.breakdown.empty"), muted);
        HudSpace({width, rowHeight});
    }
}

void MetricGlyph(DrawList* list, unsigned mode, Vec2 p, unsigned tone)
{
    const auto stroke = [&](int x, int y, int x2, int y2) {
        Stroke(list, p, static_cast<float>(x), static_cast<float>(y),
            static_cast<float>(x2), static_cast<float>(y2), tone, 1.45F);
    };
    switch (mode) {
    case 0:
        stroke(-5,5,5,-5); stroke(0,-5,5,-5); stroke(5,-5,5,0);
        stroke(-6,0,0,6);
        break;
    case 1:
        for (int side : {-1,1}) {
            stroke(0,-6,5*side,-4); stroke(5*side,-4,4*side,2); stroke(4*side,2,0,6);
        }
        break;
    case 2:
        stroke(-6,0,6,0); stroke(0,-6,0,6);
        break;
    case 3:
        for (int side : {-1,1}) {
            stroke(0,-3,3*side,-5); stroke(3*side,-5,6*side,-3);
            stroke(6*side,-3,6*side,0); stroke(6*side,0,0,6);
        }
        break;
    case 4:
        for (int i = -1; i < 2; ++i) stroke(i*4,5,i*4,-2-3*i);
        break;
    }
}

void HudFooter(const Encounter* fight, double total, bool interactive, float width)
{
    auto start = HudCursor();
    auto* list = ui.drawList();
    HudRule(list, start, width);
    HudSpace({1, footerHeight - tabHeight});
    width -= 12; // Keep the resize corner clear, without shortening the rule.
    const auto selected = liveMode;
    std::array<float, modes.size()> widths{};
    float tabsWidth{};
    for (unsigned i = 0; i < modes.size(); ++i) {
        widths[i] = TextWidth(T(modes[i])) + 14;
        tabsWidth += widths[i];
    }
    constexpr auto allGaps = static_cast<float>(modes.size() - 1) * tabGap;
    const double seconds = fight ? fight->RateSeconds(selected == 2) : 0;
    if (selected == 0 || selected == 2) total = seconds > 0 ? total / seconds : 0;
    const auto summary = fight ? Locales().Format(partySummaries[selected], {Number(total)}) : std::string{};
    const bool compact = ui.line && tabsWidth + allGaps > width;
    const bool glyphs = compact || (ui.line && tabsWidth + 19 * modes.size() + allGaps + 12 + TextWidth(summary) <= width);
    if (compact) {
        const auto active = std::min(widths[selected]+19, width - allGaps - 4*28);
        widths.fill(28);
        widths[selected] = active;
        tabsWidth = active + 4*28;
    } else if (glyphs) {
        for (float& span : widths) span += 19;
        tabsWidth += 19 * modes.size();
    }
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
        if (hovered) Wash(list, Pixels(pos), Pixels({pos.x + box, pos.y + tabHeight}), Tint(brass, 36), Tint(brass, 8));
        if (i == selected) HudRect(list, {pos.x+3, pos.y+tabHeight-1}, {pos.x+box-3, pos.y+tabHeight+1}, brass, 0);
        const auto tone = i == selected ? brass : muted;
        if (glyphs) MetricGlyph(list, i, {pos.x+12, pos.y+tabHeight*.5F}, tone);
        const auto offset = glyphs ? 25.F : 6.F;
        const bool clipped = (compact && i != selected) || HudCell(list, {pos.x + offset, pos.y}, box - offset - 6, tabHeight, T(modes[i]), tone);
        if (hovered && clipped && ui.beginTooltip()) {
            Text(T(metricNames[i]));
            ui.endTooltip();
        }
        if (i + 1 < modes.size()) ui.sameLine(0, tabGap * HudScale());
    }
    if (!fight) return;
    const float room = width - tabsWidth * scale - allGaps - 10;
    if (TextWidth(summary) <= room) {
        HudCell(list, {start.x + width - room, start.y + footerHeight - tabHeight}, room, tabHeight, summary, brass, true);
    }
}

#include "HudCompact.inl"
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
    const auto shape = [&](const char* key, HudShape fallback) {
        const auto& value = field(key);
        return value.is_number_integer() && value >= 0 && value < idleLabels.size()
            ? static_cast<HudShape>(value.get<unsigned>()) : fallback;
    };
    // Revision 3 had one delay for both the report and the hotkey preview.
    const auto oldDelay = number(field("idle_seconds"),8,1,120);
    auto& display = preferences.display;
    display.combat = shape("combat_mode", HudShape::full);
    display.report = shape("report_mode", HudShape::full);
    display.idle = shape("idle_mode", HudShape::full);
    display.reportSeconds = static_cast<unsigned>(number(field("report_seconds"),oldDelay,1,120));
    display.peekSeconds = static_cast<unsigned>(number(field("peek_seconds"),oldDelay,1,120));
    const auto pin = field("micro_actor"), name = field("micro_name");
    if (pin.is_number_integer() && pin > 0 && pin <= UINT32_MAX) {
        preferences.pin = pin.get<Id>();
        if (name.is_string()) preferences.pinName = name.get<std::string>();
    }
    // Each visible shape has independent geometry.
    preferences.small.position = pair("small_position", smallDefault.position,-1);
    preferences.micro.position = pair("micro_position", microDefault.position,-1);
    preferences.small.width = number(field("small_width"),306,260,16384);
    preferences.micro.width = number(field("micro_width"),238,210,16384);
    preferences.position = pair("position", defaultPosition, 0);
    preferences.size = pair("size", defaultSize, 100);
    if (preferences.size.x == 520 && preferences.size.y == 247 && !saved.contains("layout_revision"))
        preferences.size = defaultSize;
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

static bool DrawOverlayFrame(const HudSnapshot& snapshot, bool nativeMenuOpen, bool menuInteractive, HudGesture gesture)
{
    const bool holding = gesture == HudGesture::hold;
    overlay->BlockUserInput.store(holding);
    const auto now = GetTickCount64();
    const auto prior = idleHud.shape;
    const auto previousPhase = idleHud.phase;
    const auto encounter = snapshot.current ? snapshot.current->id : 0u;
    const bool began = encounter && idleHud.fight != encounter;
    const HudDisplay unavailable{HudShape::full,HudShape::full,HudShape::full};
    const bool advance = idleHud.Step(now, snapshot.activeSeats ? preferences.display : unavailable,
        encounter, snapshot.lastHostile, snapshot.engaged, menuInteractive, gesture);
    if (began || (previousPhase == HudPhase::combat && idleHud.phase == HudPhase::report && !idleHud.editing)) {
        livePrevious = false;
        ShowHudPage(HudPage::ranking);
    }
    if (nativeMenuOpen) {
        dragging = resizingCompact = false;
        RecordLayout(false, false);
        return false;
    }
    if (advance) {
        liveMode = (liveMode + 1) % modes.size();
        ShowHudPage(HudPage::ranking);
    }
    const auto requested = idleHud.shape;
    const bool compact = requested == HudShape::micro || requested == HudShape::small;
    const bool mouseDown = idleHud.editing && ui.mouseDown(0);
    if (!mouseDown || prior != requested) dragging = resizingCompact = false;
    if (!mouseDown && dirtyLayout) RecordLayout(false,false);
    RefreshClientSize();
    auto& layout = requested == HudShape::micro ? preferences.micro : preferences.small;
    auto& position = compact ? layout.position : preferences.position;
    const float width = clientSize.x ? clientSize.x : 1920.F;
    const float height = clientSize.y ? clientSize.y : 1080.F;
    const float minWidth = requested == HudShape::micro ? 210.F : 260.F;
    const float compactHeight = requested == HudShape::micro ? 36.F : 140.F;
    const auto target = [&] {
        const auto size = Pixels(compact ? Vec2{layout.width,compactHeight} :
            Vec2{std::max(320.F,preferences.size.x),std::max(206.F,preferences.size.y)});
        const float right = width-size.x-30*HudScale();
        const float anchor = requested == HudShape::micro ? height-size.y-48*HudScale() : 42*HudScale();
        return FitHudBox({position.x < 0 ? right : position.x, position.y < 0 ? anchor : position.y,
            size.x,size.y}, width,height);
    };
    if (dragging || (compact && resizingCompact)) {
        Vec2 mouse;
        ui.mousePosition(&mouse);
        auto bounds = target();
        if (dragging) {
            bounds.x = mouse.x - dragOffset.x;
            bounds.y = mouse.y - dragOffset.y;
        } else {
            bounds.w = std::clamp(mouse.x+resizeOffset-bounds.x,minWidth*HudScale(),std::max(width,minWidth*HudScale()));
            layout.width = bounds.w/HudScale();
        }
        bounds = FitHudBox(bounds,width,height);
        position = {bounds.x,bounds.y};
        dirtyLayout = true;
    }
    static bool wasMoving{};
    const auto pose = hudMotion.Update(requested,target(),now,resetLayout);
    // Commit the exact destination before reading back interactive ImGui geometry.
    const bool settled = wasMoving && !pose.moving;
    wasMoving = pose.moving;
    if (!pose.alpha && requested == HudShape::hidden) {
        resetLayout = false;
        return false;
    }
    const bool interactive = idleHud.editing && !pose.moving;
    const bool full = pose.face == HudShape::full;
    const auto& displayedFight = snapshot.current && !(full && livePrevious && snapshot.previous) ? snapshot.current : snapshot.previous;
    const auto* fight = displayedFight.get();
    const auto& rankingOwner = fight ? displayedFight : snapshot.waiting;
    if (!rankingOwner) return false;
    const auto& rows = *rankingOwner;
    if (rows.id != hudFightId || rows.start != hudFightStart || (hudPage == HudPage::member && !rows.members.contains(liveMember))) {
        hudFightId = rows.id;
        hudFightStart = rows.start;
        ShowHudPage(HudPage::ranking);
    }
    const auto& b = pose.box;
    const bool allowResize = full && interactive;
    const auto baseFont = ui.fontSize();
    const bool applyBounds = resetLayout || dragging || !allowResize || prior != requested || settled;
    if (applyBounds) ui.nextPosition({b.x,b.y},condAlways,{});
    if (!allowResize || resetLayout || prior != requested || settled) ui.nextSize({b.w,b.h},condAlways);
    resetLayout = false;
    if (allowResize) {
        const auto low = Pixels({320,206});
        ui.constrainSize(low,{std::max(low.x,width),std::max(low.y,height)},nullptr,nullptr);
    }
    // Preserve the normal font scale outside this window, including the settings page.
    struct RestoreStyle {
        ~RestoreStyle() { motionScale = drawAlpha = 1.F; }
    } restore;
    const auto natural = Pixels(full ? preferences.size : pose.face == HudShape::small ?
        Vec2{preferences.small.width,140} : Vec2{preferences.micro.width,36});
    if (pose.moving) motionScale = std::clamp(std::min(b.w/natural.x,b.h/natural.y),.25F,1.F);
    drawAlpha = pose.alpha * pose.content;
    ui.opacity(preferences.alpha*pose.alpha);
    ui.styleColor(2,surface);
    ui.styleColor(5,Faded(border));
    ui.styleVec(2,full ? Pixels({hudInset,hudInset}) : Vec2{});
    ui.styleVec(5,{1,1}); // ImGuiStyleVar_WindowMinSize
    ui.styleFloat(3,(full?3:6)*HudScale());
    ui.styleFloat(4,1);
    ui.styleVec(14,{0,0});
    ui.styleFloat(0,std::max(.001F,drawAlpha)); // ImGui alpha for standard widgets
    const int flags = noTitle|noSavedSettings|noMove|noCollapse|noFocusOnAppearing|noScrollbar|noScrollWithMouse|
        (interactive ? 0 : noInput) | (allowResize ? 0 : noResize);
    const bool visible = ui.begin(Label("hud.window").c_str(),nullptr,flags);
    HudBox actual = b;
    if (visible) {
        if (baseFont>0) ui.fontScale((full?hudFont:15.F)*HudScale()/baseFont);
        Vec2 available;
        ui.available(&available);
        available = LayoutUnits(available);
        if (!full) CompactHud(rankingOwner,pose.face,interactive,available);
        else {
            const bool partial = snapshot.activeSeats && (snapshot.activeSeats < captureSeatCount || !snapshot.nativeHealthWrite);
            HudHeading(fight, snapshot, partial, interactive, available.x, hudKey.Feedback());
            if (snapshot.activeSeats) {
                const auto page = hudPage;
                const auto& detail = CachedHudDetails(displayedFight, page);
                const float bodyHeight = available.y - headingHeight - enemiesHeight - footerHeight;
                const auto rowStep = page == HudPage::member && liveMode < 4 ? skillHeight : rowHeight;
                const auto capacity = static_cast<std::size_t>(std::max(1.F, std::floor((bodyHeight - columnHeight) / rowStep)));
                const auto count = page == HudPage::ranking ? rows.members.size() : detail.size();
                const auto begin = HudCursor();
                double total{};
                if (page == HudPage::ranking) total = HudRanking(rows, rankingOwner, interactive, available.x, capacity);
                else {
                    DrawHudDetail(rows, page, detail, available.x, capacity, interactive);
                    for (const auto& [id, member] : rows.members) total += Metric(member, liveMode);
                }
                const auto end = HudCursor();
                const float remaining = bodyHeight - (end.y - begin.y);
                if (remaining > 0) HudSpace({1, remaining});
                if (page == hudPage) HudPageControls(fight, page, count, capacity, interactive, available.x);
                else HudSpace({1, enemiesHeight});
                HudFooter(fight, total, interactive, available.x);
            } else Text(T("hud.hint.log"));
        }
        if (interactive) {
            Vec2 pos,size;
            ui.getPosition(&pos);
            ui.getSize(&size);
            actual = {pos.x,pos.y,size.x,size.y};
        }
    }
    RecordLayout(mouseDown, allowResize && visible);
    ui.end();
    ui.popStyle(6);
    ui.popColor(2);
    if (interactive && visible) ShapeDock(actual,baseFont);
    return visible;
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
    return DrawOverlayFrame(snapshot, nativeMenuOpen, mainOpen && main->BlockUserInput.load(), gesture);
}

void DrawSettings(const Meter& live)
{
    MenuSheet sheet("##meterSettings");
    Settings(live);
}

void DrawHistory(const Meter& live, unsigned activeSeats)
{
    MenuSheet sheet("##meterHistory");
    PickSession(Section(T("menu.history.title"), MenuMark::clock, "menu.session.refresh", MenuMark::refresh));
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
    const bool back = Section(Locales().Format("menu.fight.title",
        {fight->Title(), Locales().Format("menu.unit.seconds",
            {Number(static_cast<double>(std::max(fight->end, fight->start) - fight->start) / 1000.0)})}), MenuMark::none,
        browserMember && fight->members.contains(browserMember) ? "menu.history.back" : nullptr, MenuMark::back, true);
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
    if (back) {
        browserMember = 0;
        browserBreakdown = {};
        return;
    }
    const bool archivedDetail = view != &live && sessions.HasArchivedDetail(fight->id);
    if (archivedDetail && browserMember) {
        std::optional<std::size_t> requested;
        if (detailLoad) Text(T("menu.archive.detail_loading"));
        else if (!sessions.DetailOpen(fight->id)) {
            if (MenuButton("menu.archive.load_detail")) requested = 0;
        } else if (sessions.DetailPages() > 1) {
            const auto page = sessions.DetailPage();
            Text(Locales().Format("menu.archive.segment", {std::to_string(page + 1), std::to_string(sessions.DetailPages())}));
            if (page && MenuButton("menu.archive.earlier", MenuMark::back)) requested = page - 1;
            if (page + 1 < sessions.DetailPages()) {
                if (page) ui.sameLine(0, -1);
                if (MenuButton("menu.archive.later", MenuMark::next)) requested = page + 1;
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
