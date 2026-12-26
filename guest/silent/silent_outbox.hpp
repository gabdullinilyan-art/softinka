#pragma once

#include "silent_protocol.h"

#include <cstddef>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace so2::silent_outbox {

// The first packet cannot be replaced after even one byte reaches TCP. Keep
// its remaining bytes, but collapse all later publications to the newest one.
struct Queue {
    so2_silent_target head{};
    so2_silent_target pending{};
    so2_silent_target last_queued{};
    so2_silent_target required_ack_target{};
    std::size_t head_offset = 0;
    std::uint64_t last_queued_ms = 0;
    // Sequence of the latest target *content* change. An identical heartbeat
    // refreshes the guest's target age without revoking its earlier ACK.
    std::uint32_t required_ack_sequence = 0;
    bool has_head = false;
    bool has_pending = false;
    bool has_last_queued = false;
    bool has_required_ack_target = false;

    void clear() { *this = {}; }

    static bool same_target(const so2_silent_target& a,
                            const so2_silent_target& b) {
        if (a.valid != b.valid) return false;
        if (!a.valid) {
            // An assist-only control frame has no target, but its scope and
            // switches still need prompt updates and periodic refreshes.
            return std::memcmp(a.reserved, b.reserved, sizeof(a.reserved)) == 0 &&
                a.assist_flags == b.assist_flags &&
                a.local_actor_key == b.local_actor_key &&
                a.weapon_part_key == b.weapon_part_key &&
                a.weapon_object_key == b.weapon_object_key;
        }
        return std::memcmp(a.reserved, b.reserved, sizeof(a.reserved)) == 0 &&
            a.assist_flags == b.assist_flags &&
            a.x == b.x && a.y == b.y && a.z == b.z &&
            a.origin_x == b.origin_x && a.origin_y == b.origin_y &&
            a.origin_z == b.origin_z &&
            a.proof_epoch == b.proof_epoch &&
            a.proof_sequence == b.proof_sequence &&
            a.target_actor_key == b.target_actor_key &&
            a.proof_damage_mult == b.proof_damage_mult &&
            a.local_actor_key == b.local_actor_key &&
            a.weapon_part_key == b.weapon_part_key &&
            a.weapon_object_key == b.weapon_object_key;
    }

    // Sending every new point keeps the guest ray current. Small motion does
    // not revoke an ACK that the host still accepts within its 15 cm point
    // and origin tolerance; otherwise a moving player can invalidate every
    // ACK before the render thread gets to use it.
    static bool same_ack_target(const so2_silent_target& a,
                                const so2_silent_target& b) {
        if (a.valid != b.valid) return false;
        if (!a.valid) return true;
        if (std::memcmp(a.reserved, b.reserved, sizeof(a.reserved)) != 0 ||
            a.assist_flags != b.assist_flags ||
            a.proof_epoch != b.proof_epoch ||
            a.proof_sequence != b.proof_sequence ||
            a.target_actor_key != b.target_actor_key ||
            a.proof_damage_mult != b.proof_damage_mult ||
            a.local_actor_key != b.local_actor_key ||
            a.weapon_part_key != b.weapon_part_key ||
            a.weapon_object_key != b.weapon_object_key) return false;
        const auto close = [](float ax, float ay, float az,
                              float bx, float by, float bz) {
            const double x = double(ax) - bx;
            const double y = double(ay) - by;
            const double z = double(az) - bz;
            const double distance_squared = x * x + y * y + z * z;
            const double tolerance = SO2_SILENT_ACK_POINT_TOLERANCE_M;
            return std::isfinite(distance_squared) &&
                distance_squared <= tolerance * tolerance;
        };
        return close(a.x, a.y, a.z, b.x, b.y, b.z) &&
            close(a.origin_x, a.origin_y, a.origin_z,
                  b.origin_x, b.origin_y, b.origin_z);
    }

    bool should_queue(const so2_silent_target& packet, std::uint64_t now_ms,
                      std::uint64_t heartbeat_ms) const {
        if (!has_last_queued || !same_target(last_queued, packet)) return true;
        return (packet.valid || packet.assist_flags != 0) &&
            (now_ms < last_queued_ms || now_ms - last_queued_ms >= heartbeat_ms);
    }

    void enqueue(const so2_silent_target& packet, std::uint64_t now_ms) {
        // Compare against the point that established the current ACK floor,
        // rather than the previous render frame. Otherwise many small moves
        // can accumulate past the 15 cm tolerance without refreshing it.
        const bool target_changed = !has_required_ack_target ||
            !same_ack_target(required_ack_target, packet);
        if (!has_head || head_offset == 0) {
            head = packet;
            head_offset = 0;
            has_head = true;
        } else {
            pending = packet;
            has_pending = true;
        }
        last_queued = packet;
        last_queued_ms = now_ms;
        has_last_queued = true;
        if (!packet.valid) {
            required_ack_sequence = 0;
            required_ack_target = packet;
            has_required_ack_target = true;
        } else if (target_changed) {
            required_ack_sequence = packet.tick;
            required_ack_target = packet;
            has_required_ack_target = true;
        }
    }

    const char* next_bytes() const {
        return has_head ? reinterpret_cast<const char*>(&head) + head_offset : nullptr;
    }

    std::size_t bytes_left() const {
        return has_head ? sizeof(head) - head_offset : 0;
    }

    // Returns true only after a complete framed packet has been sent.
    bool advance(std::size_t sent) {
        if (!has_head || sent == 0 || sent > bytes_left()) return false;
        head_offset += sent;
        if (head_offset != sizeof(head)) return false;
        if (has_pending) {
            head = pending;
            head_offset = 0;
            has_pending = false;
        } else {
            head = {};
            head_offset = 0;
            has_head = false;
        }
        return true;
    }

    bool ack_is_current(std::uint32_t sequence) const {
        return required_ack_sequence != 0 &&
            static_cast<std::int32_t>(sequence - required_ack_sequence) >= 0;
    }
};

} // namespace so2::silent_outbox
