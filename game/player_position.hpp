#pragma once

#include "game/player_equipment.hpp"
#include "game/player_skeleton.hpp"

namespace so2::nerest {

enum class PlayerPositionSource : std::uint8_t { none, transform, network };
struct PlayerPosition {
    Vector3 feet{};
    PlayerPositionSource source = PlayerPositionSource::none;
};

// ake.xdzx RVA 9489018 obtains jsx.tsmg and calls Transform.get_position.
// dwc.tsmg RVA 94A074C loads +28 (vtable slot 4), unlike syuz/+30.
// tof.nyoy RVA 949530C loads float3+10. This component is the network root,
// not any arbitrary component whose first 12 bytes resemble finite floats.
template <class Read>
bool read_actor_position(const PatchContext& context, std::uint64_t actor,
                         PlayerPosition& output, Read&& read,
                         std::uint64_t alternate_base = 0) {
    output = {};
    using namespace skeleton_detail;
    std::uint64_t identity = 0;
    if (!context.cr3 || !pointer(actor) || !read(context, actor + 0x10, &identity, 8) || !identity)
        return false;
    const auto position_sane = [](const Vector3& value) {
        return position_valid(value) && std::fabs(value.x) <= 5000.f &&
            std::fabs(value.y) <= 5000.f && std::fabs(value.z) <= 5000.f;
    };
    const auto same_actor = [&] {
        std::uint64_t after = 0;
        return read(context, actor + 0x10, &after, 8) && after == identity;
    };
    std::uint64_t view = 0, transform = 0;
    Vector3 point{};
    if (read(context, actor + 0x68, &view, 8) &&
        equipment_class_method(context, view, 0x1E0, 0x94A074C, alternate_base, read) &&
        read(context, view + 0x28, &transform, 8) &&
        read_transform_position(context, transform, point, read) && position_sane(point)) {
        std::uint64_t view_after = 0, transform_after = 0;
        if (same_actor() && read(context, actor + 0x68, &view_after, 8) && view_after == view &&
            read(context, view + 0x28, &transform_after, 8) && transform_after == transform) {
            output = {point, PlayerPositionSource::transform};
            return true;
        }
        return false;
    }

    std::uint64_t parts = 0, array = 0, count = 0;
    if (!read(context, actor + 0x28, &parts, 8) || !pointer(parts) ||
        !read(context, parts + 0x20, &array, 8) || !pointer(array) ||
        !read(context, array + 0x18, &count, 8) || !count || count > 128) return false;
    std::array<std::uint64_t, 128> entries{};
    if (!read(context, array + 0x20, entries.data(), static_cast<std::size_t>(count * 8)))
        return false;
    for (std::size_t i = 0; i < count; ++i) {
        if (!class_named(context, entries[i], "tof", read) ||
            !read(context, entries[i] + 0x10, &point, sizeof(point)) || !position_sane(point)) continue;
        std::uint64_t parts_after = 0, array_after = 0, component_after = 0;
        if (!same_actor() || !read(context, actor + 0x28, &parts_after, 8) || parts_after != parts ||
            !read(context, parts + 0x20, &array_after, 8) || array_after != array ||
            !read(context, array + 0x20 + i * 8, &component_after, 8) || component_after != entries[i])
            return false;
        output = {point, PlayerPositionSource::network};
        return true;
    }
    return false;
}

} // namespace so2::nerest
