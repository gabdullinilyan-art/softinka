#pragma once

#include "features/aim/silent_bridge.hpp"

#include <cstdint>
#include <optional>

namespace so2::silent_bridge {

// A fresh player publication already contains the validated local actor and
// active weapon. Its skeleton timestamp is unrelated to shot compensation:
// local models may be absent while the weapon and shot hook remain live.
template <class Player>
std::optional<AssistIdentity> assist_identity_for(
    std::uint8_t requested_flags, const Player* candidate,
    std::uint64_t now_ms, std::uint64_t players_published_ms,
    bool players_in_match, std::uint32_t verified_local_owner,
    std::uint32_t game_pid) {
    if (!requested_flags ||
        (requested_flags & (std::uint8_t)~SO2_SILENT_ASSIST_FLAG_MASK) ||
        !candidate || !players_in_match || !players_published_ms ||
        now_ms < players_published_ms ||
        now_ms - players_published_ms > 250 ||
        !candidate->local || !candidate->alive || !candidate->hp ||
        !candidate->weapon_valid || !candidate->ake_ptr ||
        !candidate->weapon_part || !candidate->weapon_object ||
        !candidate->owner || candidate->owner > SO2_SILENT_MAX_OWNER ||
        candidate->owner != verified_local_owner || !candidate->guest_pid ||
        candidate->guest_pid != game_pid)
        return std::nullopt;
    return AssistIdentity{candidate->ake_ptr, candidate->weapon_part,
                          candidate->weapon_object};
}

inline bool assist_ack_matches(const so2_silent_target& requested,
                               const so2_silent_target& acknowledged,
                               std::uint64_t received_ms,
                               std::uint64_t now_ms) {
    return requested.assist_flags &&
        requested.assist_flags == acknowledged.assist_flags &&
        so2_silent_assist_scope_valid(&requested) &&
        so2_silent_assist_scope_valid(&acknowledged) &&
        requested.reserved[0] == acknowledged.reserved[0] &&
        requested.local_actor_key == acknowledged.local_actor_key &&
        requested.weapon_part_key == acknowledged.weapon_part_key &&
        requested.weapon_object_key == acknowledged.weapon_object_key &&
        received_ms && now_ms >= received_ms && now_ms - received_ms <= 200;
}

} // namespace so2::silent_bridge
