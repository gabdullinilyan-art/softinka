// hp_array.cpp — чтение массива игроков: HP + ник + позиция из entity-структур.
// Раскладка уточняется агентом 2; первая версия: якорное окно ±0x4000, ищем
// int32 1..100 рядом с Il2CppString (klass 0x20251780, utf16, len 1..24).
#include "game/hp_array.hpp"
#include "core/common.hpp"
#include <cstring>

#ifdef _MSC_VER
static bool rd_seh(uintptr_t a, void* out, uint32_t n) {
    __try {
        memcpy(out, (const void*)a, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
#else
static bool rd_seh(uintptr_t a, void* out, uint32_t n) {
    if (!a) return false;
    memcpy(out, (const void*)a, n);
    return true;
}
#endif

namespace so2 {

HpArray g_hparray;

static constexpr uint32_t NICK_KLASS = 0x20251780;

// попытка прочитать Il2CppString на addr: возвращает длину и пишет utf16→utf8 в out
static bool read_nick(uintptr_t addr, char* out, uint32_t outsz) {
    uint8_t hdr[0x18];
    if (!rd_seh(addr, hdr, sizeof(hdr))) return false;
    uint32_t kl, len;
    memcpy(&kl, hdr, 4);
    memcpy(&len, hdr + 0x10, 4);
    if (kl != NICK_KLASS || len == 0 || len > 24) return false;
    uint8_t buf[48];
    if (!rd_seh(addr + 0x14, buf, len * 2)) return false;
    // utf16 -> ascii (ники латиницей/цифрами)
    for (uint32_t i = 0; i < len && i < outsz - 1; i++) {
        uint16_t ch = buf[i * 2] | (buf[i * 2 + 1] << 8);
        out[i] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
    }
    out[len < outsz - 1 ? len : outsz - 1] = 0;
    return true;
}

void HpArray::start() {
    if (started_) return;
    mutex_ = new std::mutex();
    started_ = true;
    HANDLE h = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        HpArray* self = (HpArray*)p;
        for (;;) {
            self->tick();
            Sleep(250);   // 4 Гц
        }
        return 0;
    }, this, 0, nullptr);
    thread_ = h;
    LOG("[hpa] запущен");
}

std::vector<HpEntry> HpArray::entries() {
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    return cache_;
}

void HpArray::tick() {
    if (!anchor_) {
        // якорь не задан: тёплый старт из конфига придет снаружи (set_anchor)
        return;
    }
    scan_entries();
}

void HpArray::scan_entries() {
    constexpr uint32_t WIN = 0x8000;
    static uint8_t buf[WIN];
    uintptr_t base = (anchor_ & ~0xFFFFull) - 0x4000;   // окно вокруг якоря
    if (!rd_seh(base, buf, WIN)) {
        std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
        cache_.clear();
        return;
    }
    std::vector<HpEntry> entries;
    // ищем пары: Il2CppString (klass на addr) -> ближайший int32 1..100 в ±0x40
    for (uint32_t off = 0; off + 0x20 <= WIN; off += 4) {
        uint32_t kl;
        memcpy(&kl, buf + off, 4);
        if (kl != NICK_KLASS) continue;
        uint32_t len;
        memcpy(&len, buf + off + 0x10, 4);
        if (len == 0 || len > 24) continue;
        // ник
        char nick[26] = {0};
        bool nick_ok = false;
        if (off + 0x14 + len * 2 <= WIN) {
            for (uint32_t i = 0; i < len && i < 25; i++) {
                uint16_t ch = buf[off + 0x14 + i * 2] | (buf[off + 0x14 + i * 2 + 1] << 8);
                nick[i] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
            }
            nick_ok = true;
        }
        if (!nick_ok) continue;
        // HP: int32 1..100 в окне после/до ника
        HpEntry e;
        e.base = base + off;
        memcpy(e.nick, nick, sizeof(e.nick));
        for (int dir = 1; dir >= -1; dir -= 2) {
            for (int d = 0x18; d <= 0x60; d += 4) {
                int64_t o = (int64_t)off + (int64_t)d * dir;
                if (o < 0 || o + 4 > (int64_t)WIN) continue;
                int32_t v;
                memcpy(&v, buf + o, 4);
                if (v >= 1 && v <= 100) {
                    e.hp = v;
                    // max hp: рядом ещё одно 1..100 (обычно 100)
                    for (int d2 = 4; d2 <= 0x10; d2 += 4) {
                        int32_t m;
                        int64_t o2 = o + d2;
                        if (o2 >= 0 && o2 + 4 <= (int64_t)WIN) {
                            memcpy(&m, buf + o2, 4);
                            if (m >= v && m <= 100) { e.max_hp = m; break; }
                        }
                    }
                    break;
                }
            }
            if (e.hp >= 0) break;
        }
        if (e.hp < 0) continue;
        // позиция: plausible float3 в ±0x300 (уточнит агент 2)
        float bx = 0, by = 0, bz = 0;
        bool got = false;
        for (int64_t o = (int64_t)off - 0x300; o + 12 <= (int64_t)WIN && o < (int64_t)off + 0x300; o += 4) {
            if (o < 0) continue;
            float x, y, z;
            memcpy(&x, buf + o, 4);
            memcpy(&y, buf + o + 4, 4);
            memcpy(&z, buf + o + 8, 4);
            if (x != x || y != y || z != z) continue;
            if (fabsf(x) > 2000 || fabsf(y) > 2000 || fabsf(z) > 2000) continue;
            if (fabsf(x) < 1.f && fabsf(z) < 1.f) continue;
            // не квантованная таблица
            bool frac = fabsf(x - roundf(x)) > 0.05f || fabsf(z - roundf(z)) > 0.05f;
            if (!frac) continue;
            bx = x; by = y; bz = z;
            got = true;
            break;
        }
        e.has_pos = got;
        if (got) { e.x = bx; e.y = by; e.z = bz; }
        entries.push_back(e);
        if (entries.size() >= 16) break;
    }
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    cache_.swap(entries);
}

} // namespace so2
