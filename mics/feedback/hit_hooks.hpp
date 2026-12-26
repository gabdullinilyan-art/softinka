// hit_hooks.hpp — MinHook-детуры на гостевые функции попаданий (SysV x86_64).
// Источники событий (дамп 1.0.0):
//   ake::ghiz(in HitRequest)  RVA 0x948E7F4 — применение хита к актору:
//                                             ShotPoint/Point/ProducerId/Bone/WeaponId
//   hyi::actn(byte, DamageData) RVA 0xA2F3284 — HUD-аккумулятор урона:
//                                             Damage/Bone/WeaponId/IsKillingDamage
//   vfp::suij(List,Vec3,Vec3,WeaponId) RVA 0x98D878C — вью поверхностных попаданий:
//                                             start/finish линии выстрела (трейсер)
#pragma once
#include <cstdint>
#include <vector>
#include "game/unity_types.hpp"

namespace so2::hits {

struct HitEvent {          // ake::ghiz — хит ПРИМЕНЁН к victim
    uint64_t ms = 0;
    uint8_t  victim_owner = 0;   // ake+0x14
    uint16_t victim_inst = 0;    // ake+0x16
    uint8_t  producer_owner = 0; // HitRequest.ProducerId.owner
    Vector3  shot{0,0,0};        // HitRequest.ShotPoint
    Vector3  point{0,0,0};       // HitRequest.Point
    int      bone = -1;          // HumanBodyBones (игровая нумерация)
    uint16_t weapon_id = 0;
};

struct DamageEvent {       // ARM PlayerDamageEvent or native hyi::actn
    uint64_t ms = 0;
    uint8_t  victim_slot = 0;    // первый байтовый аргумент
    int      producer_owner = 0; // DamageData.ProducerOwnerId
    int      damage = 0;
    int      bone = -1;
    uint16_t weapon_id = 0;
    bool     killing = false;
    bool     has_points = false;
    Vector3  shot{0,0,0};
    Vector3  point{0,0,0};
};

struct TracerEvent {       // vfp::suij — линия выстрела + поверхностные хиты
    uint64_t ms = 0;
    Vector3  start{0,0,0};
    Vector3  finish{0,0,0};
    uint8_t  producer_owner = 0; // ARM SHOT; 0 = неизвестен, фильтр по позиции
    uint16_t weapon_id = 0;
    uint32_t surface_count = 0;
};

// вызывать после g_il2cpp.init() и только при is_x64_native().
bool install();
void uninstall();

// забирает накопленные события (render-поток, раз в кадр)
void poll(std::vector<HitEvent>& hits, std::vector<DamageEvent>& dmgs,
          std::vector<TracerEvent>& tracers);

// Guest ARM64 feedback bridge uses the same bounded, thread-safe event queues
// as native x64 detours. An event must already be classified by its source.
void submit(const HitEvent& hit);
void submit(const DamageEvent& damage);
void submit(const TracerEvent& tracer);

bool hooked_ghiz();
bool hooked_actn();
bool hooked_suij();

} // namespace so2::hits
