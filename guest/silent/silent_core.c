#include "silent_core.h"
#include "silent_protocol.h"

#include <math.h>
#include <string.h>

static double so2_signed_degrees(double degrees) {
    degrees = remainder(degrees, 360.0);
    return degrees == -180.0 ? 180.0 : degrees;
}

static double so2_unsigned_degrees(double degrees) {
    degrees = fmod(degrees, 360.0);
    return degrees < 0.0 ? degrees + 360.0 : degrees;
}

int so2_world_to_view_local(float pitch, float yaw,
                            const float world[3], float local[3]) {
    if (!world || !local || !isfinite(pitch) || !isfinite(yaw)) return 0;
    const double p = so2_signed_degrees(pitch) *
                     0.017453292519943295769;
    const double y = so2_unsigned_degrees(yaw) *
                     0.017453292519943295769;
    if (fabs(p) > 1.5533605102583275) return 0; /* 89 degrees */
    double norm = 0.0;
    for (unsigned i = 0; i < 3; ++i) {
        if (!isfinite(world[i])) return 0;
        norm += (double)world[i] * world[i];
    }
    if (fabs(norm - 1.0) > 0.01) return 0;
    const double cp = cos(p), sp = sin(p);
    const double cy = cos(y), sy = sin(y);
    const double values[3] = {
        cy * world[0] - sy * world[2],
        sp * sy * world[0] + cp * world[1] + sp * cy * world[2],
        cp * sy * world[0] - sp * world[1] + cp * cy * world[2]
    };
    for (unsigned i = 0; i < 3; ++i) local[i] = (float)values[i];
    return 1;
}

int so2_inverse_shot_angles(float original_pitch, float original_yaw,
                            const float actual_local[3],
                            const float desired_local[3],
                            float *wire_pitch, float *wire_yaw) {
    if (!actual_local || !desired_local || !wire_pitch || !wire_yaw ||
        !isfinite(original_pitch) || !isfinite(original_yaw)) return 0;
    const double radians = 0.017453292519943295769;
    const double degrees = 57.295779513082320876;
    const double original_p = so2_signed_degrees(original_pitch);
    const double original_y = so2_unsigned_degrees(original_yaw);
    if (fabs(original_p) > 89.001) return 0;
    double actual_norm = 0.0, desired_norm = 0.0;
    for (unsigned i = 0; i < 3; ++i) {
        if (!isfinite(actual_local[i]) || !isfinite(desired_local[i]))
            return 0;
        actual_norm += (double)actual_local[i] * actual_local[i];
        desired_norm += (double)desired_local[i] * desired_local[i];
    }
    if (fabs(actual_norm - 1.0) > 0.01 ||
        fabs(desired_norm - 1.0) > 0.01) return 0;

    /* Match the basis used by so2_redirect_rays: X = right, Y = up,
     * Z = forward, with positive command pitch rotating forward downward. */
    const double p = original_p * radians;
    const double y = original_y * radians;
    const double dy = desired_local[1], dz = desired_local[2];
    const double desired_h = sin(p) * dy + cos(p) * dz;
    const double world[3] = {
        cos(y) * desired_local[0] + sin(y) * desired_h,
        cos(p) * dy - sin(p) * dz,
        -sin(y) * desired_local[0] + cos(y) * desired_h
    };

    const double ay = actual_local[1], az = actual_local[2];
    const double r = hypot(ay, az);
    if (r < 0.01 || fabs(world[1]) > r + 0.00001) return 0;
    const double alpha = atan2(ay, az);
    const double beta = asin(fmax(-1.0, fmin(1.0, world[1] / r)));
    const double candidates[2] = {
        (alpha - beta) * degrees,
        (alpha - (3.14159265358979323846 - beta)) * degrees
    };
    double best_p = 0.0, best_y = 0.0, best_distance = INFINITY;
    for (unsigned i = 0; i < 2; ++i) {
        const double candidate_p = so2_signed_degrees(candidates[i]);
        if (fabs(candidate_p) > 89.0) continue;
        const double cp = cos(candidate_p * radians);
        const double sp = sin(candidate_p * radians);
        const double h = sp * ay + cp * az;
        const double candidate_y = so2_unsigned_degrees(
            atan2(world[0], world[2]) * degrees -
            atan2(actual_local[0], h) * degrees);
        const double cy = cos(candidate_y * radians);
        const double sy = sin(candidate_y * radians);
        const double reconstructed[3] = {
            cy * actual_local[0] + sy * h,
            cp * ay - sp * az,
            -sy * actual_local[0] + cy * h
        };
        double error_sq = 0.0;
        for (unsigned axis = 0; axis < 3; ++axis) {
            const double error = reconstructed[axis] - world[axis];
            error_sq += error * error;
        }
        if (error_sq > 0.00000001) continue;
        const double distance = fabs(so2_signed_degrees(
            candidate_p - original_p)) + fabs(so2_signed_degrees(
            candidate_y - original_y));
        if (distance < best_distance) {
            best_distance = distance;
            best_p = candidate_p;
            best_y = candidate_y;
        }
    }
    if (!isfinite(best_distance)) return 0;
    /* Unity's live command commonly stores a small negative pitch as an
     * unsigned Euler value near 360. Keep that representation on the wire:
     * the serializer reads these raw floats before its codec sees them. */
    double represented_pitch = best_p;
    if (original_pitch >= 180.0f && best_p < 0.0)
        represented_pitch += 360.0;
    *wire_pitch = (float)represented_pitch;
    if (*wire_pitch >= 360.0f) *wire_pitch = 0.0f;
    *wire_yaw = (float)best_y;
    /* A double just below 360 can round up to 360.0f. The command
     * shadow accepts the canonical half-open yaw range only. */
    if (*wire_yaw >= 360.0f) *wire_yaw = 0.0f;
    return 1;
}

int so2_correct_single_ray(so2_ray *ray, const float basis[3][3],
                           float recoil_x_degrees, float recoil_y_degrees,
                           uint8_t assist_flags, float before_local[3],
                           float after_local[3]) {
    if (!ray || !basis || !(assist_flags & SO2_SILENT_ASSIST_FLAG_MASK) ||
        (assist_flags & (uint8_t)~SO2_SILENT_ASSIST_FLAG_MASK) ||
        !isfinite(recoil_x_degrees) || !isfinite(recoil_y_degrees) ||
        fabsf(recoil_x_degrees) > 89.f ||
        fabsf(recoil_y_degrees) > 89.f) return 0;
    double local[3] = {0.0, 0.0, 0.0};
    double direction_norm = 0.0;
    for (unsigned axis = 0; axis < 3; ++axis) {
        if (!isfinite(ray->origin[axis]) ||
            !isfinite(ray->direction[axis])) return 0;
        direction_norm += (double)ray->direction[axis] *
                          ray->direction[axis];
    }
    if (fabs(direction_norm - 1.0) > 0.01) return 0;
    for (unsigned row = 0; row < 3; ++row) {
        double norm = 0.0;
        for (unsigned axis = 0; axis < 3; ++axis) {
            if (!isfinite(basis[row][axis])) return 0;
            norm += (double)basis[row][axis] * basis[row][axis];
            local[row] += (double)ray->direction[axis] * basis[row][axis];
        }
        if (fabs(norm - 1.0) > 0.01) return 0;
        for (unsigned other = 0; other < row; ++other) {
            double dot = 0.0;
            for (unsigned axis = 0; axis < 3; ++axis)
                dot += (double)basis[row][axis] * basis[other][axis];
            if (fabs(dot) > 0.01) return 0;
        }
    }
    const double handedness =
        ((double)basis[0][1] * basis[1][2] -
         (double)basis[0][2] * basis[1][1]) * basis[2][0] +
        ((double)basis[0][2] * basis[1][0] -
         (double)basis[0][0] * basis[1][2]) * basis[2][1] +
        ((double)basis[0][0] * basis[1][1] -
         (double)basis[0][1] * basis[1][0]) * basis[2][2];
    if (handedness < 0.99 || fabs(local[0]) > 1.001) return 0;
    const double degrees = 57.295779513082320876;
    const double radians = 0.017453292519943295769;
    double theta = 0.0, phi = 0.0;
    if (assist_flags == SO2_SILENT_NOSPREAD_FLAG) {
        theta = recoil_y_degrees;
        phi = recoil_x_degrees;
    } else if (assist_flags == SO2_SILENT_RECOIL_CONTROL_FLAG) {
        /* The original odbo ray is AngleAxis(Right,-phi) applied after
         * AngleAxis(Up,theta). Its right component is sin(theta). */
        if (fabs(local[0]) > 0.9961947) return 0; /* |theta| > 85 deg */
        const double actual_theta = asin(fmax(-1.0, fmin(1.0, local[0]))) *
                                    degrees;
        const double actual_phi = atan2(local[1], local[2]) * degrees;
        theta = actual_theta - recoil_y_degrees;
        phi = actual_phi - recoil_x_degrees;
    } else if (assist_flags == SO2_SILENT_ASSIST_FLAG_MASK) {
        theta = 0.0;
        phi = 0.0;
    } else return 0;
    if (!isfinite(theta) || !isfinite(phi) ||
        fabs(theta) > 89.0 || fabs(phi) > 89.0) return 0;
    const double t = theta * radians, p = phi * radians;
    const double desired_local[3] = {
        sin(t), cos(t) * sin(p), cos(t) * cos(p)
    };
    double mapped[3];
    double mapped_norm = 0.0;
    for (unsigned axis = 0; axis < 3; ++axis) {
        const double world = desired_local[0] * basis[0][axis] +
                             desired_local[1] * basis[1][axis] +
                             desired_local[2] * basis[2][axis];
        if (!isfinite(world)) return 0;
        mapped[axis] = world;
        mapped_norm += world * world;
    }
    if (fabs(mapped_norm - 1.0) > 0.03 || mapped_norm < 0.98) return 0;
    float next[3];
    const double inverse_length = 1.0 / sqrt(mapped_norm);
    for (unsigned axis = 0; axis < 3; ++axis)
        next[axis] = (float)(mapped[axis] * inverse_length);
    if (before_local)
        for (unsigned axis = 0; axis < 3; ++axis)
            before_local[axis] = (float)local[axis];
    if (after_local)
        for (unsigned axis = 0; axis < 3; ++axis)
            after_local[axis] = (float)desired_local[axis];
    memcpy(ray->direction, next, sizeof(next));
    return 1;
}

int so2_rewrite_rays(void *span_ptr, const float target[3], uint64_t now_ms,
                     uint64_t updated_ms, int valid) {
    if (!span_ptr || !target || !valid || !updated_ms || now_ms < updated_ms ||
        now_ms - updated_ms > 200u) {
        return 0;
    }

    void *data = NULL;
    uint32_t length = 0;
    memcpy(&data, span_ptr, sizeof(data));
    memcpy(&length, (const unsigned char *)span_ptr + 8, sizeof(length));
    if (!data || !length || length > 64) return 0;

    if (!isfinite(target[0]) || !isfinite(target[1]) || !isfinite(target[2]))
        return 0;

    int rewritten = 0;
    for (uint32_t i = 0; i < length; ++i) {
        so2_ray *ray = (so2_ray *)((unsigned char *)data + (size_t)i * 24u);
        float dx = target[0] - ray->origin[0];
        float dy = target[1] - ray->origin[1];
        float dz = target[2] - ray->origin[2];
        const float distance = sqrtf(dx * dx + dy * dy + dz * dz);
        if (!isfinite(distance) || distance < 0.001f) continue;
        ray->direction[0] = dx / distance;
        ray->direction[1] = dy / distance;
        ray->direction[2] = dz / distance;
        ++rewritten;
    }
    return rewritten;
}

int so2_command_target_angles(const float origin[3], const float target[3],
                              float *pitch, float *yaw) {
    if (!origin || !target || !pitch || !yaw) return 0;
    for (unsigned axis = 0; axis < 3; ++axis)
        if (!isfinite(origin[axis]) || !isfinite(target[axis])) return 0;

    const double dx = (double)target[0] - origin[0];
    const double dy = (double)target[1] - origin[1];
    const double dz = (double)target[2] - origin[2];
    const double horizontal = hypot(dx, dz);
    if (!isfinite(horizontal) || horizontal < 0.01) return 0;

    const double degrees = 57.295779513082320876;
    double next_pitch = -atan2(dy, horizontal) * degrees;
    double next_yaw = atan2(dx, dz) * degrees;
    if (next_yaw < 0.0) next_yaw += 360.0;
    if (next_yaw >= 360.0) next_yaw -= 360.0;
    if (!isfinite(next_pitch) || !isfinite(next_yaw) ||
        fabs(next_pitch) > 89.0001) return 0;
    /* Float world coordinates can reconstruct a nominal 89-degree endpoint
     * a few ulps outside it. Keep the legal wire range without rejecting it. */
    if (next_pitch > 89.0) next_pitch = 89.0;
    if (next_pitch < -89.0) next_pitch = -89.0;
    *pitch = (float)next_pitch;
    *yaw = (float)next_yaw;
    return 1;
}

int so2_redirect_rays(void *span_ptr, const float command_origin[3],
                       const float target[3], const float original_basis[3][3],
                       uint64_t now_ms, uint64_t updated_ms, int valid) {
    if (!span_ptr || !original_basis || !valid || !updated_ms ||
        now_ms < updated_ms || now_ms - updated_ms > 200u) return 0;
    float pitch, yaw;
    if (!so2_command_target_angles(command_origin, target, &pitch, &yaw))
        return 0;
    /* The native getters supply an orthonormal Transform basis. Reject a
     * corrupt/unknown basis rather than silently erasing generated spread. */
    for (unsigned row = 0; row < 3; ++row) {
        double norm = 0.0;
        for (unsigned axis = 0; axis < 3; ++axis) {
            if (!isfinite(original_basis[row][axis])) return 0;
            norm += (double)original_basis[row][axis] *
                    original_basis[row][axis];
        }
        if (fabs(norm - 1.0) > 0.01) return 0;
        for (unsigned other = 0; other < row; ++other) {
            double dot = 0.0;
            for (unsigned axis = 0; axis < 3; ++axis)
                dot += (double)original_basis[row][axis] *
                       original_basis[other][axis];
            if (fabs(dot) > 0.01) return 0;
        }
    }
    const double handedness =
        ((double)original_basis[0][1] * original_basis[1][2] -
         (double)original_basis[0][2] * original_basis[1][1]) *
            original_basis[2][0] +
        ((double)original_basis[0][2] * original_basis[1][0] -
         (double)original_basis[0][0] * original_basis[1][2]) *
            original_basis[2][1] +
        ((double)original_basis[0][0] * original_basis[1][1] -
         (double)original_basis[0][1] * original_basis[1][0]) *
            original_basis[2][2];
    if (handedness < 0.99) return 0;
    so2_ray_span span;
    memcpy(&span, span_ptr, sizeof(span));
    if (!span.data || !span.length || span.length > 64u) return 0;
    const double radians = 0.017453292519943295769;
    const double cp = cos((double)pitch * radians);
    const double sp = sin((double)pitch * radians);
    const double cy = cos((double)yaw * radians);
    const double sy = sin((double)yaw * radians);
    const double desired[3][3] = {
        {cy, 0.0, -sy},
        {sp * sy, cp, sp * cy},
        {cp * sy, -sp, cp * cy}
    };
    so2_ray *rays = (so2_ray *)span.data;
    /* Validate the complete buffer before changing any ray. */
    for (uint32_t i = 0; i < span.length; ++i) {
        double norm = 0.0;
        for (unsigned axis = 0; axis < 3; ++axis) {
            if (!isfinite(rays[i].origin[axis]) ||
                !isfinite(rays[i].direction[axis])) return 0;
            norm += (double)rays[i].direction[axis] *
                    rays[i].direction[axis];
        }
        if (fabs(norm - 1.0) > 0.01) return 0;
    }
    for (uint32_t i = 0; i < span.length; ++i) {
        double local[3] = {0.0, 0.0, 0.0};
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned axis = 0; axis < 3; ++axis)
                local[row] += (double)rays[i].direction[axis] *
                              original_basis[row][axis];
        for (unsigned axis = 0; axis < 3; ++axis)
            rays[i].direction[axis] = (float)(
                local[0] * desired[0][axis] +
                local[1] * desired[1][axis] +
                local[2] * desired[2][axis]);
    }
    return (int)span.length;
}

int so2_prepare_command_shadow(
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    const float origin[3], const float target[3],
    float *pitch, float *yaw) {
    if (!shadow || !source || !origin || !target || !pitch || !yaw ||
        source[0x1C] != 1 || source[0x32] != 1) return 0;
    float original_pitch, original_yaw;
    memcpy(&original_pitch, source + 0x20, sizeof(original_pitch));
    memcpy(&original_yaw, source + 0x24, sizeof(original_yaw));
    if (!isfinite(original_pitch) || !isfinite(original_yaw) ||
        fabsf(original_pitch) > 360.0f ||
        fabsf(original_yaw) > 720.0f) return 0;

    float next_pitch, next_yaw;
    if (!so2_command_target_angles(origin, target, &next_pitch, &next_yaw))
        return 0;
    if (!so2_prepare_command_shadow_angles(shadow, source,
                                           next_pitch, next_yaw)) return 0;
    *pitch = next_pitch;
    *yaw = next_yaw;
    return 1;
}

int so2_prepare_command_shadow_angles(
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    float pitch, float yaw) {
    if (!source || source[0x32] != 1) return 0;
    return so2_prepare_command_shot_shadow_angles(shadow, source, pitch, yaw);
}

int so2_prepare_command_shot_shadow_angles(
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    float pitch, float yaw) {
    if (!shadow || !source || source[0x1C] != 1 ||
        source[0x32] > 1 || !isfinite(pitch) || !isfinite(yaw) ||
        pitch < -89.001f || pitch >= 360.f ||
        fabs(so2_signed_degrees(pitch)) > 89.001 ||
        yaw < 0.f || yaw >= 360.f)
        return 0;
    memcpy(shadow, source, SO2_COMMAND_SHADOW_BYTES);
    memcpy(shadow + 0x20, &pitch, sizeof(pitch));
    memcpy(shadow + 0x24, &yaw, sizeof(yaw));
    shadow[0x32] = 1;
    return 1;
}

int so2_prepare_command_baseline_angles(
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    float pitch, float yaw) {
    if (!shadow || !source || source[0x1C] != 1 ||
        source[0x32] > 1 || !isfinite(pitch) || !isfinite(yaw))
        return 0;
    memcpy(shadow, source, SO2_COMMAND_SHADOW_BYTES);
    memcpy(shadow + 0x20, &pitch, sizeof(pitch));
    memcpy(shadow + 0x24, &yaw, sizeof(yaw));
    return 1;
}

int so2_wire_store_shot(so2_wire_sync *sync, uint32_t tick, uint64_t now_ms,
                        float source_pitch, float source_yaw,
                        const float actual_local[3],
                        const float desired_local[3],
                        float *wire_pitch, float *wire_yaw) {
    if (!sync || !tick || !now_ms || !wire_pitch || !wire_yaw) return 0;
    so2_wire_slot *slot = &sync->slots[tick % SO2_WIRE_SLOT_COUNT];
    if (slot->tick != tick) {
        if (slot->tick && tick - slot->tick > UINT32_MAX / 2u) return 0;
        memset(slot, 0, sizeof(*slot));
        slot->tick = tick;
    }
    if (slot->state != 0) {
        if (slot->state == 1) slot->state = 3;
        return 0;
    }
    float next_pitch, next_yaw;
    if (!so2_inverse_shot_angles(source_pitch, source_yaw,
                                 actual_local, desired_local,
                                 &next_pitch, &next_yaw)) return 0;
    slot->shot_ms = now_ms;
    slot->source_pitch = source_pitch;
    slot->source_yaw = source_yaw;
    slot->wire_pitch = next_pitch;
    slot->wire_yaw = next_yaw;
    slot->state = 2;
    *wire_pitch = next_pitch;
    *wire_yaw = next_yaw;
    return 1;
}

int so2_wire_forward_angles(so2_wire_sync *sync, uint32_t tick,
                            uint64_t now_ms, float source_pitch,
                            float source_yaw, float *wire_pitch,
                            float *wire_yaw) {
    if (!sync || !tick || !now_ms || !wire_pitch || !wire_yaw) return 0;
    so2_wire_slot *slot = &sync->slots[tick % SO2_WIRE_SLOT_COUNT];
    if (slot->tick != tick) {
        if (slot->tick && tick - slot->tick > UINT32_MAX / 2u) return 0;
        memset(slot, 0, sizeof(*slot));
        slot->tick = tick;
    }
    if (slot->state == 0) {
        slot->state = 1;
        return 0;
    }
    if (slot->state != 2) return 0;
    if (now_ms < slot->shot_ms || now_ms - slot->shot_ms > 5000u ||
        !isfinite(source_pitch) || !isfinite(source_yaw) ||
        fabs(so2_signed_degrees((double)source_pitch -
                                slot->source_pitch)) > 0.05 ||
        fabs(so2_signed_degrees((double)source_yaw -
                                slot->source_yaw)) > 0.05) {
        slot->state = 3;
        return 0;
    }
    *wire_pitch = slot->wire_pitch;
    *wire_yaw = slot->wire_yaw;
    return 1;
}

int so2_view_history_get(const so2_view_history *history, uint32_t tick,
                         float source_pitch, float source_yaw,
                         float *forwarded_pitch, float *forwarded_yaw) {
    if (!history || !tick || !forwarded_pitch || !forwarded_yaw ||
        !isfinite(source_pitch) || !isfinite(source_yaw)) return 0;
    const so2_view_slot *slot = &history->slots[
        tick % SO2_WIRE_SLOT_COUNT];
    /* A command with the same tick may be read again after its view changes.
     * Reuse the first outgoing view so delta compression stays consistent. */
    if (!slot->valid || slot->tick != tick)
        return 0;
    *forwarded_pitch = slot->forwarded_pitch;
    *forwarded_yaw = slot->forwarded_yaw;
    return 1;
}

static int so2_view_history_note_internal(so2_view_history *history,
                                           uint32_t tick, float source_pitch,
                                           float source_yaw,
                                           uint8_t attack_known,
                                           uint8_t source_attack,
                                           float forwarded_pitch,
                                           float forwarded_yaw,
                                           uint8_t forwarded_attack) {
    if (!history || !tick || !isfinite(source_pitch) ||
        !isfinite(source_yaw) || !isfinite(forwarded_pitch) ||
        !isfinite(forwarded_yaw) ||
        (attack_known && (source_attack > 1 || forwarded_attack > 1)))
        return 0;
    so2_view_slot *slot = &history->slots[tick % SO2_WIRE_SLOT_COUNT];
    if (slot->valid && slot->tick == tick) return 0;
    if (slot->valid && tick - slot->tick > UINT32_MAX / 2u) return 0;
    memset(slot, 0, sizeof(*slot));
    slot->tick = tick;
    slot->source_pitch = source_pitch;
    slot->source_yaw = source_yaw;
    slot->forwarded_pitch = forwarded_pitch;
    slot->forwarded_yaw = forwarded_yaw;
    slot->attack_known = attack_known;
    slot->source_attack = source_attack;
    slot->forwarded_attack = forwarded_attack;
    slot->valid = 1;
    return 1;
}

int so2_view_history_note(so2_view_history *history, uint32_t tick,
                          float source_pitch, float source_yaw,
                          float forwarded_pitch, float forwarded_yaw) {
    return so2_view_history_note_internal(history, tick,
                                           source_pitch, source_yaw, 0,
                                           0, forwarded_pitch,
                                           forwarded_yaw, 0);
}

int so2_view_history_get_command(const so2_view_history *history,
                                 uint32_t tick, float source_pitch,
                                 float source_yaw, float *forwarded_pitch,
                                 float *forwarded_yaw,
                                 uint8_t *forwarded_attack) {
    if (!history || !tick || !forwarded_attack) return 0;
    const so2_view_slot *slot = &history->slots[
        tick % SO2_WIRE_SLOT_COUNT];
    if (!slot->valid || slot->tick != tick || !slot->attack_known ||
        !so2_view_history_get(history, tick, source_pitch, source_yaw,
                              forwarded_pitch, forwarded_yaw)) return 0;
    *forwarded_attack = slot->forwarded_attack;
    return 1;
}

int so2_view_history_note_command(so2_view_history *history, uint32_t tick,
                                  float source_pitch, float source_yaw,
                                  uint8_t source_attack,
                                  float forwarded_pitch,
                                  float forwarded_yaw,
                                  uint8_t forwarded_attack) {
    return so2_view_history_note_internal(history, tick,
                                           source_pitch, source_yaw, 1,
                                           source_attack,
                                           forwarded_pitch,
                                           forwarded_yaw,
                                           forwarded_attack);
}
