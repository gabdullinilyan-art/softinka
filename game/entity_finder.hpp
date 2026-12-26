// entity_finder.hpp — v22: BFS от мира
#pragma once
#include <cstdint>
#include <vector>

namespace so2 {

struct MirrorGroup;

struct Actor {
    uintptr_t ake = 0;
    uint32_t owner = 0, instance = 0;
    float x = 0, y = 0, z = 0;
    bool has_pos = false;
    bool is_self = false;
    uint16_t u16[6] = {0,0,0,0,0,0};
    bool alive = false;
    float sfloat = 0;
};

class EntityFinder {
public:
    void resolve(const std::vector<MirrorGroup>& groups);
    std::vector<Actor> actors() const { return actors_; }
    bool ready() const { return !actors_.empty(); }

private:
    void update_from_path();
    uint32_t path_hash_ = 0;
    uintptr_t root_ = 0;
    std::vector<Actor> actors_;
};

extern EntityFinder g_finder;

} // namespace so2
