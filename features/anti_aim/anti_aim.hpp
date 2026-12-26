#pragma once
#include "features/anti_aim/pitch_control.hpp"

namespace so2 {
void publish_anti_aim(bool enabled, bool permitted, const nerest::anti_aim::Settings& settings);
void stop_anti_aim();
nerest::anti_aim::State anti_aim_status();
float anti_aim_pitch();
bool anti_aim_guest_connected();
std::uint32_t anti_aim_guest_shadow_count();
unsigned anti_aim_guest_shadow_age_ms();
float anti_aim_guest_shadow_pitch();
float anti_aim_guest_shadow_yaw();
std::uint32_t anti_aim_guest_gate_reason();
std::uint32_t anti_aim_guest_gate_count();
std::uint32_t anti_aim_guest_gate_tick();
unsigned anti_aim_guest_gate_age_ms();
}
