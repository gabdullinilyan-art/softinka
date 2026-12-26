#pragma once

#include <cstdint>
#include <vector>

namespace so2::chams_bridge {

struct Candidate {
    std::uint64_t actor_key = 0;
    std::uint64_t model_key = 0;
    std::uint64_t bindings_key = 0;
    std::uint16_t instance = 0;
    std::uint8_t owner = 0;
    float local_distance_m = -1.f;
};

// A validated reply from the ARM helper. Renderer and offscreen counts report
// Unity state changes; they do not by themselves prove a visible chams pass.
struct Status {
    bool connected = false;
    std::uint64_t response_time_ms = 0;
    std::uint32_t guest_pid = 0;
    std::uint16_t flags = 0, target_count = 0;
    bool camera_valid = false, camera_far_clip_applied = false;
    float camera_far_clip_m = 0.f;
    unsigned body_count = 0, renderer_enabled = 0, offscreen_applied = 0;
    unsigned far_guest_count = 0, far_body_count = 0;
    unsigned far_renderer_enabled = 0, far_offscreen_applied = 0;
    unsigned far_clip_short_count = 0;
};

void start();
void stop();
// A fresh target snapshot is published from the render boundary. The bridge
// accepts only the distant renderer and skinning flags defined in the protocol.
void publish(std::uint32_t guest_pid, const std::vector<Candidate>& targets,
             std::uint16_t flags);
Status status();

} // namespace so2::chams_bridge
