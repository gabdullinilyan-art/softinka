#pragma once

#include <cstdint>

namespace so2::auto_fire_input {

enum class Action { none, press, release };

// The caller confirms that the guest applied this target before marking it
// eligible. Press immediately after that confirmation; waiting here adds
// latency without making the guest state any safer.
class Pulse {
public:
    Action next(std::uint64_t now_ms, bool eligible, std::uint32_t owner,
                int bone, bool left_button_held, bool force_release = false) {
        if (down_) {
            // Exact collider and guest ACK can disappear between render frames.
            // Keep an already dispatched press long enough for the guest input
            // tick to observe it. A deliberate stop or a *different ready*
            // target still releases the old press immediately.
            if (force_release ||
                (eligible && (owner_ != owner || bone_ != bone))) {
                owner_ = 0;
                return Action::release;
            }
            if (now_ms >= release_at_) return Action::release;
            return Action::none;
        }
        if (force_release || !eligible || !owner || left_button_held) {
            owner_ = 0;
            return Action::none;
        }
        // A different opponent can become ready during the cooldown of the
        // previous shot. The old owner's cadence must not delay that first
        // shot; a repeated shot at the same owner still respects the gap.
        if (now_ms < next_press_at_ && owner == last_press_owner_)
            return Action::none;
        owner_ = owner;
        bone_ = bone;
        return Action::press;
    }

    void dispatched(Action action, std::uint64_t now_ms) {
        if (action == Action::press) {
            down_ = true;
            last_press_owner_ = owner_;
            release_at_ = now_ms + 40;
        } else if (action == Action::release) {
            down_ = false;
            next_press_at_ = now_ms + 55;
        }
    }

    bool down() const { return down_; }

    // The render callback may stop running while a synthetic button is down.
    // A separate, owned watchdog uses this deadline without changing target
    // eligibility or starting a new pulse.
    bool release_due(std::uint64_t now_ms) const {
        return down_ && now_ms >= release_at_;
    }

private:
    bool down_ = false;
    std::uint32_t owner_ = 0;
    std::uint32_t last_press_owner_ = 0;
    int bone_ = -1;
    std::uint64_t release_at_ = 0;
    std::uint64_t next_press_at_ = 0;
};

} // namespace so2::auto_fire_input
