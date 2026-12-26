#pragma once

#include "visuals/camera/third_person_camera.hpp"
#include "game/player_skeleton.hpp"
#include <algorithm>

namespace so2::nerest::anti_aim {

struct Settings {
    int mode = 2; // 0=off, 1=fixed pitch, 2=two-point jitter.
    float pitch_a = -80.f, pitch_b = 80.f;
    unsigned interval_ms = 100;
    int yaw_mode = 2; // 0=keep, 1=fixed offset, 2=two-point offset, 3=spin.
    float yaw_a = -120.f, yaw_b = 120.f;
    float spin_dps = 360.f;
};
inline bool has_valid_mode(const Settings& settings) {
    return settings.mode >= 0 && settings.mode <= 2 &&
           settings.yaw_mode >= 0 && settings.yaw_mode <= 3 &&
           (settings.mode != 0 || settings.yaw_mode != 0);
}
enum class State { off, waiting, active, read_error, write_error, suspended, configured, observing };
struct Result { State state = State::off; float pitch = 0; std::uint32_t tick = 0; };
struct Source {
    std::uint64_t actor = 0, identity = 0, system = 0, system_class = 0;
    std::uint64_t world = 0, provider = 0;
    std::uint64_t configuration = 0, configuration_class = 0;
    bool operator==(const Source& b) const {
        return actor == b.actor && identity == b.identity && system == b.system &&
            system_class == b.system_class && world == b.world && provider == b.provider &&
            configuration == b.configuration && configuration_class == b.configuration_class;
    }
};
struct Sample {
    std::uint64_t input = 0, klass = 0;
    std::uint32_t tick = 0;
    float time = 0, pitch = 0, yaw = 0;
};

inline float pitch_limit(float v) { return std::isfinite(v) ? std::clamp(v, -89.f, 89.f) : 0.f; }
class Jitter {
public:
    void reset() { started_ = false; }
    float step(const Settings& settings, std::uint64_t now) {
        if (!started_ || now < previous_ || now - previous_ > 250) { epoch_ = now; started_ = true; }
        previous_ = now;
        const auto interval = std::clamp(settings.interval_ms, 50u, 1000u);
        const bool alternate = settings.mode == 2 && ((now - epoch_) / interval & 1);
        return pitch_limit(alternate ? settings.pitch_b : settings.pitch_a);
    }
private:
    bool started_ = false;
    std::uint64_t epoch_ = 0, previous_ = 0;
};

template<class Read>
bool same_source(const PatchContext& ctx, const Source& s, Read&& read) {
    if (!s.actor || !s.system || !s.world || !s.provider) return false;
    auto eq = [&](std::uint64_t address, std::uint64_t expected) {
        std::uint64_t value = 0;
        return read(ctx, address, &value, 8) && value == expected;
    };
    std::uint64_t stats = 0; std::uint16_t hp = 0;
    return eq(s.actor + 0x10, s.identity) && eq(s.system, s.system_class) &&
        eq(s.system + 0x18, s.actor) && eq(s.system + 0x20, s.world) &&
        eq(s.system + 0x30, s.configuration) && eq(s.configuration, s.configuration_class) &&
        eq(s.world + 0x28, s.provider) &&
        read(ctx, s.actor + 0x70, &stats, 8) && skeleton_detail::pointer(stats) &&
        read(ctx, stats + 0x10, &hp, 2) && hp > 0;
}

template<class Read>
bool resolve(const PatchContext& ctx, std::uint64_t actor, Source& result, Read&& read) {
    result = {};
    if (!skeleton_detail::pointer(actor)) return false;
    visit_camera_graph(ctx, actor, read, [&](const CameraGraphEntry& entry) {
        if (result.system || !entry.system || entry.owner != actor || std::strcmp(entry.name, "ios")) return;
        Source next{}; next.actor = actor; next.system = entry.object; next.system_class = entry.klass;
        if (!read(ctx, actor + 0x10, &next.identity, 8) || !next.identity ||
            !read(ctx, entry.object + 0x20, &next.world, 8) ||
            !skeleton_detail::class_named(ctx, next.world, "njh", read) ||
            !read(ctx, next.world + 0x28, &next.provider, 8) ||
            !skeleton_detail::class_named(ctx, next.provider, "xre", read) ||
            !read(ctx, entry.object + 0x30, &next.configuration, 8) ||
            !skeleton_detail::class_named(ctx, next.configuration, "AimConfiguration", read, &next.configuration_class) ||
            !same_source(ctx, next, read)) return;
        result = next;
    });
    return result.system != 0;
}

template<class Read>
bool sample(const PatchContext& ctx, const Source& source, Sample& result, Read&& read) {
    result = {};
    if (!same_source(ctx, source, read) ||
        !read(ctx, source.provider + 0x10, &result.input, 8) ||
        !skeleton_detail::class_named(ctx, result.input, "owv", read, &result.klass)) return false;
    std::array<std::uint8_t, 0x18> a{}, b{};
    if (!read(ctx, result.input + 0x10, a.data(), a.size()) ||
        !read(ctx, result.input + 0x10, b.data(), b.size()) || a != b || a[0xC] != 1) return false;
    std::memcpy(&result.tick, a.data(), 4); std::memcpy(&result.time, a.data() + 4, 4);
    std::memcpy(&result.pitch, a.data() + 0x10, 4); std::memcpy(&result.yaw, a.data() + 0x14, 4);
    std::uint64_t current = 0;
    return result.tick && std::isfinite(result.time) && std::isfinite(result.pitch) && std::isfinite(result.yaw) &&
        std::fabs(result.pitch) <= 360.f && std::fabs(result.yaw) <= 720.f &&
        read(ctx, source.provider + 0x10, &current, 8) && current == result.input && same_source(ctx, source, read);
}

// Historical name: +0x28/+0x2C are the command's movement Vector2, not a
// second pitch/yaw pair. Keep this reader for diagnostic snapshots only.
template<class Read>
bool wire_angles(const PatchContext& ctx, const Source& source, const Sample& sample,
                 float& pitch, float& yaw, Read&& read) {
    std::uint64_t current = 0;
    if (!sample.input || !same_source(ctx, source, read) ||
        !read(ctx, source.provider + 0x10, &current, 8) || current != sample.input) return false;
    float values[2]{};
    if (!read(ctx, sample.input + 0x28, values, sizeof(values))) return false;
    if (!std::isfinite(values[0]) || !std::isfinite(values[1]) ||
        std::fabs(values[0]) > 720.f || std::fabs(values[1]) > 720.f) return false;
    if (!read(ctx, source.provider + 0x10, &current, 8) || current != sample.input ||
        !same_source(ctx, source, read)) return false;
    pitch = values[0]; yaw = values[1];
    return true;
}

template<class Read>
bool model_pitch(const PatchContext& ctx, const Source& source, float& pitch, Read&& read) {
    std::uint64_t rotation = 0; Quaternion q{};
    if (!same_source(ctx, source, read) || !read(ctx, source.system + 0x38, &rotation, 8) ||
        !skeleton_detail::class_named(ctx, rotation, "eir", read) || !read(ctx, rotation + 0x10, &q, sizeof(q))) return false;
    const float norm = q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w;
    if (!std::isfinite(norm) || norm < .99f || norm > 1.01f) return false;
    pitch = std::asin(std::clamp(2.f*(q.w*q.x-q.y*q.z), -1.f, 1.f)) * 57.2957795f;
    return true;
}

// ios.kjuc clamps inside the game's rotation tick: clamp(input, -MaximumX, -MinimumX).
// Equal bounds force the requested pitch before iwlo/jqcv update rotation and transforms.
// AimConfiguration is shared in this client. Restore its exact original bounds.
class PitchLimits {
public:
    bool pending() const { return owned_[0] || owned_[1]; }
    template<class Read, class Write>
    bool restore(Read&& read, Write&& write) {
        if (!pending()) return true;
        std::uint64_t klass = 0;
        if (!read(ctx_, object_, &klass, 8)) return false;
        if (klass != klass_) { owned_ = {}; return true; }
        std::array<float, 2> current{};
        if (!read(ctx_, object_ + 0x18, current.data(), sizeof(current))) return false;
        // Widen first, then narrow: never publish inverted bounds between two writes.
        const std::size_t first = original_[0] <= current[0] ? 0 : 1;
        for (auto i : {first, 1 - first}) {
            if (!owned_[i]) continue;
            float value = 0;
            if (!read(ctx_, object_ + 0x18 + i*4, &value, 4)) continue;
            if (value == original_[i]) { owned_[i] = false; continue; }
            if (value != last_[i]) continue;
            write(ctx_, object_ + 0x18 + i*4, &original_[i], 4);
            if (read(ctx_, object_ + 0x18 + i*4, &value, 4) && value == original_[i]) owned_[i] = false;
        }
        return !pending();
    }
    template<class Read, class Write>
    bool apply(const PatchContext& ctx, const Source& source, float pitch, Read&& read, Write&& write) {
        if (!std::isfinite(pitch) || pitch < -89.f || pitch > 89.f) return false;
        if (!same_source(ctx, source, read)) { restore(read, write); return false; }
        if (pending() && (!(ctx == ctx_) || object_ != source.configuration || klass_ != source.configuration_class))
            if (!restore(read, write)) return false;
        std::array<float, 2> current{};
        if (!read(ctx, source.configuration + 0x18, current.data(), sizeof(current))) return false;
        if (!pending()) {
            if (!std::isfinite(current[0]) || !std::isfinite(current[1]) ||
                current[0] < -180 || current[1] > 180 || current[0] > current[1]) return false;
            ctx_ = ctx; object_ = source.configuration; klass_ = source.configuration_class;
            original_ = last_ = current;
        }
        const float target = -pitch;
        const std::size_t first = target <= current[0] ? 0 : 1;
        for (auto i : {first, 1 - first}) {
            float value = 0;
            const auto address = object_ + 0x18 + i*4;
            if (!read(ctx, address, &value, 4) || value != (owned_[i] ? last_[i] : original_[i])) {
                restore(read, write); return false;
            }
            if (value == target) continue;
            last_[i] = target; owned_[i] = true;
            const bool written = write(ctx, address, &target, 4);
            if (!written || !read(ctx, address, &value, 4) || value != target) {
                restore(read, write); return false;
            }
        }
        return true;
    }
private:
    std::array<bool, 2> owned_{};
    std::array<float, 2> original_{}, last_{};
    PatchContext ctx_{};
    std::uint64_t object_ = 0, klass_ = 0;
};


} // namespace so2::nerest::anti_aim
