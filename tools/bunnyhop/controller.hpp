#pragma once
#include <algorithm>
#include <cstdint>

namespace so2::bunnyhop {
struct Settings {
    std::uint64_t jump_down_ms = 24, jump_up_ms = 24, strafe_hold_ms = 60;
    int mouse_deadzone = 2;
};

struct Input {
    std::uint64_t now_ms = 0;
    bool active = false;
    bool strafe_enabled = false;
    bool physical_jump = false, physical_left = false, physical_right = false,
         physical_back = false;
    int mouse_dx = 0;
};

struct Output {
    bool jump = false, left = false, right = false;
};

// Timing-based input scheduling: no grounded samples or game-state access.
// The game's physics determines whether these inputs produce acceleration.
// Output is desired synthetic key ownership; the caller emits transitions.
class Controller {
public:
    Output step(const Input& input, const Settings& settings) {
        if (!input.active) { reset(); return {}; }
        if (clock_ready_ && input.now_ms < last_tick_ms_) reset();
        clock_ready_ = true;
        last_tick_ms_ = input.now_ms;

        const auto down_ms = std::clamp<std::uint64_t>(settings.jump_down_ms, 8, 100);
        const auto up_ms = std::clamp<std::uint64_t>(settings.jump_up_ms, 8, 100);
        const auto hold_ms = std::clamp<std::uint64_t>(settings.strafe_hold_ms, 8, 250);
        const int deadzone = std::clamp(settings.mouse_deadzone, 1, 100);
        Output output{};

        if (input.physical_jump) {
            // A real held jump belongs to the user. Release synthetic ownership
            // and start a fresh pulse only after the physical key is released.
            pulse_ready_ = false;
            jump_down_ = false;
        } else {
            if (!pulse_ready_) {
                pulse_ready_ = true;
                jump_down_ = true;
                phase_started_ms_ = input.now_ms;
            } else if (input.now_ms - phase_started_ms_ >= (jump_down_ ? down_ms : up_ms)) {
                jump_down_ = !jump_down_;
                // Schedule from this emitted transition, with no catch-up
                // burst if a slow frame crosses several nominal deadlines.
                phase_started_ms_ = input.now_ms;
            }
            output.jump = jump_down_;
        }

        if (!input.strafe_enabled || input.physical_left || input.physical_right ||
            input.physical_back) {
            strafe_direction_ = 0;
            strafe_started_ms_ = 0;
        } else {
            // Mouse motion outside the deadzone renews a bounded A/D hold.
            // Comparisons avoid abs(INT_MIN); no mouse motion is synthesized.
            if (input.mouse_dx < -deadzone || input.mouse_dx > deadzone) {
                strafe_direction_ = input.mouse_dx < 0 ? -1 : 1;
                strafe_started_ms_ = input.now_ms;
            } else if (strafe_direction_ && input.now_ms - strafe_started_ms_ >= hold_ms) {
                strafe_direction_ = 0;
            }
            output.left = strafe_direction_ < 0;
            output.right = strafe_direction_ > 0;
        }
        return output;
    }

    void reset() { *this = {}; }

private:
    bool clock_ready_ = false;
    bool pulse_ready_ = false;
    bool jump_down_ = false;
    int strafe_direction_ = 0;
    std::uint64_t last_tick_ms_ = 0;
    std::uint64_t phase_started_ms_ = 0;
    std::uint64_t strafe_started_ms_ = 0;
};
} // namespace so2::bunnyhop
