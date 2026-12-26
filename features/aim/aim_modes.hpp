#pragma once

#include "features/aim/aim_target.hpp"

namespace so2::aim_modes {

struct Selections {
    aim_target::Selection mouse{};
    aim_target::Selection silent{};
};

// The mouse key gates only cursor movement. Silent selection stays current
// while enabled and uses its own radius; both retain the same identity,
// team, pose-age, bone and range validation in aim_target::select.
inline Selections select(const aim_target::Candidate* candidates, std::size_t count,
                         const aim_target::Context& context, aim_target::Options options,
                         bool mouse_active, bool silent_active,
                         float mouse_fov_px, float silent_fov_px,
                         aim_target::Bone silent_bone = aim_target::Bone::count) {
    Selections result;
    if (mouse_active) {
        options.fov_px = mouse_fov_px;
        options.hitbox_center = false;
        result.mouse = aim_target::select(candidates, count, context, options);
    }
    if (silent_active) {
        options.fov_px = silent_fov_px;
        if (silent_bone != aim_target::Bone::count) options.bone = silent_bone;
        options.hitbox_center = true;
        result.silent = aim_target::select(candidates, count, context, options);
    }
    return result;
}

} // namespace so2::aim_modes
