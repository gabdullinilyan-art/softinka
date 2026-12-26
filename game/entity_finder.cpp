// entity_finder.cpp — v22: BFS от мира (njh) через все поля,
// поиск массивов с валидными акторами (owner<64 + ненулевая позиция).
#include "game/entity_finder.hpp"
#include "game/entity_tracker.hpp"
#include "game/world_finder.hpp"
#include "core/common.hpp"
#include "core/scanner.hpp"
#include <windows.h>
#include <cstring>
#include <cmath>

namespace so2 {

static bool rd(uintptr_t a, void* out, size_t n) {
#ifdef _MSC_VER
    __try { memcpy(out, (const void*)a, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
#else
    if (!ptr_readable((void*)a, n)) return false;
    memcpy(out, (const void*)a, n); return true;
#endif
}
static uintptr_t r64(uintptr_t a) { uintptr_t v = 0; rd(a, &v, 8); return v; }
static uint32_t r32(uintptr_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }
static float rf(uintptr_t a) { float v = 0; rd(a, &v, 4); return v; }
static bool gp(uintptr_t p) { return p >= 0x10000000000ULL && p < 0x7F000000000ULL; }

EntityFinder g_finder;

// проверка: объект похож на ake (owner/instance + валидные view/stats + позиция)
static bool check_actor(uintptr_t e, Actor& out) {
    if (!gp(e)) return false;
    uint32_t owner = r32(e + 0x10);
    uint32_t inst = r32(e + 0x14);
    if (owner >= 64 || inst < 1 || inst > 10000000) return false;
    uintptr_t stats = r64(e + 0x70);
    if (!gp(stats)) return false;
    uintptr_t rct = r64(e + 0x28);
    if (!gp(rct)) return false;

    // позиция через parts
    uintptr_t parts = r64(rct + 0x20);
    if (!gp(parts)) return false;
    uint32_t plen = r32(parts + 0x18);
    if (plen == 0 || plen > 64) return false;
    for (uint32_t j = 0; j < plen; j++) {
        uintptr_t part = r64(parts + 0x20 + (uintptr_t)j * 8);
        if (!gp(part)) continue;
        float x = rf(part + 0x10), y = rf(part + 0x14), z = rf(part + 0x18);
        if (std::isnan(x) || std::isnan(y) || std::isnan(z)) continue;
        if (std::fabs(x) > 5000 || std::fabs(y) > 5000 || std::fabs(z) > 5000) continue;
        if (x == 0 && y == 0 && z == 0) continue;
        // реальная позиция!
        out.ake = e; out.owner = owner; out.instance = inst;
        out.x = x; out.y = y; out.z = z; out.has_pos = true;
        // статистика
        for (int k = 0; k < 6; k++)
            out.u16[k] = (uint16_t)r32(stats + 0x10 + k * 2);
        rd(stats + 0x1C, &out.alive, 1);
        out.sfloat = rf(stats + 0x20);
        return true;
    }
    return false;
}

// BFS: обходим объекты от корня, ищем массивы с акторами
// depth 0: корень (мир/gat/gzx)
// depth 1: поля корня → объекты
// depth 2: поля объектов → массивы
static bool bfs_find_actors(uintptr_t root, std::vector<Actor>& out, uint32_t& path_hash) {
    out.clear();
    path_hash = 0;

    // depth 1: читаем все поля корня (0x10..0x60)
    for (uint32_t f1 = 0x10; f1 <= 0x60; f1 += 8) {
        uintptr_t obj1 = r64(root + f1);
        if (!gp(obj1)) continue;

        // вариант A: сам объект — актор
        Actor a;
        if (check_actor(obj1, a)) {
            out.push_back(a);
            path_hash = f1;
            continue;
        }

        // depth 2: поля объекта
        for (uint32_t f2 = 0x10; f2 <= 0x40; f2 += 8) {
            uintptr_t obj2 = r64(obj1 + f2);
            if (!gp(obj2)) continue;

            // вариант B: obj2 — актор
            if (check_actor(obj2, a)) {
                out.push_back(a);
                path_hash = (f1 << 8) | f2;
                continue;
            }

            // вариант C: obj2 — массив, элементы — акторы
            uint32_t len = r32(obj2 + 0x18);
            if (len >= 1 && len <= 100) {
                for (uint32_t i = 0; i < len && out.size() < 40; i++) {
                    uintptr_t ent = r64(obj2 + 0x20 + (uintptr_t)i * 8);
                    if (!gp(ent)) continue;
                    if (check_actor(ent, a)) {
                        out.push_back(a);
                        path_hash = (f1 << 16) | (f2 << 8) | 1;
                    }
                }
            }

            // вариант D: obj2 — объект, чьи поля — акторы (depth 3)
            for (uint32_t f3 = 0x10; f3 <= 0x30 && out.size() < 10; f3 += 8) {
                uintptr_t obj3 = r64(obj2 + f3);
                if (!gp(obj3)) continue;
                uint32_t len3 = r32(obj3 + 0x18);
                if (len3 < 1 || len3 > 100) continue;
                for (uint32_t i = 0; i < len3 && out.size() < 40; i++) {
                    uintptr_t ent = r64(obj3 + 0x20 + (uintptr_t)i * 8);
                    if (!gp(ent)) continue;
                    if (check_actor(ent, a)) {
                        out.push_back(a);
                        path_hash = (f1 << 24) | (f2 << 16) | (f3 << 8) | 2;
                    }
                }
            }
        }
    }
    return !out.empty();
}

void EntityFinder::resolve(const std::vector<MirrorGroup>& groups) {
    (void)groups; // не нужен — работаем от мира

    if (!g_world.ready()) return;

    // если путь уже известен — быстрая выборка
    if (path_hash_ != 0) {
        update_from_path();
        if (!actors_.empty()) return;
        path_hash_ = 0; // путь сломался — переискать
    }
    actors_.clear();

    uintptr_t world = g_world.world();
    LOG("[finder] BFS от мира 0x%llX", (unsigned long long)world);

    // пробуем от мира и от gat
    uintptr_t gat = r64(world + 0x40);
    uintptr_t gzx = gp(gat) ? r64(gat + 0x30) : 0;

    std::vector<Actor> found;
    uint32_t ph = 0;
    if (bfs_find_actors(world, found, ph) && found.size() >= 1) {
        actors_ = found; path_hash_ = ph; root_ = world;
        LOG("[finder] мир → акторы: %u (path=0x%X)", (unsigned)found.size(), ph);
        return;
    }
    if (gp(gat) && bfs_find_actors(gat, found, ph) && found.size() >= 1) {
        actors_ = found; path_hash_ = ph; root_ = gat;
        LOG("[finder] gat → акторы: %u (path=0x%X)", (unsigned)found.size(), ph);
        return;
    }
    if (gp(gzx) && bfs_find_actors(gzx, found, ph) && found.size() >= 1) {
        actors_ = found; path_hash_ = ph; root_ = gzx;
        LOG("[finder] gzx → акторы: %u (path=0x%X)", (unsigned)found.size(), ph);
        return;
    }
    LOG("[finder] BFS не нашёл акторов");
}

// быстрая выборка по известному пути
void EntityFinder::update_from_path() {
    actors_.clear();
    if (!path_hash_ || !root_) return;

    // упрощение: просто повторяем BFS (он быстрый — depth 2-3, обходит сотни указателей)
    std::vector<Actor> found;
    uint32_t ph = 0;
    if (bfs_find_actors(root_, found, ph)) {
        actors_ = found;
    }
}

} // namespace so2
