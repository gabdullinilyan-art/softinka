#ifndef SO2_FEEDBACK_DIGITS_H
#define SO2_FEEDBACK_DIGITS_H

#include <stdint.h>

/* Local XY strokes are rotated into the camera plane by the Unity camera
 * quaternion.  One Unity Cube is used per lit stroke. */
typedef struct {
    float x, y, width, height;
} so2_feedback_digit_stroke;

static const so2_feedback_digit_stroke so2_feedback_digit_strokes[7] = {
    { 0.000f,  0.085f, 0.074f, 0.012f}, /* top */
    { 0.046f,  0.043f, 0.012f, 0.074f}, /* upper right */
    { 0.046f, -0.043f, 0.012f, 0.074f}, /* lower right */
    { 0.000f, -0.085f, 0.074f, 0.012f}, /* bottom */
    {-0.046f, -0.043f, 0.012f, 0.074f}, /* lower left */
    {-0.046f,  0.043f, 0.012f, 0.074f}, /* upper left */
    { 0.000f,  0.000f, 0.074f, 0.012f}  /* middle */
};

static const unsigned char so2_feedback_digit_masks[10] = {
    0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f
};

static inline void so2_feedback_rotate_offset(const float q[4],
                                               float x, float y, float out[3]) {
    const float t[3] = {-2.0f * q[2] * y,
                         2.0f * q[2] * x,
                         2.0f * (q[0] * y - q[1] * x)};
    out[0] = x + q[3] * t[0] + q[1] * t[2] - q[2] * t[1];
    out[1] = y + q[3] * t[1] + q[2] * t[0] - q[0] * t[2];
    out[2] =     q[3] * t[2] + q[0] * t[1] - q[1] * t[0];
}

#endif
