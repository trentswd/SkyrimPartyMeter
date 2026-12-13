// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once
#include "HudInput.h"
#include <algorithm>
#include <cmath>

namespace party {
enum class HudShape : unsigned { full, small, micro, hidden };

enum class HudPhase { idle, combat, report };

struct HudDisplay {
    HudShape combat{HudShape::full}, report{HudShape::full}, idle{HudShape::small};
    unsigned reportSeconds{8}, peekSeconds{8};

    HudShape For(HudPhase phase) const
    {
        return phase == HudPhase::combat ? combat : phase == HudPhase::report ? report : idle;
    }
};

// The report starts on disengagement, not when the archive closes the fight.
// The automatic phase keeps progressing underneath a temporary manual view.
struct HudIdle {
    HudShape shape{HudShape::full};
    HudPhase phase{HudPhase::idle};
    unsigned fight{};
    bool editing{}, holding{};
    std::uint64_t activity{}, reportAt{}, peekUntil{}, contactUntil{};

    bool Step(std::uint64_t now, const HudDisplay& display, unsigned encounter,
        std::uint64_t hostile, bool engaged, bool menu, HudGesture gesture)
    {
        const bool began = encounter && fight != encounter;
        const bool contact = encounter && (began || hostile != activity);
        fight = encounter;
        activity = hostile;
        // Hostile writes can precede the first combat-target sample, or come
        // from an effect with no target edge. Bridge two 500 ms roster polls.
        if (!encounter || engaged) contactUntil = 0;
        else if (contact) contactUntil = now + 1000;
        if (encounter && (engaged || now < contactUntil)) phase = HudPhase::combat;
        else if (phase == HudPhase::combat) {
            phase = HudPhase::report;
            reportAt = now;
        }
        if (phase == HudPhase::report && now - reportAt >= display.reportSeconds * 1000ULL)
            phase = HudPhase::idle;

        const bool hold = gesture == HudGesture::hold;
        const bool edit = hold || menu;
        const bool tap = gesture == HudGesture::tap;
        const bool advance = tap && shape == HudShape::full && !began;
        if (tap || (editing && !edit)) peekUntil = now + display.peekSeconds * 1000ULL;
        if (tap || (hold && !holding)) shape = HudShape::full;
        else if (edit) {
            if (shape == HudShape::hidden) shape = HudShape::full;
        } else if (now >= peekUntil) shape = display.For(phase);
        editing = edit;
        holding = hold;
        return advance;
    }

    void Select(HudShape next)
    {
        if (editing && next != HudShape::hidden) shape = next;
    }
};
struct HudBox {
    float x{}, y{}, w{}, h{};
    bool operator==(const HudBox&) const = default;
};

inline HudBox FitHudBox(HudBox box, float width, float height)
{
    box.w = std::clamp(box.w, 1.F, std::max(1.F,width));
    box.h = std::clamp(box.h, 1.F, std::max(1.F,height));
    box.x = std::clamp(box.x, 0.F, std::max(0.F,width-box.w));
    box.y = std::clamp(box.y, 0.F, std::max(0.F,height-box.h));
    return box;
}

struct HudPose {
    HudBox box;
    HudShape face{HudShape::full};
    float alpha{1}, content{1};
    bool moving{};
};

class HudMotion {
public:
    HudPose Update(HudShape next, HudBox end, std::uint64_t now, bool snap = false)
    {
        const bool hide = next == HudShape::hidden;
        if (!started || snap) {
            started = true;
            goal = next;
            duration = 0;
            current = {end, hide ? HudShape::full : next, hide ? 0.F : 1.F};
        }
        if (goal != next) {
            fade = hide || goal == HudShape::hidden;
            duration = fade ? 200 : next == HudShape::full ? 270 : 230;
            from = current;
            start = now;
            goal = next;
        }
        if (!duration || now-start >= duration) {
            duration = 0;
            if (hide) { current.alpha = 0; current.moving = false; }
            else current = {end,next};
        } else {
            const float t = static_cast<float>(now-start) / duration;
            const float f = t*t*(3-2*t);
            current.alpha = std::lerp(from.alpha, hide ? 0.F : 1.F, f);
            current.moving = true;
            if (fade) {
                current.box = hide ? from.box : end;
                current.face = hide ? from.face : next;
                current.content = 1;
            } else {
                const auto& a = from.box;
                current.box = {std::lerp(a.x,end.x,f),std::lerp(a.y,end.y,f),
                               std::lerp(a.w,end.w,f),std::lerp(a.h,end.h,f)};
                current.face = f < .5F ? from.face : next;
                current.content = from.face == next ? 1.F : std::min(1.F,std::abs(f-.5F)*4);
            }
        }
        return current;
    }
private:
    bool started{}, fade{};
    unsigned duration{};
    std::uint64_t start{};
    HudShape goal{};
    HudPose from{}, current{};
};
}
