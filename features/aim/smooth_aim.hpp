#pragma once

#include <algorithm>
#include <cmath>

namespace so2::smooth_aim {

struct Step { int x = 0, y = 0; };

// Smooth is calibrated at 60 Hz; fractional counts survive integer SendInput.
// Reset on release, lost focus/camera/target, or a different target/bone.
class Motion {
public:
    void reset() { remainder_x_ = remainder_y_ = 0.f; }
    Step step(float dx, float dy, float smooth, float gain, float seconds) {
        if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(smooth) ||
            !std::isfinite(gain) || !std::isfinite(seconds) || seconds <= 0.f) {
            reset(); return {};
        }
        smooth = std::clamp(smooth, 1.f, 30.f);
        gain = std::clamp(gain, .05f, 5.f);
        seconds = std::min(seconds, .05f); // No catch-up jump after a stalled frame.
        const float alpha = smooth <= 1.f ? 1.f :
            -std::expm1(std::log1p(-1.f / smooth) * seconds * 60.f);
        return {axis(dx, alpha, gain, remainder_x_), axis(dy, alpha, gain, remainder_y_)};
    }
private:
    float remainder_x_ = 0.f, remainder_y_ = 0.f;
    static int axis(float error, float alpha, float gain, float& remainder) {
        if (std::fabs(error) < .5f) { remainder = 0.f; return 0; }
        if (error * remainder < 0.f) remainder = 0.f;
        const float desired = std::clamp(error * alpha * gain + remainder, -100.f, 100.f);
        const int count = static_cast<int>(desired);
        remainder = desired - static_cast<float>(count);
        return count;
    }
};
} // namespace so2::smooth_aim
