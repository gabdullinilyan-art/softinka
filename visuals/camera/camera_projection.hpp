#pragma once

#include "game/unity_types.hpp"

#include <algorithm>
#include <cmath>

namespace so2::camera_projection {

// Unity/GL layout: column-major (row + column * 4), NDC Y points up.
// A matrix's W row identifies a plane, not the camera position. Recover
// all three coordinates before matching a scanned matrix to the local player.
struct CameraFrame {
    Vector3 eye{};
    Vector3 right{};
    Vector3 up{};
    Vector3 forward{};
    float focal_x = 0.f;
    float focal_y = 0.f;
    float aspect = 0.f;
};

struct ScreenPoint {
    float x = 0.f;
    float y = 0.f;
    float depth = 0.f;
};

struct ScreenBox {
    float left = 0.f;
    float top = 0.f;
    float right = 0.f;
    float bottom = 0.f;
};

inline bool finite(Vector3 v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline bool inspect(const float* m, CameraFrame& output, float expected_aspect = 0.f) {
    output = {};
    if (!m) return false;
    for (int i = 0; i < 16; ++i)
        if (!std::isfinite(m[i])) return false;

    const Vector3 row_x{m[0], m[4], m[8]};
    const Vector3 row_y{m[1], m[5], m[9]};
    const Vector3 row_z{m[2], m[6], m[10]};
    const Vector3 row_w{m[3], m[7], m[11]};
    const float forward_length = len3(row_w);
    if (forward_length < .9f || forward_length > 1.1f) return false;
    const Vector3 forward = row_w * (1.f / forward_length);

    // Small projection jitter/off-center offsets are valid. Large skew and
    // nonorthogonal axes indicate an object/light matrix or arbitrary bytes.
    const float shift_x = dot(row_x, forward);
    const float shift_y = dot(row_y, forward);
    const Vector3 horizontal = row_x - forward * shift_x;
    const Vector3 vertical = row_y - forward * shift_y;
    const float fx = len3(horizontal) / forward_length;
    const float fy = len3(vertical) / forward_length;
    if (fx < .1f || fx > 8.f || fy < .2f || fy > 8.f) return false;
    if (std::fabs(shift_x) > .08f * forward_length ||
        std::fabs(shift_y) > .08f * forward_length) return false;
    const Vector3 right = horizontal * (1.f / (fx * forward_length));
    const Vector3 up = vertical * (1.f / (fy * forward_length));
    if (std::fabs(dot(right, up)) > .025f) return false;
    const float aspect = fy / fx;
    if (aspect < .4f || aspect > 4.f) return false;
    if (expected_aspect > 0.f &&
        (!std::isfinite(expected_aspect) ||
         std::fabs(aspect / expected_aspect - 1.f) > .10f)) return false;

    // Perspective depth depends only on the forward axis. GL, D3D and
    // reversed-Z differ in depth scale/sign but retain this property.
    const float z_scale = dot(row_z, forward);
    if (std::fabs(z_scale) > 1.15f * forward_length ||
        len3(row_z - forward * z_scale) > .025f * forward_length) return false;

    const Vector3 yz = cross(row_y, row_w);
    const Vector3 wx = cross(row_w, row_x);
    const Vector3 xy = cross(row_x, row_y);
    const float determinant = dot(row_x, yz);
    if (!std::isfinite(determinant) || std::fabs(determinant) < .01f) return false;
    const Vector3 eye = (yz * -m[12] + wx * -m[13] + xy * -m[15]) *
                        (1.f / determinant);
    if (!finite(eye) || len3(eye) > 20000.f) return false;
    const float near_term = std::fabs(dot(row_z, eye) + m[14]) / forward_length;
    if (!std::isfinite(near_term) || near_term < .00001f || near_term > 10.f) return false;

    output = {eye, right, up, forward, fx, fy, aspect};
    return true;
}

inline float local_eye_error(const CameraFrame& camera, Vector3 feet,
                             float setback = 0.f, float eye_height = 1.6f) {
    if (!finite(feet) || !std::isfinite(setback) || !std::isfinite(eye_height))
        return INFINITY;
    const Vector3 expected_eye = feet + Vector3{0.f, eye_height, 0.f} -
                                 camera.forward * setback;
    return len3(camera.eye - expected_eye);
}

inline bool matches_local(const CameraFrame& camera, Vector3 feet,
                          float setback = 0.f, float tolerance = 1.75f,
                          float eye_height = 1.6f) {
    return local_eye_error(camera, feet, setback, eye_height) <= tolerance;
}

inline bool project(const float* m, Vector3 world, float width, float height,
                    ScreenPoint& output, float near_depth = .1f) {
    output = {};
    if (!m || !finite(world) || !std::isfinite(width) || !std::isfinite(height) ||
        width <= 0.f || height <= 0.f) return false;
    const float w = m[3] * world.x + m[7] * world.y + m[11] * world.z + m[15];
    if (!std::isfinite(w) || w < near_depth) return false;
    const float x = m[0] * world.x + m[4] * world.y + m[8] * world.z + m[12];
    const float y = m[1] * world.x + m[5] * world.y + m[9] * world.z + m[13];
    const float sx = (.5f + .5f * x / w) * width;
    const float sy = (.5f - .5f * y / w) * height;
    if (!std::isfinite(sx) || !std::isfinite(sy)) return false;
    output = {sx, sy, w};
    // Offscreen endpoints remain valid; box/viewport intersection clips them.
    return true;
}

// Keep independently projected skeleton lines inside the viewport. A box can
// be rejected while a limb is still visible at the screen edge.
inline bool clip_screen_segment(ScreenPoint& a, ScreenPoint& b,
                                float width, float height) {
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.f ||
        height <= 0.f || !std::isfinite(a.x) || !std::isfinite(a.y) ||
        !std::isfinite(b.x) || !std::isfinite(b.y) ||
        !std::isfinite(a.depth) || !std::isfinite(b.depth) ||
        a.depth <= 0.f || b.depth <= 0.f) return false;
    const double dx = double(b.x) - a.x, dy = double(b.y) - a.y;
    double lo = 0., hi = 1.;
    const auto bound = [&](double p, double q) {
        if (p == 0.) return q >= 0.;
        const double t = q / p;
        if (p < 0.) lo = std::max(lo, t);
        else hi = std::min(hi, t);
        return lo <= hi;
    };
    if (!bound(-dx, a.x) || !bound(dx, double(width) - a.x) ||
        !bound(-dy, a.y) || !bound(dy, double(height) - a.y)) return false;
    const ScreenPoint first = a, last = b;
    const auto at = [&](double t) {
        return ScreenPoint{float(std::clamp(double(first.x) + dx * t, 0., double(width))),
                           float(std::clamp(double(first.y) + dy * t, 0., double(height))),
                           float(double(first.depth) +
                                 (double(last.depth) - first.depth) * t)};
    };
    a = at(lo);
    b = at(hi);
    return true;
}

// Angles use Unity world axes: +yaw turns +Z toward +X; +pitch looks up.
// Convert an input source's sign once at the call site, never in this math.
inline bool project_angles(Vector3 feet, float eye_height, float setback,
                           float yaw_degrees, float pitch_up_degrees,
                           float vertical_fov_degrees, Vector3 world,
                           float width, float height, ScreenPoint& output,
                           float near_depth = .1f) {
    output = {};
    if (!finite(feet) || !finite(world) || !std::isfinite(eye_height) ||
        !std::isfinite(setback) || !std::isfinite(yaw_degrees) ||
        !std::isfinite(pitch_up_degrees) || !std::isfinite(width) ||
        !std::isfinite(height) || width <= 0.f || height <= 0.f ||
        !std::isfinite(vertical_fov_degrees) || vertical_fov_degrees < 10.f ||
        vertical_fov_degrees > 170.f) return false;
    constexpr float radians = .01745329251994329577f;
    const float yaw = yaw_degrees * radians;
    const float pitch = pitch_up_degrees * radians;
    const float sy = std::sin(yaw), cy = std::cos(yaw);
    const float sp = std::sin(pitch), cp = std::cos(pitch);
    const Vector3 forward{sy * cp, sp, cy * cp};
    const Vector3 right{cy, 0.f, -sy};
    const Vector3 up{-sy * sp, cp, -cy * sp};
    const Vector3 eye = feet + Vector3{0.f, eye_height, 0.f} - forward * setback;
    const Vector3 delta = world - eye;
    const float depth = dot(delta, forward);
    if (!std::isfinite(depth) || depth < near_depth) return false;
    const float tan_v = std::tan(vertical_fov_degrees * radians * .5f);
    const float tan_h = tan_v * (width / height);
    const float x = (.5f + .5f * dot(delta, right) / (depth * tan_h)) * width;
    const float y = (.5f - .5f * dot(delta, up) / (depth * tan_v)) * height;
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    output = {x, y, depth};
    return true;
}

inline bool make_box(const ScreenPoint& feet, const ScreenPoint& head,
                     float width, float height, ScreenBox& output,
                     float width_scale = .45f) {
    output = {};
    if (!std::isfinite(feet.x) || !std::isfinite(feet.y) ||
        !std::isfinite(head.x) || !std::isfinite(head.y) ||
        !std::isfinite(feet.depth) || !std::isfinite(head.depth) ||
        feet.depth <= 0.f || head.depth <= 0.f ||
        !std::isfinite(width) || !std::isfinite(height) ||
        width <= 0.f || height <= 0.f || !std::isfinite(width_scale) ||
        width_scale < .10f || width_scale > 1.f) return false;
    const float box_height = feet.y - head.y;
    if (box_height < .5f) return false;
    const float center = (feet.x + head.x) * .5f;
    const float half_width = box_height * width_scale * .5f;
    const ScreenBox box{center - half_width, head.y, center + half_width, feet.y};
    if (box.right < 0.f || box.left > width || box.bottom < 0.f || box.top > height)
        return false;
    output = box;
    return true;
}

} // namespace so2::camera_projection
