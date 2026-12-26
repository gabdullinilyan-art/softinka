#pragma once
#include "tools/bunnyhop/controller.hpp"
#include <array>
#include <cstddef>

namespace so2::bunnyhop {
// OS-independent synthetic ownership. Indices are jump, left, right.
// released records physical key-up edges since the last apply, even when a
// complete physical tap happened between ticks. The caller clears those edges.
class KeyboardState {
public:
    template<class Emit>
    bool apply(const Output& output, const std::array<bool, 3>& physical,
               const std::array<bool, 3>& released, Emit emit) {
        const std::array<bool, 3> want{output.jump, output.left, output.right};
        for (std::size_t i = 0; i < owned_.size(); ++i) {
            // A physical hold takes ownership; a physical release has already
            // released the OS key state, including any prior synthetic press.
            if (physical[i] || released[i]) owned_[i] = false;
        }

        bool release_ok = true;
        for (std::size_t i = 0; i < owned_.size(); ++i) {
            if (owned_[i] && !want[i]) {
                if (emit(i, false)) owned_[i] = false;
                else release_ok = false;
            }
        }
        // Never press the opposite direction while an earlier release failed.
        // Keep failed releases owned so a later tick or shutdown can retry.
        if (!release_ok) return false;
        for (std::size_t i = 0; i < owned_.size(); ++i) {
            if (want[i] && !physical[i] && !owned_[i]) {
                if (!emit(i, true)) return false;
                owned_[i] = true;
            }
        }
        return true;
    }

    bool idle() const { return !owned_[0] && !owned_[1] && !owned_[2]; }

private:
    std::array<bool, 3> owned_{};
};
} // namespace so2::bunnyhop
