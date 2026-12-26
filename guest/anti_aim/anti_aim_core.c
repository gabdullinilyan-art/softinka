#include "anti_aim_core.h"

#include <math.h>
#include <string.h>

static int settings_equal(const so2_anti_aim_settings *a,
                          const so2_anti_aim_settings *b) {
    return a->enabled == b->enabled &&
           a->pitch_mode == b->pitch_mode && a->yaw_mode == b->yaw_mode &&
           a->interval_ms == b->interval_ms &&
           a->pitch_a == b->pitch_a && a->pitch_b == b->pitch_b &&
           a->yaw_a == b->yaw_a && a->yaw_b == b->yaw_b &&
           a->spin_dps == b->spin_dps;
}

int so2_anti_aim_settings_valid(const so2_anti_aim_settings *settings) {
    if (!settings || settings->magic != SO2_ANTI_AIM_MAGIC ||
        settings->enabled > 1 || settings->pitch_mode > 2 ||
        settings->yaw_mode > 3 || settings->reserved != 0 ||
        settings->interval_ms < 50 || settings->interval_ms > 1000 ||
        !isfinite(settings->pitch_a) || !isfinite(settings->pitch_b) ||
        !isfinite(settings->yaw_a) || !isfinite(settings->yaw_b) ||
        !isfinite(settings->spin_dps)) return 0;
    return fabsf(settings->pitch_a) <= 89.f &&
           fabsf(settings->pitch_b) <= 89.f &&
           fabsf(settings->yaw_a) <= 180.f &&
           fabsf(settings->yaw_b) <= 180.f &&
           fabsf(settings->spin_dps) <= 1440.f;
}

void so2_anti_aim_reset(so2_anti_aim_phase *phase) {
    if (phase) memset(phase, 0, sizeof(*phase));
}

static float normalized_yaw(double value) {
    double wrapped = fmod(value, 360.0);
    if (wrapped < 0.0) wrapped += 360.0;
    if (wrapped >= 360.0) wrapped -= 360.0;
    return (float)wrapped;
}

static int reject(uint32_t *reason, uint32_t value) {
    if (reason) *reason = value;
    return 0;
}

int so2_anti_aim_prepare_shadow_ex(
    so2_anti_aim_phase *phase,
    const so2_anti_aim_settings *settings,
    uint64_t settings_age_ms,
    uint64_t now_ms,
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *wire_pitch,
    float *wire_yaw,
    uint32_t *gate_reason) {
    if (!phase || !source || !shadow || !wire_pitch || !wire_yaw)
        return reject(gate_reason, SO2_AA_GATE_INVALID_ARGUMENT);
    if (!so2_anti_aim_settings_valid(settings))
        return reject(gate_reason, SO2_AA_GATE_INVALID_SETTINGS);
    if (!settings->enabled)
        return reject(gate_reason, SO2_AA_GATE_DISABLED);
    if (settings_age_ms > SO2_ANTI_AIM_MAX_AGE_MS)
        return reject(gate_reason, SO2_AA_GATE_STALE_SETTINGS);
    if (!now_ms)
        return reject(gate_reason, SO2_AA_GATE_NO_CLOCK);
    if (source[0x1C] != 1)
        return reject(gate_reason, SO2_AA_GATE_INVALID_COMMAND);
    if (source[0x32] != 0)
        return reject(gate_reason, SO2_AA_GATE_ATTACK);
    if (!settings->pitch_mode && !settings->yaw_mode)
        return reject(gate_reason, SO2_AA_GATE_NO_MODE);
    uint32_t tick;
    float pitch, yaw;
    float movement[2];
    memcpy(&tick, source + 0x10, sizeof(tick));
    memcpy(&pitch, source + 0x20, sizeof(pitch));
    memcpy(&yaw, source + 0x24, sizeof(yaw));
    memcpy(movement, source + 0x28, sizeof(movement));
    if (!tick)
        return reject(gate_reason, SO2_AA_GATE_INVALID_COMMAND);
    if (!isfinite(pitch) || !isfinite(yaw) ||
        fabsf(pitch) > 360.f || fabsf(yaw) > 720.f)
        return reject(gate_reason, SO2_AA_GATE_INVALID_ANGLES);

    /* owv.dvro at +0x28 is the movement Vector2. owv.jtka at RVA 0x944B550
     * consumes these floats for translation. Sending a fake yaw/pitch together
     * with live movement made the server's movement basis disagree with local
     * prediction, causing rollback/teleport. Until command-side movement
     * compensation is independently verified, never fake moving commands. */
    if (!isfinite(movement[0]) || !isfinite(movement[1])) {
        phase->last_movement_ms = now_ms;
        phase->movement_seen = 1;
        phase->cached = 0;
        return reject(gate_reason, SO2_AA_GATE_INVALID_COMMAND);
    }
    if (!phase->movement_seen || fabsf(movement[0]) > 0.001f ||
        fabsf(movement[1]) > 0.001f) {
        phase->last_movement_ms = now_ms;
        phase->movement_seen = 1;
        phase->cached = 0;
        return reject(gate_reason,
            fabsf(movement[0]) > 0.001f || fabsf(movement[1]) > 0.001f ?
                SO2_AA_GATE_MOVEMENT : SO2_AA_GATE_STATIONARY_WAIT);
    }
    if (now_ms < phase->last_movement_ms ||
        now_ms - phase->last_movement_ms < SO2_ANTI_AIM_STATIONARY_MS) {
        phase->cached = 0;
        return reject(gate_reason, SO2_AA_GATE_STATIONARY_WAIT);
    }

    if (!phase->started || !settings_equal(settings, &phase->settings) ||
        now_ms < phase->previous_ms || now_ms - phase->previous_ms > 250u) {
        phase->settings = *settings;
        phase->epoch_ms = now_ms;
        phase->cached = 0;
        phase->started = 1;
    }
    phase->previous_ms = now_ms;
    if (phase->cached && phase->cached_tick == tick) {
        pitch = phase->cached_pitch;
        yaw = phase->cached_yaw;
    } else {
        const uint64_t elapsed_ms = now_ms - phase->epoch_ms;
        const int second = ((elapsed_ms / settings->interval_ms) & 1u) != 0;
        if (settings->pitch_mode == 1)
            pitch = settings->pitch_a;
        else if (settings->pitch_mode == 2)
            pitch = second ? settings->pitch_b : settings->pitch_a;
        double offset = 0.0;
        if (settings->yaw_mode == 1)
            offset = settings->yaw_a;
        else if (settings->yaw_mode == 2)
            offset = second ? settings->yaw_b : settings->yaw_a;
        else if (settings->yaw_mode == 3)
            offset = settings->yaw_a +
                     (double)settings->spin_dps * ((double)elapsed_ms / 1000.0);
        if (settings->yaw_mode)
            yaw = normalized_yaw((double)yaw + offset);
        phase->cached_tick = tick;
        phase->cached_pitch = pitch;
        phase->cached_yaw = yaw;
        phase->cached = 1;
    }
    memcpy(shadow, source, SO2_COMMAND_SHADOW_BYTES);
    memcpy(shadow + 0x20, &pitch, sizeof(pitch));
    memcpy(shadow + 0x24, &yaw, sizeof(yaw));
    *wire_pitch = pitch;
    *wire_yaw = yaw;
    if (gate_reason) *gate_reason = SO2_AA_GATE_READY;
    return 1;
}

int so2_anti_aim_prepare_shadow(
    so2_anti_aim_phase *phase,
    const so2_anti_aim_settings *settings,
    uint64_t settings_age_ms,
    uint64_t now_ms,
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *wire_pitch,
    float *wire_yaw) {
    return so2_anti_aim_prepare_shadow_ex(phase, settings, settings_age_ms,
        now_ms, source, shadow, wire_pitch, wire_yaw, NULL);
}
