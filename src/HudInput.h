#pragma once

#include <cstdint>

namespace party {
// Keep the original 1..12 preference values for F1..F12.
constexpr bool HudBindingKey(unsigned key)
{
    return (key >= 1 && key <= 12) || (key >= '0' && key <= '9') || (key >= 'A' && key <= 'Z');
}

class HudKeyRecorder {
public:
    void Begin(int frame, bool held) { lastFrame = frame; waitForRelease = held; }
    bool Active() const { return lastFrame >= 0; }
    void Cancel() { lastFrame = -1; }

    // A gap means the settings page stopped rendering. Never apply a stale capture.
    unsigned Poll(int frame, bool cancel, unsigned primary, bool multiple)
    {
        if (!Active()) return 0;
        if (cancel || frame - lastFrame != 1) { Cancel(); return 0; }
        lastFrame = frame;
        if (!primary) waitForRelease = false;
        if (multiple) waitForRelease = true;
        if (waitForRelease || !HudBindingKey(primary)) return 0;
        Cancel();
        return primary;
    }

private:
    int lastFrame{-1};
    bool waitForRelease{};
};

constexpr bool HudModifiersMatch(unsigned required, bool ctrl, bool shift)
{
    return required == (static_cast<unsigned>(ctrl) | (static_cast<unsigned>(shift) << 1));
}

enum class HudGesture { none, tap, hold };

struct HudKeyFeedback {
    float progress{};
    bool tapFlash{};
};

class HudKeyGesture {
public:
    static constexpr std::uint64_t holdMs = 250;
    static constexpr std::uint64_t flashMs = 180;
    HudKeyFeedback Feedback() const { return feedback; }

    HudGesture Update(bool down, bool allowed, std::uint64_t now)
    {
        if (!allowed) {
            state = down ? State::suppressed : State::idle;
            feedback = {};
            flashUntil = 0;
            return HudGesture::none;
        }
        if (!down) {
            const bool tapped = state == State::pressed && now - start < holdMs;
            if (tapped) flashUntil = now + flashMs;
            feedback = {0.F, now < flashUntil};
            state = State::idle;
            return tapped ? HudGesture::tap : HudGesture::none;
        }
        if (state == State::idle) {
            flashUntil = 0;
            start = now;
            state = State::pressed;
        }
        if (state == State::pressed && now - start >= holdMs) state = State::holding;
        feedback = {state == State::holding ? 1.F :
            state == State::pressed ? static_cast<float>(now - start) / holdMs : 0.F, false};
        return state == State::holding ? HudGesture::hold : HudGesture::none;
    }

private:
    enum class State { idle, suppressed, pressed, holding };
    State state{State::suppressed};
    std::uint64_t start{}, flashUntil{};
    HudKeyFeedback feedback{};
};

}
