#ifndef SO2_SHOT_SYNC_H
#define SO2_SHOT_SYNC_H

#include <stdint.h>
#include <string.h>

/* All access to this state is protected by the caller's target mutex.  The
 * shot generator has no command tick in its ABI, so a recent command can only
 * be associated within a small time/tick window.  A mismatched owner or an
 * expired sample is never used to steer another player's shot. */
#define SO2_SYNC_COMMAND_SLOTS 32u
#define SO2_SYNC_COMMAND_AGE_MS 200u
#define SO2_SYNC_PRE_SHOT_MS 40u
#define SO2_SYNC_POST_SHOT_MS 30u
#define SO2_SYNC_POST_SHOT_QUARANTINE_MS 150u
#define SO2_SYNC_MAX_PRE_SHOT_MOVE_M 0.25f

typedef struct so2_sync_target {
    float target[3];
    float origin[3];
    /* A wall proof belongs to this exact aim point.  The live packet can
     * advance while the serializer's previous command is still in flight. */
    uint64_t proof_epoch;
    uint64_t proof_sequence;
    uint64_t target_actor_key;
    float proof_damage_mult;
    uint64_t updated_ms;
    uint64_t captured_ms;
    uint32_t source_tick;
    uint32_t generation;
    uint32_t command_tick;
    uint8_t local_owner;
    uint8_t target_owner;
    uint8_t valid;
    uint8_t wall;
} so2_sync_target;

typedef struct so2_sync_state {
    so2_sync_target command[SO2_SYNC_COMMAND_SLOTS];
    so2_sync_target newest_command;
    so2_sync_target shot;
    uint32_t confirmed_tick[SO2_SYNC_COMMAND_SLOTS];
    uint64_t confirmed_ms[SO2_SYNC_COMMAND_SLOTS];
    uint32_t newest_tick;
    uint32_t shot_anchor_tick;
    uint64_t newest_tick_ms;
    uint64_t shot_ms;
    uint8_t have_newest_tick;
    uint8_t have_shot_anchor;
    uint8_t shot_anchor_unbound;
} so2_sync_state;

enum so2_sync_source {
    SO2_SYNC_NONE,
    SO2_SYNC_LIVE,
    SO2_SYNC_COMMAND,
    SO2_SYNC_SHOT
};

static inline int so2_sync_fresh(const so2_sync_target *sample,
                                 uint64_t now, uint64_t max_age) {
    return sample && sample->valid && sample->updated_ms &&
        now >= sample->updated_ms && now - sample->updated_ms <=
        SO2_SYNC_COMMAND_AGE_MS && now >= sample->captured_ms &&
        now - sample->captured_ms <= max_age;
}

static inline int so2_sync_shot_tick_allowed(const so2_sync_state *state,
                                             uint32_t tick) {
    if (!state || !state->have_shot_anchor) return 0;
    const int32_t distance = (int32_t)(tick - state->shot_anchor_tick);
    return distance == 0 ||
           (!state->shot_anchor_unbound && distance == 1);
}

static inline int so2_sync_same_target(const so2_sync_target *a,
                                       const so2_sync_target *b) {
    if (!a || !b || !a->valid || !b->valid ||
        a->local_owner != b->local_owner ||
        a->target_owner != b->target_owner ||
        a->wall != b->wall ||
        (a->wall && (!a->target_actor_key ||
                     a->target_actor_key != b->target_actor_key))) return 0;
    const float dx = a->target[0] - b->target[0];
    const float dy = a->target[1] - b->target[1];
    const float dz = a->target[2] - b->target[2];
    return dx * dx + dy * dy + dz * dz <=
        SO2_SYNC_MAX_PRE_SHOT_MOVE_M * SO2_SYNC_MAX_PRE_SHOT_MOVE_M;
}

static inline void so2_sync_clear(so2_sync_state *state) {
    if (state) memset(state, 0, sizeof(*state));
}

static inline void so2_sync_note_tick(so2_sync_state *state,
                                      uint32_t tick, uint64_t now) {
    if (!state || !tick) return;
    if (!state->have_newest_tick || now < state->newest_tick_ms ||
        now - state->newest_tick_ms > SO2_SYNC_COMMAND_AGE_MS ||
        (int32_t)(tick - state->newest_tick) > 0) {
        state->newest_tick = tick;
        state->newest_tick_ms = now;
        state->have_newest_tick = 1;
    }
}

/* A target invalidation can arrive between the local raycast and the network
 * writer.  The already committed shot still owns its attack command for the
 * brief post-shot window, even though there is no longer a live target owner.
 * An expired shot can never supply an owner for a new command. */
static inline uint8_t so2_sync_command_owner(const so2_sync_state *state,
                                              uint8_t live_owner,
                                              uint64_t now) {
    if (live_owner) return live_owner;
    if (!state || !so2_sync_fresh(&state->shot, now,
                                  SO2_SYNC_POST_SHOT_MS) ||
        !state->shot_ms || now < state->shot_ms ||
        now - state->shot_ms > SO2_SYNC_POST_SHOT_MS) return 0;
    return state->shot.local_owner;
}

static inline int so2_sync_choose_command(
    so2_sync_state *state, uint32_t tick, const so2_sync_target *live,
    uint8_t current_local_owner, uint64_t now, so2_sync_target *out,
    enum so2_sync_source *source) {
    if (!state || !tick || !current_local_owner || !out || !source) return 0;
    *source = SO2_SYNC_NONE;
    so2_sync_target *cached = &state->command[tick % SO2_SYNC_COMMAND_SLOTS];
    const int shot_fresh = so2_sync_fresh(&state->shot, now,
                                         SO2_SYNC_POST_SHOT_MS) &&
        now >= state->shot_ms &&
        now - state->shot_ms <= SO2_SYNC_POST_SHOT_MS;
    const int live_fresh = so2_sync_fresh(live, now,
                                         SO2_SYNC_COMMAND_AGE_MS) &&
        live->local_owner == current_local_owner;
    const uint8_t owner = current_local_owner;
    if (cached->command_tick == tick) {
        if (cached->local_owner != owner) {
            so2_sync_note_tick(state, tick, now);
            return 0;
        }
        const unsigned slot = tick % SO2_SYNC_COMMAND_SLOTS;
        if (state->confirmed_tick[slot] == tick &&
            state->confirmed_ms[slot] && now >= state->confirmed_ms[slot] &&
            cached->valid) {
            /* The ray was generated from this already observed attacking
             * command. A retransmission must retain its original angle even
             * after live-target freshness expires or the local player jumps.
             * Exact tick identity is valid until this ring slot is replaced;
             * target freshness only governs selecting a NEW command. */
            *out = *cached;
            *source = SO2_SYNC_COMMAND;
            so2_sync_note_tick(state, tick, now);
            return 1;
        }
        if (!cached->valid || !cached->captured_ms ||
            now < cached->captured_ms ||
            now - cached->captured_ms > SO2_SYNC_COMMAND_AGE_MS) {
            /* An expired exact-tick record is not a new command. Never
             * overwrite its old wire angle with the current LIVE target. */
            so2_sync_note_tick(state, tick, now);
            return 0;
        }
        /* Write and Compress may serialize the same tick on different frames.
         * Once captured, that tick's angles must remain immutable even if a
         * live player moved or the target stream changed in between. New
         * ticks still pass through the shot/live ownership checks below. */
        *out = *cached;
        *source = SO2_SYNC_COMMAND;
        so2_sync_note_tick(state, tick, now);
        return 1;
    }
    if (state->newest_command.valid &&
        state->newest_command.local_owner == owner &&
        (int32_t)(tick - state->newest_command.command_tick) < 0) {
        /* Its slot has already been reused, so we cannot reconstruct this
         * old packet. A current target must not be assigned to a replay. */
        return 0;
    }
    const int first_unbound = shot_fresh &&
        (!live_fresh || so2_sync_same_target(live, &state->shot)) &&
        !state->have_shot_anchor &&
        (!state->have_newest_tick || now < state->newest_tick_ms ||
         now - state->newest_tick_ms > 1000u ||
         (int32_t)(tick - state->newest_tick) > 0);
    /* The ray generator has no command tick.  If the shot followed an older
     * observed attack command, the first later attack tick can be several
     * ticks ahead because the writer batches commands.  Bind that first
     * post-shot tick once; never copy the shot to subsequent distinct ticks. */
    const int first_after_anchor = shot_fresh && !live_fresh &&
        !state->shot.command_tick &&
        !state->shot_anchor_unbound && state->have_shot_anchor &&
        (int32_t)(tick - state->shot_anchor_tick) > 1;
    const int anchored = shot_fresh && so2_sync_shot_tick_allowed(state, tick);
    if (anchored && live_fresh &&
        !so2_sync_same_target(live, &state->shot)) {
        so2_sync_note_tick(state, tick, now);
        return 0;
    }
    if (shot_fresh &&
        (anchored || first_unbound || first_after_anchor) &&
        owner == state->shot.local_owner) {
        *out = state->shot;
        *source = SO2_SYNC_SHOT;
        if (first_unbound || first_after_anchor) {
            state->shot_anchor_tick = tick;
            state->have_shot_anchor = 1;
            state->shot_anchor_unbound = 1;
        }
    } else if (live_fresh) {
        /* Once the short shot-reuse window closes, the same/adjacent tick
         * can still be the packet for that shot. Do not silently substitute
         * a different live target until the ambiguity has passed. A new
         * shot commits its own snapshot and can proceed immediately. */
        if (state->shot.valid &&
            state->shot.local_owner == owner &&
            state->shot_ms && now >= state->shot_ms &&
            now - state->shot_ms <= SO2_SYNC_POST_SHOT_QUARANTINE_MS &&
            so2_sync_shot_tick_allowed(state, tick) &&
            !so2_sync_same_target(live, &state->shot)) {
            so2_sync_note_tick(state, tick, now);
            return 0;
        }
        *out = *live;
        *source = SO2_SYNC_LIVE;
    } else {
        so2_sync_note_tick(state, tick, now);
        return 0;
    }
    out->captured_ms = now;
    out->command_tick = tick;
    *cached = *out;
    state->confirmed_tick[tick % SO2_SYNC_COMMAND_SLOTS] = 0;
    state->confirmed_ms[tick % SO2_SYNC_COMMAND_SLOTS] = 0;
    if (!state->newest_command.valid || !state->have_newest_tick ||
        (int32_t)(tick - state->newest_tick) >= 0 ||
        now - state->newest_tick_ms > SO2_SYNC_COMMAND_AGE_MS)
        state->newest_command = *out;
    so2_sync_note_tick(state, tick, now);
    return 1;
}

static inline int so2_sync_choose_ray(
    const so2_sync_state *state, const so2_sync_target *live, uint64_t now,
    so2_sync_target *out, enum so2_sync_source *source) {
    if (!state || !out || !source ||
        !so2_sync_fresh(live, now, SO2_SYNC_COMMAND_AGE_MS)) return 0;
    const so2_sync_target *command = &state->newest_command;
    if (so2_sync_fresh(command, now, SO2_SYNC_PRE_SHOT_MS)) {
        if (!so2_sync_same_target(command, live)) return 0;
        *out = *command;
        *source = SO2_SYNC_COMMAND;
    } else {
        *out = *live;
        *source = SO2_SYNC_LIVE;
    }
    return 1;
}

static inline void so2_sync_commit_shot(so2_sync_state *state,
                                        const so2_sync_target *target,
                                        uint64_t now) {
    if (!state || !target || !target->valid) return;
    state->shot = *target;
    state->shot.captured_ms = now;
    state->shot_ms = now;
    state->have_shot_anchor = state->have_newest_tick &&
        now >= state->newest_tick_ms &&
        now - state->newest_tick_ms <= SO2_SYNC_COMMAND_AGE_MS;
    state->shot_anchor_tick = target->command_tick ?
        target->command_tick : state->newest_tick;
    if (target->command_tick) state->have_shot_anchor = 1;
    state->shot_anchor_unbound = 0;
    /* A target taken from a known attacking command is the only tick we can
     * bind to this ray without guessing. The hook has no command-tick ABI. */
    if (target->command_tick) {
        const unsigned slot = target->command_tick % SO2_SYNC_COMMAND_SLOTS;
        if (state->command[slot].command_tick == target->command_tick &&
            so2_sync_same_target(&state->command[slot], target)) {
            /* The writer may have already emitted this command. Its origin
             * must stay immutable across Write, the local ray and Compress;
             * changing it after a jump changes the pitch for the same tick. */
            state->shot = state->command[slot];
            state->shot.captured_ms = now;
            state->confirmed_tick[slot] = target->command_tick;
            state->confirmed_ms[slot] = now;
        }
    }
}

#endif
