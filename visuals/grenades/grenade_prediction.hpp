#pragma once
#include "game/unity_types.hpp"
#include "guest/grenade/grenade_protocol.h"
#include <cstdint>

namespace so2::grenade_prediction {
struct Input {
    bool valid = false;
    uint32_t guest_pid = 0, weapon_id = 0;
    uint64_t weapon_context = 0, weapon_object = 0, parameters_object = 0;
    bool near_throw = false;
    Vector3 origin{}, velocity{};
    float gravity = 9.81f, drag = .06f;
    float restitution = .42f, friction = .72f;
    float radius = .05959504f, duration = 2.f;
    bool impact_detonates = false;
};
struct Snapshot {
    bool connected = false, ready = false;
    uint64_t received_ms = 0;
    so2_grenade_response path{};
    Input calculated_from{};
};
void start();
void stop();
void publish(const Input& input);
Snapshot snapshot();
bool path_matches(const Snapshot& snapshot, const Input& input, uint64_t now);
}
