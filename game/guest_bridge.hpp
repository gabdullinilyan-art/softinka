#pragma once
// guest_bridge.hpp — приём игроков от гостевого агента (LD_PRELOAD в игру,
// agent.c) по TCP 7777. Гость подключается сам на 10.0.2.2:7777.
#include <cstdint>
#include <vector>
#include <mutex>

namespace gb {

#pragma pack(push, 1)
struct NetPlayer {
    float x, y, z;
    uint16_t hp, maxhp, armor;
    uint8_t team, local, stats_ok;
    uint8_t pad;
    uint64_t self;
};
struct Packet {
    uint32_t magic;   // 0x50324F53
    uint32_t count;
    uint32_t tick;
    int32_t  status;
    NetPlayer players[32];
};
#pragma pack(pop)

struct Player {   // нормализованная копия для рендера
    float x, y, z;
    float hp;         // 0..1
    int   hp_raw;
    int   team;
    bool  local;
    uint64_t self;
};

void start();                       // запуск сервера (однократно)
bool ready();                       // есть живой поток данных (тик < 2с)
uint32_t tick();
std::vector<Player> players();      // потокобезопасная копия
uint32_t local_team();

} // namespace gb
