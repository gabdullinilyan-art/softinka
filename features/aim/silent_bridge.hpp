#pragma once

#include <cstdint>
#include "guest/silent/silent_protocol.h"

namespace so2::silent_bridge {

struct WallShotScope {
    std::uint64_t proof_epoch = 0;
    std::uint64_t proof_sequence = 0;
    std::uint64_t target_actor_key = 0;
    float proof_damage_mult = 0.f;
};

// The command-phase fire request is bound to the exact local actor and active
// weapon that produced the host's damage and hitbox proof.
struct FireIdentity {
    std::uint64_t local_actor_key = 0;
    std::uint64_t weapon_part_key = 0;
    std::uint64_t weapon_object_key = 0;
};

// Weapon compensation has its own local scope and can be published without a
// silent target. Passing this identity never requests a synthetic attack.
struct AssistIdentity {
    std::uint64_t local_actor_key = 0;
    std::uint64_t weapon_part_key = 0;
    std::uint64_t weapon_object_key = 0;
};

void start();
void stop();
bool connected();
// The shot compensation protocol exists only on the current v6 socket.
bool assist_channel_connected();
// True when this socket recently echoed the current assist flags and exact
// local actor/weapon identity. This confirms receipt, not shot correction.
bool assist_applied(std::uint8_t requested_flags);
// True only after the guest has applied a recent matching target packet.
bool applied(std::uint32_t local_owner, std::uint32_t target_owner,
             float x, float y, float z, float origin_x, float origin_y,
             float origin_z, const WallShotScope* wall = nullptr);
// Sticky for the current guest socket after any valid ACK advertises paired
// command hooks. Used to select one input backend before arming a shot.
bool command_input_ready();
// A native hook that was ready has stopped advertising READY on this socket.
// Keep the native backend selected and surface the fault until reconnect.
bool command_input_fault();
void publish(bool valid, std::uint32_t tick, float x, float y, float z,
             std::uint32_t target_owner = 0, float screen_distance = 0.f,
             std::uint32_t local_owner = 0, float origin_x = 0.f,
             float origin_y = 0.f, float origin_z = 0.f,
             const WallShotScope* wall = nullptr,
             const FireIdentity* fire = nullptr,
             const AssistIdentity* assist = nullptr,
             std::uint8_t assist_flags = 0);
void diagnose_shot(const float shot[3], const float endpoint[3],
                   std::uint32_t sequence, std::uint64_t guest_ms);

} // namespace so2::silent_bridge
