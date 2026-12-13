#include "kaiupdater/input_tracker.hpp"

#include <cstdlib>

namespace kaiupdater {

void InputTracker::update(const InputSnapshot& input) {
    std::uint32_t now_mask = 0;
    if (input.a_held) now_mask |= bit(Button::A);
    if (input.b_held) now_mask |= bit(Button::B);
    if (input.x_held) now_mask |= bit(Button::X);
    if (input.y_held) now_mask |= bit(Button::Y);
    if (input.l_held) now_mask |= bit(Button::L);
    if (input.r_held) now_mask |= bit(Button::R);
    if (input.left_held) now_mask |= bit(Button::Left);
    if (input.right_held) now_mask |= bit(Button::Right);
    if (input.minus_held) now_mask |= bit(Button::Minus);
    if (input.plus_held) now_mask |= bit(Button::Plus);

    const bool any_held = now_mask != 0 || input.up_held || input.down_held || input.touch.active;
    if (input.boundary_reset) {
        suppress_ = true;
    } else if (suppress_ && !any_held) {
        suppress_ = false;
    }

    edge_mask_ = suppress_ ? 0u : (now_mask & ~prev_mask_);
    prev_mask_ = now_mask;

    up_step_ = up_rep_.step(input.up_held, suppress_);
    down_step_ = down_rep_.step(input.down_held, suppress_);

    gesture_ = TouchGesture{};
    if (!suppress_) {
        if (input.touch.active && !prev_touch_) {
            touch_start_x_ = input.touch.x;
            touch_start_y_ = input.touch.y;
            touch_dragged_ = false;
        } else if (input.touch.active && prev_touch_) {
            if (std::abs(input.touch.y - touch_start_y_) > 18) {
                touch_dragged_ = true;
            }
        } else if (!input.touch.active && prev_touch_ && !touch_dragged_) {
            gesture_.tap = true;
            gesture_.tap_x = touch_start_x_;
            gesture_.tap_y = touch_start_y_;
        }
    }
    prev_touch_ = input.touch.active;
}

} // namespace kaiupdater
