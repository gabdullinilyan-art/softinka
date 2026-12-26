#pragma once

#include <cstdint>

namespace so2::feedback_bridge {

struct Status {
    bool connected = false;
    std::uint64_t shots = 0;
    std::uint64_t hits = 0;
    std::uint64_t damages = 0;
    std::uint64_t last_event_ms = 0;
};

void start();
void stop();
Status status();

} // namespace so2::feedback_bridge
