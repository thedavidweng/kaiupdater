#pragma once

#include <cstdint>

#include "kaiupdater/platform_services.hpp"

namespace kaiupdater {

enum class Button : std::uint8_t {
    A = 0,
    B,
    X,
    Y,
    L,
    R,
    Left,
    Right,
    Minus,
    Plus,
    Count,
};

class NavRepeater {
public:
    bool step(bool now_held, bool suppress) {
        if (suppress || !now_held) {
            held_ = false;
            frames_ = 0;
            return false;
        }
        if (!held_) {
            held_ = true;
            frames_ = 0;
            return true;
        }
        ++frames_;
        return frames_ >= 18 && ((frames_ - 18) % 4 == 0);
    }

private:
    bool held_ = false;
    int frames_ = 0;
};

struct TouchGesture {
    bool tap = false;
    std::int32_t tap_x = 0;
    std::int32_t tap_y = 0;
};

class InputTracker {
public:
    void update(const InputSnapshot& input);

    [[nodiscard]] bool pressed(Button button) const {
        return (edge_mask_ & bit(button)) != 0;
    }
    [[nodiscard]] bool suppress_until_release() const { return suppress_; }
    void suppress() { suppress_ = true; }

    [[nodiscard]] bool up_step() const { return up_step_; }
    [[nodiscard]] bool down_step() const { return down_step_; }
    [[nodiscard]] const TouchGesture& touch() const { return gesture_; }

private:
    static constexpr std::uint32_t bit(Button button) {
        return 1u << static_cast<std::uint8_t>(button);
    }

    std::uint32_t prev_mask_ = 0;
    std::uint32_t edge_mask_ = 0;
    bool suppress_ = false;

    NavRepeater up_rep_;
    NavRepeater down_rep_;
    bool up_step_ = false;
    bool down_step_ = false;

    bool prev_touch_ = false;
    std::int32_t touch_start_x_ = 0;
    std::int32_t touch_start_y_ = 0;
    bool touch_dragged_ = false;
    TouchGesture gesture_;
};

} // namespace kaiupdater
