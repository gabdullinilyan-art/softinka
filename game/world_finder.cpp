// world_finder.cpp — v21: глобальный скан RW-памяти на мир (njh) через
// валидацию цепочки njh→gat→gzx→yjk→krm[] с гостевым фильтром адресов.
#include "game/world_finder.hpp"
#include "core/common.hpp"
#include "core/scanner.hpp"
#include <windows.h>
#include <cstring>
#include <cmath>

namespace so2 {

namespace woff {
constexpr size_t njh_FACTORY = 0x40;
constexpr size_t gat_STORE   = 0x30;
constexpr size_t gzx_LIST    = 0x18;
constexpr size_t yjk_ITEMS   = 0x10;
constexpr size_t arr_LEN     = 0x18;
constexpr size_t arr_DATA    = 0x20;
constexpr size_t ake_NETID   = 0x10;
constexpr size_t ake_PARTS   = 0x28;
constexpr size_t ake_VIEW    = 0x68;
constexpr size_t ake_STATS   = 0x70;
constexpr size_t rct_EURARR  = 0x20;
constexpr size_t tof_VEC0    = 0x10;
constexpr size_t ylw_U16     = 0x10;
constexpr size_t ylw_BOOL    = 0x1C;
constexpr size_t ylw_FLOAT   = 0x20;
}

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

// гостевый указатель: managed heap, не хост-натив (0x7FF8...) и не низкая память
static bool gp(uintptr_t p) {
    return p >= 0x100000000ULL && p < 0x7F000000000ULL;
}

static bool rd_page(uintptr_t base, uint8_t out[0x1000]) {
#ifdef _MSC_VER
    __try { memcpy(out, (const void*)base, 0x1000); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
#else
    if (!ptr_readable((void*)base, 0x1000)) return false;
    memcpy(out, (const void*)base, 0x1000); return true;
#endif
}

WorldFinder g_world;

void WorldFinder::find(uintptr_t il2cpp_base, uint64_t il2cpp_size) {
    if (world_ && validate_world(world_)) {
        update_entities();
        return;
    }
    world_ = 0;
    entities_.clear();

    LOG("[world] глобальный скан RW на njh (валидация цепочки)...");
    uint8_t page[0x1000];
    auto regions = scan_regions();
    for (auto& r : regions) {
        if (r.protect & (PAGE_NOACCESS | PAGE_GUARD)) continue;
        DWORD p = r.protect & 0xFF;
        if (p != PAGE_READWRITE && p != PAGE_WRITECOPY &&
            p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY) continue;
        if (r.size < 0x1000) continue;
        for (uintptr_t off = 0; off + 0x1000 <= r.size; off += 0x1000) {
            uintptr_t base = r.base + off;
            if (!rd_page(base, page)) continue;
            // скан по 8-байтовым словам: кандидаты на njh (гостевые указатели)
            for (uint32_t o = 0; o + 0x50 <= 0x1000; o += 8) {
                uintptr_t cand;
                memcpy(&cand, page + o, 8);
                if (!gp(cand)) continue;
                // быстрый пре-фильтр: njh+0x40 (gat) тоже должен быть гостевым
                uintptr_t gat = r64(cand + woff::njh_FACTORY);
                if (!gp(gat)) continue;
                if (!validate_world(cand)) continue;
                world_ = cand;
                LOG("[world] НАЙДЕН: njh=0x%llX", (unsigned long long)cand);
                update_entities();
                return;
            }
        }
    }
    LOG("[world] не найден");
}

bool WorldFinder::validate_world(uintptr_t njh) {
    uintptr_t gat = r64(njh + woff::njh_FACTORY);
    if (!gp(gat)) return false;
    uintptr_t gzx = r64(gat + woff::gat_STORE);
    if (!gp(gzx)) return false;
    uintptr_t yjk = r64(gzx + woff::gzx_LIST);
    if (!gp(yjk)) return false;
    uintptr_t arr = r64(yjk + woff::yjk_ITEMS);
    if (!gp(arr)) return false;
    uint32_t len = r32(arr + woff::arr_LEN);
    if (len < 1 || len > 100) return false;
    // минимум 2 валидных гостевых элемента
    int valid = 0;
    for (uint32_t i = 0; i < len && i < 5; i++) {
        uintptr_t e = r64(arr + woff::arr_DATA + (uintptr_t)i * 8);
        if (gp(e)) valid++;
    }
    return valid >= 2;
}

void WorldFinder::update_entities() {
    entities_.clear();
    if (!world_) return;

    uintptr_t gat = r64(world_ + woff::njh_FACTORY);
    if (!gp(gat)) return;
    uintptr_t gzx = r64(gat + woff::gat_STORE);
    if (!gp(gzx)) return;
    uintptr_t yjk = r64(gzx + woff::gzx_LIST);
    if (!gp(yjk)) return;
    uintptr_t arr = r64(yjk + woff::yjk_ITEMS);
    if (!gp(arr)) return;
    uint32_t len = r32(arr + woff::arr_LEN);
    if (len == 0 || len > 100) return;

    int rejected_netid = 0, rejected_stats = 0, rejected_view = 0, rejected_pos = 0;
    uintptr_t stats = 0, view = 0;
    for (uint32_t i = 0; i < len && entities_.size() < 40; i++) {
        uintptr_t ent = r64(arr + woff::arr_DATA + (uintptr_t)i * 8);
        if (!gp(ent)) continue;

        uint32_t owner = r32(ent + woff::ake_NETID);
        uint32_t inst = r32(ent + woff::ake_NETID + 4);
        uintptr_t stats = r64(ent + woff::ake_STATS);
        uintptr_t view = r64(ent + woff::ake_VIEW);

        // дебаг: логируем первые 5 сущностей
        if (i < 5) {
            LOG("[world] ent[%u]=0x%llX owner=%u inst=%u stats=0x%llX view=0x%llX",
                i, (unsigned long long)ent, owner, inst,
                (unsigned long long)stats, (unsigned long long)view);
        }

        if (owner >= 64 || inst < 1 || inst > 10000000) { rejected_netid++; continue; }
        if (!gp(stats)) { rejected_stats++; continue; }
        if (!gp(view)) { rejected_view++; continue; }

        WActor a;
        a.ake = ent;
        a.owner = owner;
        a.instance = inst;

        // позиция: parts@0x28 → eur[]@0x20 → часть с float3 на +0x10
        uintptr_t rct = r64(ent + woff::ake_PARTS);
        if (gp(rct)) {
            uintptr_t parts = r64(rct + woff::rct_EURARR);
            if (gp(parts)) {
                uint32_t plen = r32(parts + woff::arr_LEN);
                if (plen > 0 && plen <= 64) {
                    for (uint32_t j = 0; j < plen; j++) {
                        uintptr_t part = r64(parts + woff::arr_DATA + (uintptr_t)j * 8);
                        if (!gp(part)) continue;
                        float x = rf(part + woff::tof_VEC0);
                        float y = rf(part + woff::tof_VEC0 + 4);
                        float z = rf(part + woff::tof_VEC0 + 8);
                        if (std::isnan(x) || std::isnan(y) || std::isnan(z)) continue;
                        if (std::fabs(x) > 5000 || std::fabs(y) > 5000 || std::fabs(z) > 5000) continue;
                        if (x == 0 && y == 0 && z == 0) continue;
                        a.x = x; a.y = y; a.z = z;
                        a.has_pos = true;
                        break;
                    }
                }
            }
        }

        // статистика: ylw@0x70
        if (gp(stats)) {
            for (int k = 0; k < 6; k++)
                a.u16[k] = (uint16_t)r32(stats + woff::ylw_U16 + k * 2);
            rd(stats + woff::ylw_BOOL, &a.alive, 1);
            a.sfloat = rf(stats + woff::ylw_FLOAT);
        }

        if (a.has_pos) entities_.push_back(a);
    }
    LOG("[world] сущностей: %u (из %u, отброшено: netid=%d stats=%d view=%d pos=%d)",
        (unsigned)entities_.size(), len, rejected_netid, rejected_stats, rejected_view, rejected_pos);
}

} // namespace so2
