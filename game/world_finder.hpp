// world_finder.hpp — прямой data-only поиск мира
#pragma once
#include <cstdint>
#include <vector>

namespace so2 {

struct WActor {
    uintptr_t ake = 0;
    uint32_t owner = 0, instance = 0;
    float x = 0, y = 0, z = 0;
    bool has_pos = false;
    uint16_t u16[6] = {0,0,0,0,0,0};
    bool alive = false;
    float sfloat = 0;
};

class WorldFinder {
public:
    void find(uintptr_t il2cpp_base, uint64_t il2cpp_size);
    std::vector<WActor> entities() const { return entities_; }
    uintptr_t world() const { return world_; }
    bool ready() const { return world_ != 0; }

private:
    bool validate_world(uintptr_t njh);
    void update_entities();
    uintptr_t world_ = 0;
    std::vector<WActor> entities_;
};

extern WorldFinder g_world;

} // namespace so2
