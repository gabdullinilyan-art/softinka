#pragma once

#include <cstdint>
#include "guest/skin/glove_protocol.h"

namespace so2::glove_bridge {
void start();
void stop();
bool connected();
void publish(std::uint32_t guest_pid, bool enabled, std::int32_t glove_id);
}
