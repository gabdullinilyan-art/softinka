#pragma once

#include <array>
#include <cstdint>
#include "guest/skin/skin_protocol.h"

namespace so2::skin_bridge {
void start();
void stop();
bool connected();
void publish(std::uint32_t guest_pid, bool enabled,
             const std::array<std::int32_t, SO2_SKIN_WEAPON_COUNT>& skin_ids);
}
