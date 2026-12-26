#pragma once

#include "features/norec/recoil_patch.hpp"

namespace so2 {
namespace nerest {

inline constexpr int kThirdPersonMinDistance = 1;
inline constexpr int kThirdPersonMaxDistance = 5;
inline constexpr int kThirdPersonDefaultDistance = 3;

// Local libunity.so AArch64: xmt.syzn adds rotation * localOffset to the
// camera position. nrl.LateTick resets that position before every syzn call.
// Replace only the Z load, preserving the game's X/Y offset and rotation.
// The signature includes Quaternion.op_Multiply, the position additions and
// the final Transform.set_position branch. See docs/13_THIRD_PERSON.md.
inline constexpr std::array<InstructionTarget<48>, 1> kThirdPersonTargets{{
    {0x98C9FB0, "xmt.syzn camera local Z", {
        0x66, 0x42, 0x40, 0xBD, // ldr s6, [x19, #0x40]
        0x4D, 0x80, 0x3C, 0x97, // bl Quaternion.op_Multiply
        0x00, 0x29, 0x20, 0x1E,
        0x21, 0x29, 0x21, 0x1E,
        0xE0, 0x03, 0x14, 0xAA,
        0xF4, 0x4F, 0x42, 0xA9,
        0xFE, 0x0F, 0x40, 0xF9,
        0xE9, 0xA3, 0x40, 0x6D,
        0x42, 0x29, 0x22, 0x1E,
        0xE1, 0x03, 0x1F, 0xAA,
        0xEA, 0x07, 0x43, 0xFC,
        0xA3, 0x9C, 0x3C, 0x17, // b Transform.set_position
    }},
}};

constexpr int clamp_third_person_distance(int distance) {
    return distance < kThirdPersonMinDistance ? kThirdPersonMinDistance
         : distance > kThirdPersonMaxDistance ? kThirdPersonMaxDistance : distance;
}

constexpr std::array<std::uint8_t, 4> third_person_instruction(int distance) {
    // All five immediates are exactly representable by AArch64 FMOV S6,#imm.
    constexpr std::uint32_t opcodes[] = {
        0x1E3E1006, 0x1E301006, 0x1E311006, 0x1E321006, 0x1E329006,
    };
    const auto word = opcodes[clamp_third_person_distance(distance) - 1];
    return {{static_cast<std::uint8_t>(word),
             static_cast<std::uint8_t>(word >> 8),
             static_cast<std::uint8_t>(word >> 16),
             static_cast<std::uint8_t>(word >> 24)}};
}

class ThirdPersonPatch : public InstructionPatch<1, 48> {
public:
    ThirdPersonPatch() : InstructionPatch(kThirdPersonTargets) {}

    int distance() const {
        // A failed verification may leave the attempted instruction installed.
        // Report the owned instruction even while restoration is pending.
        for (int value = kThirdPersonMinDistance; value <= kThirdPersonMaxDistance; ++value)
            if (instruction() == third_person_instruction(value)) return value;
        return kThirdPersonDefaultDistance;
    }

    template <class Read, class Write>
    bool apply(Context context, int distance, Read&& read, Write&& write) {
        const int next = clamp_third_person_distance(distance);
        return InstructionPatch::apply(context, third_person_instruction(next), read, write);
    }
};

} // namespace nerest
} // namespace so2
