#pragma once

#include "game/player_skeleton.hpp"
#include "visuals/camera/third_person_camera.hpp"
#include <algorithm>

namespace so2::nerest::bhop {

inline constexpr unsigned kTickMs = 4;
inline constexpr float kDefaultGain = 35.f;
inline constexpr float kDefaultLimit = 18.f;
inline constexpr std::uint64_t kSampleGapMs = 100;
inline constexpr std::uint64_t kChainGraceMs = 120;

// dump.cs: nip owns hlu and tof. ELF 98EE1C4 reads/writes tof+1C;
// 98E0348 starts a jump, 98E0474 clamps X/Z, 98E2808 maintains +60/+68.
inline constexpr std::uint64_t kVelocity = 0x1C;
inline constexpr std::uint64_t kGrounded = 0x5C;
inline constexpr std::uint64_t kJumpTime = 0x60;
inline constexpr std::uint64_t kJumping = 0x68;

struct Source {
    std::uint64_t actor = 0, identity = 0, system = 0, controller = 0, motion = 0;
    std::uint64_t system_class = 0, controller_class = 0, motion_class = 0;
    bool operator==(const Source& b) const {
        return actor == b.actor && identity == b.identity && system == b.system &&
            controller == b.controller && motion == b.motion && system_class == b.system_class &&
            controller_class == b.controller_class && motion_class == b.motion_class;
    }
};
struct Sample {
    Vector3 velocity{};
    float jump_time = 0;
    bool grounded = false, jumping = false;
    Vector3 actual_velocity{}; // nip.pgon: CharacterController displacement / dt, rotated locally.
};
struct Impulse { bool apply = false; float x = 0, z = 0; };
enum class State { off, waiting, ready, airborne, boosted, read_error, write_error, input_error };
struct Result { State state = State::off; bool valid = false, grounded = false; float speed = 0; };

inline float bounded(float value, float lo, float hi, float fallback) {
    return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
}
inline float speed(const Sample& s) { return std::hypot(s.velocity.x, s.velocity.z); }

template<class Read>
bool same_source(const PatchContext& ctx, const Source& s, Read&& read) {
    if (!s.actor || !s.system || !s.controller || !s.motion) return false;
    auto equals = [&](std::uint64_t address, std::uint64_t expected) {
        std::uint64_t actual = 0;
        return read(ctx, address, &actual, 8) && actual == expected;
    };
    std::uint64_t stats = 0;
    std::uint16_t hp = 0;
    return equals(s.actor + 0x10, s.identity) && equals(s.system, s.system_class) &&
        equals(s.system + 0x18, s.actor) && equals(s.system + 0x48, s.motion) &&
        equals(s.system + 0x58, s.controller) && equals(s.controller, s.controller_class) &&
        equals(s.controller + 0x20, s.motion) && equals(s.motion, s.motion_class) &&
        read(ctx, s.actor + 0x70, &stats, 8) && skeleton_detail::pointer(stats) &&
        read(ctx, stats + 0x10, &hp, sizeof(hp)) && hp > 0;
}

template<class Read>
bool resolve(const PatchContext& ctx, std::uint64_t actor, Source& result, Read&& read) {
    result = {};
    std::uint64_t identity = 0;
    if (!skeleton_detail::pointer(actor) || !read(ctx, actor + 0x10, &identity, 8) || !identity)
        return false;
    visit_camera_graph(ctx, actor, read, [&](const CameraGraphEntry& entry) {
        if (result.motion || !entry.system || entry.owner != actor || std::strcmp(entry.name, "nip")) return;
        Source s{};
        s.actor = actor; s.identity = identity; s.system = entry.object; s.system_class = entry.klass;
        if (!read(ctx, s.system + 0x48, &s.motion, 8) ||
            !read(ctx, s.system + 0x58, &s.controller, 8) ||
            !skeleton_detail::class_named(ctx, s.motion, "tof", read, &s.motion_class) ||
            !skeleton_detail::class_named(ctx, s.controller, "hlu", read, &s.controller_class) ||
            !same_source(ctx, s, read)) return;
        result = s;
    });
    return result.motion != 0;
}

template<class Read>
bool sample(const PatchContext& ctx, const Source& src, Sample& result, Read&& read) {
    result = {};
    if (!same_source(ctx, src, read)) return false;
    // Two equal snapshots reject reads across a physics update. Never cache velocity.
    std::array<std::uint8_t, 0x50> a{}, b{};
    if (!read(ctx, src.motion + kVelocity, a.data(), a.size()) ||
        !read(ctx, src.motion + kVelocity, b.data(), b.size()) || a != b) return false;
    std::memcpy(&result.velocity, a.data(), sizeof(Vector3));
    std::memcpy(&result.actual_velocity, a.data() + 0x28 - kVelocity, sizeof(Vector3));
    std::memcpy(&result.jump_time, a.data() + kJumpTime - kVelocity, 4);
    const auto grounded = a[kGrounded - kVelocity], jumping = a[kJumping - kVelocity];
    if (grounded > 1 || jumping > 1 || !std::isfinite(result.jump_time) ||
        result.jump_time < 0 || result.jump_time > 10 ||
        !skeleton_detail::position_valid(result.velocity) || speed(result) > 150 ||
        !skeleton_detail::position_valid(result.actual_velocity) ||
        std::hypot(result.actual_velocity.x, result.actual_velocity.z) > 150 ||
        std::fabs(result.velocity.y) > 150 || !same_source(ctx, src, read)) return false;
    result.grounded = grounded != 0; result.jumping = jumping != 0;
    return true;
}

// One target change after a witnessed grounded->jump transition, never per polling tick.
// The caller feeds this target to native air acceleration, not the transient tof velocity.
// Standing still, a long landing, a wall stop or missing samples breaks the chain.
class Motion {
public:
    void reset() { *this = {}; }
    Impulse step(const Sample& s, std::uint64_t now, float gain, float limit) {
        if (seen_ && (now < last_ms_ || now - last_ms_ > kSampleGapMs)) reset();
        last_ms_ = now;
        const float current = speed(s);
        if (!std::isfinite(current) || !std::isfinite(s.velocity.y) || !std::isfinite(s.jump_time)) {
            reset(); return {};
        }
        if (!seen_) { seen_ = true; previous_jumping_ = s.jumping; }
        const bool takeoff = armed_ && !previous_jumping_ && s.jumping &&
            s.velocity.y > .1f && s.jump_time < .15f;
        previous_jumping_ = s.jumping;
        if (takeoff) {
            armed_ = false;
            if (current < .2f) { carry_ = 0; return {}; }
            const float previous = air_seen_ && now >= air_ms_ && now - air_ms_ <= kChainGraceMs
                ? carry_ : 0.f;
            const float target = std::min(bounded(limit, 5.f, 40.f, kDefaultLimit),
                std::max(current, previous) * (1.f + bounded(gain, 0.f, 100.f, kDefaultGain) * .01f));
            if (target <= current || gain <= 0) return {};
            const float scale = target / current;
            return {true, s.velocity.x * scale, s.velocity.z * scale};
        }
        if (s.grounded && !s.jumping) {
            armed_ = true;
            if (current < .2f) { carry_ = 0; air_seen_ = false; }
        } else if (!s.grounded && s.jumping) {
            carry_ = current; air_ms_ = now; air_seen_ = true;
        }
        return {};
    }
private:
    bool seen_ = false, previous_jumping_ = false, armed_ = false, air_seen_ = false;
    std::uint64_t last_ms_ = 0, air_ms_ = 0;
    float carry_ = 0;
};

// PlayerTranslationParameters is SHARED by player controllers in this client.
// Keep a bounded, reversible lease; never represent this as a local-only hook.
// Native hlu.irha reads +4C/+50 each simulation step, hxpt reads +54 at takeoff.
class AirParameters {
public:
    bool pending() const { return owned_[0] || owned_[1] || owned_[2]; }
    std::uint64_t object() const { return object_; }
    float original_air_speed() const { return original_[1]; }

    template<class Read, class Write>
    bool restore(Read&& read, Write&& write) {
        if (!pending()) return true;
        std::uint64_t klass = 0;
        if (!read(context_, object_, &klass, 8)) return false;
        if (klass != klass_) { owned_ = {}; return true; } // Recycled object: no stale writes.
        for (std::size_t i = 0; i < 3; ++i) {
            if (!owned_[i]) continue;
            float value = 0;
            if (!read(context_, object_ + 0x4C + i * 4, &value, 4)) continue;
            if (value == original_[i]) { owned_[i] = false; continue; }
            if (value != last_[i]) continue; // Preserve foreign changes and report pending.
            write(context_, object_ + 0x4C + i * 4, &original_[i], 4);
            if (read(context_, object_ + 0x4C + i * 4, &value, 4) && value == original_[i])
                owned_[i] = false;
        }
        return !pending();
    }

    template<class Read, class Write>
    bool update(const PatchContext& ctx, const Source& source, float target, float limit,
                Read&& read, Write&& write) {
        std::uint64_t object = 0, klass = 0;
        if (!same_source(ctx, source, read) ||
            !read(ctx, source.controller + 0x28, &object, 8) ||
            !skeleton_detail::class_named(ctx, object, "PlayerTranslationParameters", read, &klass)) {
            restore(read, write); return false;
        }
        if (pending() && (!(ctx == context_) || object != object_ || klass != klass_))
            if (!restore(read, write)) return false;
        if (!pending()) {
            context_ = ctx; object_ = object; klass_ = klass;
            if (!read(ctx, object + 0x4C, original_.data(), sizeof(original_))) return false;
            for (float value : original_)
                if (!std::isfinite(value) || value < 0 || value > 1000) return false;
            last_ = original_;
        }
        limit = bounded(limit, 5.f, 40.f, kDefaultLimit);
        // target=0 arms the takeoff cap without accelerating on the ground.
        const float air = target > 0 ? std::min(target, limit) : original_[1];
        const std::array<float, 3> wanted{{target > 0 ? std::max(original_[0], limit * 10.f) : original_[0], air, limit}};
        for (std::size_t i = 0; i < 3; ++i) {
            float current = 0;
            const auto address = object + 0x4C + i * 4;
            if (!read(ctx, address, &current, 4) || current != (owned_[i] ? last_[i] : original_[i])) {
                restore(read, write); return false;
            }
            if (current == wanted[i]) continue;
            last_[i] = wanted[i]; owned_[i] = true;
            const bool ok = write(ctx, address, &last_[i], 4);
            if (!ok || !read(ctx, address, &current, 4) || current != last_[i]) {
                restore(read, write); return false;
            }
        }
        return true;
    }
private:
    PatchContext context_{};
    std::uint64_t object_ = 0, klass_ = 0;
    std::array<float, 3> original_{}, last_{};
    std::array<bool, 3> owned_{};
};

template<class Read, class Write>
bool apply(const PatchContext& ctx, const Source& src, const Sample& before,
           const Impulse& impulse, Read&& read, Write&& write) {
    if (!impulse.apply || !std::isfinite(impulse.x) || !std::isfinite(impulse.z)) return false;
    Sample current{};
    if (!sample(ctx, src, current, read) || !current.jumping || current.velocity.y <= 0 ||
        current.jump_time != before.jump_time ||
        std::memcmp(&current.velocity, &before.velocity, sizeof(Vector3))) return false;
    // Only X/Z; never restore an old full vector into a running physics simulation.
    const auto x_addr = src.motion + kVelocity, z_addr = x_addr + 8;
    const bool x_ok = write(ctx, x_addr, &impulse.x, 4);
    const bool z_ok = x_ok && write(ctx, z_addr, &impulse.z, 4);
    if (x_ok && z_ok) return true;
    // Undo only words still exactly ours. A later physics update owns its values.
    if (same_source(ctx, src, read)) {
        float observed = 0;
        if (read(ctx, x_addr, &observed, 4) && observed == impulse.x)
            write(ctx, x_addr, &before.velocity.x, 4);
        if (read(ctx, z_addr, &observed, 4) && observed == impulse.z)
            write(ctx, z_addr, &before.velocity.z, 4);
    }
    return false;
}
} // namespace so2::nerest::bhop
