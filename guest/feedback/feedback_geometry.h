#ifndef SO2_FEEDBACK_GEOMETRY_H
#define SO2_FEEDBACK_GEOMETRY_H

#include <math.h>

#define SO2_FEEDBACK_MARKER_START_RISE 0.08f

static inline float so2_feedback_clamp01(float value) {
    return value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
}

static inline float so2_feedback_smoothstep(float value) {
    const float t = so2_feedback_clamp01(value);
    return t * t * (3.0f - 2.0f * t);
}

/* A compact streak travels along the reported ray.  The last part contracts
 * at the endpoint instead of leaving an 80-m bright bar across the scene. */
static inline void so2_feedback_tracer_window(float length, float progress,
                                              float *middle, float *span,
                                              float *width) {
    const float t = so2_feedback_clamp01(progress);
    const float streak = fminf(length * 0.30f, 4.5f);
    float head, tail;
    if (t < 0.75f) {
        head = length * (t / 0.75f);
        tail = fmaxf(0.0f, head - streak);
    } else {
        head = length;
        tail = fmaxf(0.0f, length - streak) +
            fminf(length, streak) * so2_feedback_smoothstep((t - 0.75f) / 0.25f);
    }
    *middle = 0.5f * (head + tail);
    *span = fmaxf(0.006f, head - tail);
    *width = 0.70f + 0.30f * sinf(3.14159265358979323846f * t);
}

/* Camera-facing numerals pop into place, rise and then shrink away.  Geometry
 * uses the same per-frame curve regardless of the host frame rate. */
static inline void so2_feedback_marker_motion(float progress,
                                              float *rise, float *scale) {
    const float t = so2_feedback_clamp01(progress);
    *rise = SO2_FEEDBACK_MARKER_START_RISE +
        0.44f * so2_feedback_smoothstep(t);
    if (t < 0.16f)
        *scale = 0.65f + 0.48f * so2_feedback_smoothstep(t / 0.16f);
    else if (t < 0.31f)
        *scale = 1.13f - 0.13f * so2_feedback_smoothstep((t - 0.16f) / 0.15f);
    else if (t < 0.78f)
        *scale = 1.0f;
    else
        *scale = 1.0f - 0.96f * so2_feedback_smoothstep((t - 0.78f) / 0.22f);
}

/* Orient the cube's +Z axis along a real shot segment.  The guest reports
 * nominally 80 m rays; 100 m allows float rounding without accepting a
 * map-spanning corrupt packet. */
static inline int so2_feedback_segment(const float a[3], const float b[3],
                                       float mid[3], float rotation[4],
                                       float *length) {
    float direction[3], squared = 0.0f;
    for (int axis = 0; axis < 3; ++axis) {
        direction[axis] = b[axis] - a[axis];
        mid[axis] = 0.5f * (a[axis] + b[axis]);
        squared += direction[axis] * direction[axis];
    }
    if (!(squared >= 0.0025f && squared <= 10000.0f)) return 0;
    *length = sqrtf(squared);
    for (int axis = 0; axis < 3; ++axis) direction[axis] /= *length;
    if (direction[2] < -0.9999f) {
        rotation[0] = 0.0f; rotation[1] = 1.0f;
        rotation[2] = 0.0f; rotation[3] = 0.0f;
    } else {
        float normalizer = sqrtf(2.0f * (1.0f + direction[2]));
        rotation[0] = -direction[1] / normalizer;
        rotation[1] = direction[0] / normalizer;
        rotation[2] = 0.0f;
        rotation[3] = 0.5f * normalizer;
    }
    return 1;
}

#endif
