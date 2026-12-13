// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
// Included in Overlay.cpp. No game objects are accessed on this thread.
struct IdleRow {
    std::string name, share, rate;
    float fraction{}, relative{};
    unsigned hue{};
};

struct IdleTable {
    std::shared_ptr<const Encounter> owner;
    std::string language, pinName, title, time;
    Id pin{};
    std::array<IdleRow,3> top;
    IdleRow single;
    unsigned count{};
};

const IdleTable& IdleRanking(const std::shared_ptr<const Encounter>& fight)
{
    static IdleTable table;
    if (table.owner == fight && table.language == Locales().Language() &&
        table.pin == preferences.pin && table.pinName == preferences.pinName) return table;
    table = {};
    table.owner = fight;
    table.language = Locales().Language();
    table.pin = preferences.pin;
    table.pinName = preferences.pinName;
    table.title = fight->id ? fight->Title() : T("hud.status.idle");
    table.time = Duration(*fight);
    const auto ranked = Ranking(*fight,0);
    if (ranked.empty()) return table;
    const auto seconds = fight->RateSeconds(false);
    double total{};
    for (auto entry : ranked) total += entry->damage;
    const auto makeRow = [&](RankedMember row) {
        const double value = row->damage;
        const double highest = ranked.front()->damage;
        return IdleRow{ActorName(row->actor), Percent(value,total), Number(seconds > 0 ? value/seconds : 0),
            total > 0 ? static_cast<float>(value/total) : 0.F,
            highest > 0 ? static_cast<float>(value/highest) : 0.F, row.hue};
    };
    for (auto row : ranked) {
        if (table.count >= table.top.size()) break;
        table.top[table.count++] = makeRow(row);
    }
    table.single = table.top[0];
    if (table.pin) for (auto row : ranked) {
        if (row->actor.RuntimeId() == table.pin &&
            (table.pin == playerRef || ActorName(row->actor) == table.pinName)) {
            table.single = makeRow(row);
            break;
        }
    }
    return table;
}

void CompactHud(const std::shared_ptr<const Encounter>& owner, HudShape shape, bool interactive, Vec2 area)
{
    const auto& data = IdleRanking(owner);
    auto* list = ui.drawList();
    auto p = HudCursor();
    const bool small = shape == HudShape::small;
    if (interactive) {
        const auto move = HudItem("##moveIdle",{area.x-12,area.y},true);
        ui.sameLine(0,0);
        const auto grip = HudItem("##widthIdle",{12,area.y},true);
        if (move.held && !dragging) {
            Vec2 mouse, pos;
            ui.mousePosition(&mouse);
            ui.getPosition(&pos);
            dragOffset = {mouse.x-pos.x,mouse.y-pos.y};
            dragging = true;
        }
        if (grip.held && !resizingCompact) {
            Vec2 mouse;
            ui.mousePosition(&mouse);
            resizeOffset = Pixels({p.x+area.x,0}).x - mouse.x;
            resizingCompact = true;
        }
    }
    const auto lineHeight = small ? 36.F : area.y;
    Fist(list,Pixels({p.x+18,p.y+lineHeight*.5F}),10*HudScale(),activeSignal);
    if (small) {
        const auto split = 44+TextWidth(data.time);
        HudCell(list,{p.x+35,p.y},split-34,lineHeight,data.time,brass);
        HudRect(list,{p.x+split,p.y+11},{p.x+split+1,p.y+25},border,0);
        HudCell(list,{p.x+split+10,p.y},area.x-split-19,lineHeight,data.title,ink);
        HudRule(list,{p.x+8,p.y+lineHeight-1},area.x-16);
    }
    const auto* unit = T("hud.idle.dps");
    const auto unitWidth = TextWidth(unit)+1;
    const auto count = small ? data.count : data.count ? 1u : 0u;
    if (!count && !small) HudCell(list,{p.x+37,p.y},area.x-47,lineHeight,data.title,muted);
    float rateWidth = 0, shareWidth = 0;
    for (unsigned i=0;i<count;++i) {
        const auto& r = small ? data.top[i] : data.single;
        rateWidth = std::max(rateWidth,TextWidth(r.rate)+1);
        shareWidth = std::max(shareWidth,TextWidth(r.share)+1);
    }
    for (unsigned i=0;i<count;++i) {
        const auto& r = small ? data.top[i] : data.single;
        const auto y = small ? p.y+41+30*i : p.y;
        const auto h = small ? 28.F : area.y;
        if (small) Band(list,Pixels({p.x+8,y}),Pixels({p.x+area.x-8,y+h}),r.relative,r.hue,false,HudScale());
        else if (r.fraction > 0) HudRect(list,{p.x+2,y+h-3},{p.x+2+(area.x-4)*r.fraction,y+h-1},r.hue,0);
        const float right = p.x+area.x-(small?15:11);
        const float nameX = p.x+(small?16:35);
        const bool showUnit = right-nameX-rateWidth-shareWidth-unitWidth >= 48;
        const auto rateX = right-rateWidth-(showUnit?unitWidth+6:0);
        const auto shareX = rateX-shareWidth-15;
        HudCell(list,{nameX,y},shareX-nameX-5,h,r.name,ink);
        HudCell(list,{shareX,y},shareWidth,h,r.share,muted,true);
        HudCell(list,{rateX,y},rateWidth,h,r.rate,ink,true);
        if (showUnit) HudCell(list,{right-unitWidth,y},unitWidth,h,unit,muted,true);
        if (!small) HudRect(list,{rateX-8,y+h*.5F-7},{rateX-7,y+h*.5F+7},border,0);
    }
    if (interactive) HudRect(list,{p.x+area.x-5,p.y+area.y*.5F-9},
        {p.x+area.x-1,p.y+area.y*.5F+9},activeSignal,2);
}

// A separate ImGui window stays outside the ranking's scroll and resize area.
void ShapeDock(HudBox box, float baseFont)
{
    const auto scale = HudScale();
    const float w = 216*scale, h = 36*scale;
    const float bottom = box.y+box.h+6*scale, top = box.y-h-6*scale;
    const float y = !clientSize.y || bottom+h <= clientSize.y ? bottom :
        top >= 0 ? top : std::max(0.F,box.y+box.h-h-6*scale);
    ui.nextPosition({std::max(0.F,box.x+box.w-w),y},condAlways,{});
    ui.nextSize({w,h},condAlways);
    ui.styleVec(2,Pixels({3,3}));
    ui.styleVec(14,{0,0});
    ui.styleVec(5,{1,1});
    ui.styleFloat(3,6*scale);
    ui.styleColor(2,surface);
    ui.styleColor(5,border);
    if (ui.begin("##partyMeterShapes",nullptr,noTitle|noSavedSettings|noResize|noMove|noCollapse|
        noFocusOnAppearing|noScrollbar|noScrollWithMouse|noNavFocus|noNavInputs)) {
        if (baseFont>0) ui.fontScale(14*scale/baseFont);
        auto* list = ui.drawList();
        constexpr std::array ids{"##full","##small","##micro"};
        for (unsigned i=0;i<3;++i) {
            if (i) ui.sameLine(0,0);
            const auto p = HudCursor();
            const auto shape = static_cast<HudShape>(i);
            const auto hit = HudItem(ids[i],{70,30},true);
            const bool selected = idleHud.shape == shape;
            const auto tone = selected ? activeSignal : hit.hovered ? ink : muted;
            if (selected || hit.hovered) HudRect(list,p,{p.x+69,p.y+30},selected?Color(28,60,65):hoverFill,4);
            if (selected) HudRect(list,{p.x+3,p.y+28},{p.x+66,p.y+30},activeSignal,1);
            const auto* name = T(shapeLabels[i]);
            const bool glyph = TextWidth(name)<44;
            if (glyph) {
                const auto half = 8.F-2.5F*i;
                const auto x = p.x+6;
                const auto y0 = p.y+15-half, y1 = p.y+15+half;
                HudRect(list,{x,y0},{x+16,y1},tone,2);
                HudRect(list,{x+1.5F,y0+1.5F},{x+14.5F,y1-1.5F},surface,1);
                for(unsigned j=0;j<3-i;++j)
                    HudRect(list,{x+4,y0+3+4*j},{x+12-2*j,y0+4+4*j},tone,0);
            }
            const auto inset = glyph?26.F:3.F;
            if (HudCell(list,{p.x+inset,p.y},67-inset,30,name,tone) && hit.hovered && ui.beginTooltip()) {
                Text(name); ui.endTooltip();
            }
            if (hit.clicked) idleHud.Select(shape);
        }
    }
    ui.end();
    ui.popColor(2);
    ui.popStyle(4);
}
