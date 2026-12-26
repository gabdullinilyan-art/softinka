#pragma once
#include "features/norec/recoil_sensor.hpp"
#include <algorithm>
#include <cmath>

namespace so2::recoil_input {
struct Motion {
    bool ready = false;
    nerest::RecoilSample previous{};
    float remainder_x = 0.f, remainder_y = 0.f;
    void reset() { *this = {}; }
    // Returns relative mouse motion from the recoil-only angle delta. User
    // camera motion is not part of the sensor, so aiming does not feed back.
    void step(const nerest::RecoilSample& sample, float focal_x, float focal_y,
              float width, float height, float strength, float gain, int& dx, int& dy) {
        dx = dy = 0;
        if (!sample.weapon || !sample.identity || !sample.sampled_ms ||
            !std::isfinite(sample.yaw_degrees) || !std::isfinite(sample.pitch_degrees) ||
            !std::isfinite(sample.shot_time) || !std::isfinite(focal_x) ||
            !std::isfinite(focal_y) || focal_x <= 0.f || focal_y <= 0.f ||
            !std::isfinite(width) || !std::isfinite(height) || width <= 0.f || height <= 0.f ||
            !std::isfinite(strength) || strength < 0.f || strength > 1.f ||
            !std::isfinite(gain) || gain <= 0.f || gain > 5.f) { reset(); return; }
        const bool discontinuity = !ready || sample.weapon != previous.weapon ||
            sample.identity != previous.identity || sample.sampled_ms < previous.sampled_ms ||
            sample.sampled_ms - previous.sampled_ms > 150 || sample.shot_time < previous.shot_time;
        const float yaw = sample.yaw_degrees - previous.yaw_degrees;
        const float pitch = sample.pitch_degrees - previous.pitch_degrees;
        previous = sample;
        if (discontinuity || std::fabs(yaw) > 20.f || std::fabs(pitch) > 20.f) {
            ready = true; remainder_x = remainder_y = 0.f; return;
        }
        constexpr float radians = .01745329252f;
        const float x = -std::tan(yaw*radians)*focal_x*width*.5f*strength*gain + remainder_x;
        const float y = std::tan(pitch*radians)*focal_y*height*.5f*strength*gain + remainder_y;
        dx = static_cast<int>(std::clamp(x, -40.f, 40.f));
        dy = static_cast<int>(std::clamp(y, -60.f, 60.f));
        // Keep subpixel movement, but never queue a capped burst across ticks.
        remainder_x = std::fabs(x) < 40.f ? x - dx : 0.f;
        remainder_y = std::fabs(y) < 60.f ? y - dy : 0.f;
    }
};
} // namespace so2::recoil_input
