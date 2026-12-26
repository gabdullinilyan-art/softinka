#pragma once

#include "visuals/camera/camera_projection.hpp"
#include "features/norec/recoil_patch.hpp"

#include <array>
#include <cmath>
#include <cstring>

namespace so2::nerest {

// Local ELF registration: 53798DC -> 5365204 -> 5A7C2B8 returns Camera+70;
// 53798F0 -> 5365228 -> 5A7C31C returns Camera+B0. Managed getters first
// load Object.m_CachedPtr at +10. These are native caches, refreshed by Unity's
// render path; callers must check their eye against the current local player.
inline constexpr std::uint64_t kNativeCameraView = 0x70;
inline constexpr std::uint64_t kNativeCameraProjection = 0xB0;

inline bool native_camera_pointer(std::uint64_t value) {
    return value >= 0x100000000ULL && value <= 0x7FFFFFFFFFFFULL - 0xF0 && !(value & 7);
}

// Render threads use their own uncached page walk. The engine's TLB and data
// page cache belong to its worker and must never be touched concurrently.
// Physical callback: bool(uint64_t physical_address, void* output, size_t size).
template <class ReadPhysical>
bool read_camera_guest(const PatchContext& context, std::uint64_t address,
                       void* output, std::size_t size, ReadPhysical&& read_physical) {
    constexpr std::uint64_t physical_mask = 0x000FFFFFFFFFF000ULL;
    constexpr std::uint64_t user_limit = 0x0000800000000000ULL;
    if (!context.cr3 || !output || !size || address >= user_limit || size > user_limit - address)
        return false;
    auto* destination = static_cast<std::uint8_t*>(output);
    for (std::size_t done = 0; done < size;) {
        const auto current = address + done;
        auto table = context.cr3 & physical_mask;
        std::uint64_t physical = 0;
        for (int level = 3; level >= 0; --level) {
            const auto index = (current >> (12 + 9 * level)) & 0x1FF;
            std::uint64_t entry = 0;
            if (!read_physical(table + index * 8, &entry, sizeof(entry)) || !(entry & 1)) return false;
            if (level > 0 && (entry & 0x80)) {
                if (level == 3) return false; // No 512 GB pages in this four-level layout.
                const auto page_mask = (1ULL << (12 + 9 * level)) - 1;
                physical = (entry & physical_mask & ~page_mask) | (current & page_mask);
                break;
            }
            table = entry & physical_mask;
            if (level == 0) physical = table | (current & 0xFFF);
        }
        const auto remaining = size - done;
        const auto page_bytes = static_cast<std::size_t>(0x1000 - (current & 0xFFF));
        const auto count = remaining < page_bytes ? remaining : page_bytes;
        if (!read_physical(physical, destination + done, count)) return false;
        done += count;
    }
    return true;
}

// Read callback must return true only for a complete read in the supplied
// process/session. Failure clears output so a previous camera cannot leak out.
template <class Read>
bool read_native_camera_vp(const PatchContext& context, std::uint64_t managed_camera,
                           float out[16], Read&& read) {
    if (!out) return false;
    std::memset(out, 0, sizeof(float) * 16);
    if (!context.cr3 || !native_camera_pointer(managed_camera)) return false;
    std::uint64_t native = 0;
    if (!read(context, managed_camera + 0x10, &native, sizeof(native)) ||
        !native_camera_pointer(native)) return false;

    std::array<float, 32> matrices{};
    if (!read(context, native + kNativeCameraView, matrices.data(), sizeof(matrices))) return false;
    // A destroyed/replaced managed Camera must not publish its old native data.
    std::uint64_t confirmed = 0;
    if (!read(context, managed_camera + 0x10, &confirmed, sizeof(confirmed)) || confirmed != native)
        return false;
    for (float value : matrices) if (!std::isfinite(value)) return false;
    const float* view = matrices.data();
    const float* projection = matrices.data() + 16;

    // Unity worldToCamera is an affine rigid inverse, including its Z flip.
    // Permit either determinant sign; reject singular, scaled and skewed data.
    if (std::fabs(view[3]) > .0001f || std::fabs(view[7]) > .0001f ||
        std::fabs(view[11]) > .0001f || std::fabs(view[15] - 1.f) > .0001f) return false;
    const Vector3 x{view[0], view[4], view[8]};
    const Vector3 y{view[1], view[5], view[9]};
    const Vector3 z{view[2], view[6], view[10]};
    if (std::fabs(dot(x, x) - 1.f) > .025f || std::fabs(dot(y, y) - 1.f) > .025f ||
        std::fabs(dot(z, z) - 1.f) > .025f || std::fabs(dot(x, y)) > .025f ||
        std::fabs(dot(x, z)) > .025f || std::fabs(dot(y, z)) > .025f ||
        std::fabs(dot(x, cross(y, z))) < .95f) return false;

    // A projection has its perspective origin at zero. inspect also checks its
    // focal lengths, aspect, depth term and nonsingular perspective basis.
    camera_projection::CameraFrame projected;
    if (!camera_projection::inspect(projection, projected) || len3(projected.eye) > .001f ||
        std::fabs(projection[3]) > .0001f || std::fabs(projection[7]) > .0001f ||
        std::fabs(projection[15]) > .0001f) return false;

    // Unity Matrix4x4 is column-major. Projection * view retains GL W=-view.Z.
    std::array<float, 16> result{};
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row) {
            double value = 0.;
            for (int k = 0; k < 4; ++k)
                value += static_cast<double>(projection[row + k * 4]) * view[k + column * 4];
            result[row + column * 4] = static_cast<float>(value);
        }
    camera_projection::CameraFrame camera;
    if (!camera_projection::inspect(result.data(), camera)) return false;
    std::memcpy(out, result.data(), sizeof(result));
    return true;
}

} // namespace so2::nerest
