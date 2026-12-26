// hit_hooks.cpp — установка детуров на гостевой код libil2cpp.so (native x86_64).
// Детур-заглушки живут в sysv_*.{S,asm}: гостевые аргументы (SysV) перекладываются
// в Win64-вызов C++-хэндлера, затем управление уходит в trampoline MinHook.
#include "mics/feedback/hit_hooks.hpp"
#include "core/common.hpp"
#include "core/il2cpp_api.hpp"
#include "MinHook.h"
#include <mutex>
#include <deque>
#include <cstring>

namespace so2::hits {

// RVA из дампа 1.0.0 (offsets.hpp: ake::m_apply_hit)
static constexpr uintptr_t RVA_GHIZ = 0x948E7F4;   // ake::ghiz(in HitRequest)
static constexpr uintptr_t RVA_ACTN = 0xA2F3284;   // hyi::actn(byte, hyi.DamageData)
static constexpr uintptr_t RVA_SUIJ = 0x98D878C;   // vfp::suij(List<SurfaceHit>,Vec3,Vec3,WeaponId)

// ---- очередь событий (пишут гостевые потоки, читает render-поток) ----
static std::mutex g_mtx;
static std::deque<HitEvent>    g_hits;
static std::deque<DamageEvent> g_dmgs;
static std::deque<TracerEvent> g_tracers;
static bool g_on_ghiz = false, g_on_actn = false, g_on_suij = false;

template <class T>
static void push(std::deque<T>& q, const T& e) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (q.size() >= 64) q.pop_front();
    q.push_back(e);
}

void submit(const HitEvent& hit) { push(g_hits, hit); }
void submit(const DamageEvent& damage) { push(g_dmgs, damage); }
void submit(const TracerEvent& tracer) { push(g_tracers, tracer); }

// ---- C++-хэндлеры (Win64 ABI, зовутся из asm-заглушек) ----
// HitRequest layout (dump): Guid 0x0 | ShotPoint 0x10 | Point 0x1C | Impulse 0x28 |
// ArmorPen 0x2C | ProducerId 0x30 (u32 id, u8 owner, u8 type, u16 inst) |
// WeaponId 0x38 | WeaponMetaId 0x3A | DamageReduceMult 0x3C | Bone 0x40
extern "C" void ghiz_handler(const uint8_t* ake_self, const uint8_t* hit_request) {
    if (!ake_self || !hit_request) return;
    HitEvent e;
    e.ms = GetTickCount64();
    e.victim_owner    = ake_self[0x14];
    memcpy(&e.victim_inst, ake_self + 0x16, 2);
    memcpy(&e.shot,  hit_request + 0x10, sizeof(Vector3));
    memcpy(&e.point, hit_request + 0x1C, sizeof(Vector3));
    e.producer_owner  = hit_request[0x34]; // ProducerId.owner (u8 @ +0x30+4)
    memcpy(&e.weapon_id, hit_request + 0x38, 2);
    memcpy(&e.bone, hit_request + 0x40, 4);
    if (!std::isfinite(e.point.x) || !std::isfinite(e.point.y) || !std::isfinite(e.point.z))
        return;
    push(g_hits, e);
}

// hyi.DamageData (20 байт, by-value на стеке гостя): int ProducerOwnerId 0x0 |
// int Damage 0x4 | int Bone 0x8 | u16 WeaponId 0xC | u16 MetaId 0xE | bool Kill 0x10
extern "C" void actn_handler(void* /*self*/, uint32_t victim_slot, const uint8_t* damage_data) {
    if (!damage_data) return;
    DamageEvent e;
    e.ms = GetTickCount64();
    e.victim_slot = (uint8_t)victim_slot;
    memcpy(&e.producer_owner, damage_data + 0x0, 4);
    memcpy(&e.damage,         damage_data + 0x4, 4);
    memcpy(&e.bone,           damage_data + 0x8, 4);
    memcpy(&e.weapon_id,      damage_data + 0xC, 2);
    e.killing = damage_data[0x10] != 0;
    if (e.damage < 0 || e.damage > 10000) return;
    push(g_dmgs, e);
}

// vfp::suij: Vec3 start/finish приехали по SSE-регистрам, заглушка сложила
// их в буфер float[6] {sx,sy,sz,fx,fy,fz}. List<SurfaceHit>* — Il2CppList:
// object header 0x10 | items[] 0x10 | size int 0x18.
extern "C" void suij_handler(void* /*self*/, const uint8_t* list, uint32_t weapon,
                             const float* pos6) {
    if (!pos6) return;
    TracerEvent e;
    e.ms = GetTickCount64();
    e.start  = { pos6[0], pos6[1], pos6[2] };
    e.finish = { pos6[3], pos6[4], pos6[5] };
    e.weapon_id = (uint16_t)weapon;
    if (list) {
        int32_t count = 0;
        memcpy(&count, list + 0x18, 4);
        if (count >= 0 && count < 64) e.surface_count = (uint32_t)count;
    }
    if (!std::isfinite(e.start.x) || !std::isfinite(e.finish.x)) return;
    if (len3(e.finish - e.start) > 1000.f) return; // мусор не тащим в очередь
    push(g_tracers, e);
}

// asm-заглушки и слоты trampolines (sysv_gnu.S / sysv_msvc.asm)
extern "C" {
    extern void* ghiz_detour;
    extern void* actn_detour;
    extern void* suij_detour;
    extern void* ghiz_trampoline;
    extern void* actn_trampoline;
    extern void* suij_trampoline;
}

static bool install_one(const char* name, uintptr_t rva, void* detour, void** tramp_slot) {
    void* target = (void*)(g_il2cpp.base + rva);
    if (!ptr_readable(target, 8)) {
        LOG("[hits] %s: цель %p не читается — хук НЕ установлен", name, target);
        return false;
    }
    // лёгкая sanity-проверка пролога: функции clang x64 обычно начинаются с
    // push rbp(0x55) / push rbx(0x53) / sub rsp(0x48 0x83/0x81) / mov(0x48/0x4C)
    const uint8_t b0 = *(const uint8_t*)target;
    if (!(b0 == 0x55 || b0 == 0x53 || b0 == 0x56 || b0 == 0x57 || b0 == 0x41 ||
          b0 == 0x48 || b0 == 0x4C || b0 == 0x40 || b0 == 0xF3)) {
        LOG("[hits] %s: неожиданный первый байт 0x%02X @ %p — хук НЕ установлен",
            name, b0, target);
        return false;
    }
    void* trampoline = nullptr;
    if (MH_CreateHook(target, detour, &trampoline) != MH_OK || !trampoline) {
        LOG("[hits] %s: MH_CreateHook не удался", name);
        return false;
    }
    *tramp_slot = trampoline;
    if (MH_EnableHook(target) != MH_OK) {
        LOG("[hits] %s: MH_EnableHook не удался", name);
        MH_RemoveHook(target);
        return false;
    }
    LOG("[hits] %s: хук установлен @ %p (tramp %p)", name, target, trampoline);
    return true;
}

bool install() {
    if (!g_il2cpp.base || !g_il2cpp.is_x64_native()) {
        LOG("[hits] libil2cpp не native x86_64 — хуки попаданий выключены");
        return false;
    }
    bool any = false;
    g_on_ghiz = install_one("ake::ghiz", RVA_GHIZ, (void*)&ghiz_detour, &ghiz_trampoline);
    g_on_actn = install_one("hyi::actn", RVA_ACTN, (void*)&actn_detour, &actn_trampoline);
    g_on_suij = install_one("vfp::suij", RVA_SUIJ, (void*)&suij_detour, &suij_trampoline);
    any = g_on_ghiz || g_on_actn || g_on_suij;
    LOG("[hits] итог: ghiz=%d actn=%d suij=%d", g_on_ghiz, g_on_actn, g_on_suij);
    return any;
}

void uninstall() {
    if (g_on_ghiz) { MH_DisableHook((void*)(g_il2cpp.base + RVA_GHIZ)); g_on_ghiz = false; }
    if (g_on_actn) { MH_DisableHook((void*)(g_il2cpp.base + RVA_ACTN)); g_on_actn = false; }
    if (g_on_suij) { MH_DisableHook((void*)(g_il2cpp.base + RVA_SUIJ)); g_on_suij = false; }
}

void poll(std::vector<HitEvent>& hits, std::vector<DamageEvent>& dmgs,
          std::vector<TracerEvent>& tracers) {
    std::lock_guard<std::mutex> lk(g_mtx);
    hits.assign(g_hits.begin(), g_hits.end());       g_hits.clear();
    dmgs.assign(g_dmgs.begin(), g_dmgs.end());       g_dmgs.clear();
    tracers.assign(g_tracers.begin(), g_tracers.end()); g_tracers.clear();
}

bool hooked_ghiz() { return g_on_ghiz; }
bool hooked_actn() { return g_on_actn; }
bool hooked_suij() { return g_on_suij; }

} // namespace so2::hits
