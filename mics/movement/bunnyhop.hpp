#pragma once
#include "mics/movement/bunnyhop_motion.hpp"

namespace so2 {
// Render hook publishes a short-lived permit; the worker owns all input.
void publish_bunnyhop(bool enabled, bool permitted, float gain, float limit);
void stop_bunnyhop();
nerest::bhop::State bunnyhop_status();
float bunnyhop_speed();
unsigned bunnyhop_impulses();
bool bunnyhop_paused();
}
