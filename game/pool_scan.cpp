// pool_scan.cpp — пул-скан живых целей (v30-A)
// Читает окна известных трансформ-пулов, float3 строго на слоте 0 каждого
// stride 0x24, кватернион (слот +0xC) не читается — источник мусора убран.
#include "game/pool_scan.hpp"
#include "core/common.hpp"
#include <cmath>
#include <cstring>
#include <unordered_set>

#ifdef _MSC_VER
static bool rd_seh(uintptr_t a, void* out, uint32_t n) {
    __try {
        memcpy(out, (const void*)a, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
#else
static bool rd_seh(uintptr_t a, void* out, uint32_t n) {
    // не-msvc: через IsBadReadPtr грубо (не используется в проде)
    if (!a) return false;
    memcpy(out, (const void*)a, n);
    return true;
}
#endif

namespace so2 {

PoolScanner g_poolscan;

static bool plausible(float v) {
    return v == v && v > -4000.f && v < 4000.f;
}

void PoolScanner::start() {
    if (started_) return;
    mutex_ = new std::mutex();
    started_ = true;
    stop_ = false;
    HANDLE h = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        ((PoolScanner*)p)->fast_loop();
        return 0;
    }, this, 0, nullptr);
    thread_ = h;
    LOG("[poolscan] запущен");
}

void PoolScanner::stop() { stop_ = true; }

void PoolScanner::on_slow_diff(const std::vector<uintptr_t>& mover_addrs) {
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    constexpr uintptr_t WIN = 0x10000; // 64КБ
    for (uintptr_t a : mover_addrs) {
        uintptr_t base = a & ~(WIN - 1);
        bool found = false;
        for (auto& w : wins_) {
            if (w.base == base) { w.hits++; w.misses = 0; found = true; break; }
        }
        if (!found && wins_.size() < 256) {
            PoolWin w;
            w.base = base;
            wins_.push_back(w);
        }
    }
}

void PoolScanner::set_manual_pools(const std::vector<uintptr_t>& bases,
                                   const std::vector<uint32_t>& sizes) {
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    for (size_t i = 0; i < bases.size() && i < sizes.size(); i++) {
        uintptr_t winbase = bases[i] & ~0xFFFFull;
        uintptr_t end = (bases[i] + sizes[i] + 0xFFFF) & ~0xFFFFull;
        for (uintptr_t b = winbase; b < end && wins_.size() < 256; b += 0x10000) {
            bool exists = false;
            for (auto& w : wins_) if (w.base == b) { exists = true; break; }
            if (!exists) {
                PoolWin w; w.base = b; w.hits = 100; // ручные — живучие
                wins_.push_back(w);
            }
        }
    }
}

void PoolScanner::set_annotations(const std::vector<std::pair<uint32_t, std::pair<int, const char*>>>& ann) {
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    for (auto& [id, hp_nick] : ann) {
        for (auto& t : targets_cache_) {
            if (t.id == id) {
                t.hp = hp_nick.first;
                if (hp_nick.second) {
                    strncpy(t.nick, hp_nick.second, sizeof(t.nick) - 1);
                }
                break;
            }
        }
    }
}

std::vector<LiveTarget> PoolScanner::targets() {
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    return targets_cache_;
}

// один тик: чтение окон, сбор float3, кластеризация, ID-трекинг
void PoolScanner::tick_scan() {
    constexpr uint32_t WIN = 0x10000;
    constexpr uint32_t STRIDE = 0x24;
    static uint8_t buf[WIN];

    std::vector<uintptr_t> win_bases;
    {
        std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
        win_bases.reserve(wins_.size());
        for (auto& w : wins_) win_bases.push_back(w.base);
    }

    // накопитель кластеров: {x,y,z,count}
    struct Cl { float x, y, z; uint32_t n; };
    std::vector<Cl> cls;
    cls.reserve(64);

    for (uintptr_t wb : win_bases) {
        if (!rd_seh(wb, buf, WIN)) continue;
        for (uint32_t off = 0; off + STRIDE <= WIN; off += STRIDE) {
            float x, y, z;
            memcpy(&x, buf + off, 4);
            memcpy(&y, buf + off + 4, 4);
            memcpy(&z, buf + off + 8, 4);
            if (!plausible(x) || !plausible(y) || !plausible(z)) continue;
            if (x == 0.f && y == 0.f && z == 0.f) continue;
            // левая нижняя точка мира: y не выше 120 и не ниже -50
            if (y < -50.f || y > 120.f) continue;
            if (fabsf(x) < 1.5f && fabsf(z) < 1.5f) continue;
            bool merged = false;
            for (auto& c : cls) {
                if (fabsf(c.x - x) < 0.7f && fabsf(c.y - y) < 0.7f && fabsf(c.z - z) < 0.7f) {
                    c.x = (c.x * c.n + x) / (c.n + 1);
                    c.y = (c.y * c.n + y) / (c.n + 1);
                    c.z = (c.z * c.n + z) / (c.n + 1);
                    c.n++;
                    merged = true;
                    break;
                }
            }
            if (!merged && cls.size() < 64) {
                Cl c{ x, y, z, 1 };
                cls.push_back(c);
            }
        }
    }

    // ID-трекинг: матчинг с прошлым снимком (nearest, гейт 2.5м)
    std::vector<LiveTarget> out;
    out.reserve(cls.size());
    std::vector<LiveTarget> prev;
    {
        std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
        prev = targets_cache_;
    }
    for (auto& c : cls) {
        LiveTarget t;
        t.x = c.x; t.y = c.y; t.z = c.z;
        t.mirrors = c.n;
        // найближайший прошлый
        float bestd = 1e9f;
        int bi = -1;
        for (size_t i = 0; i < prev.size(); i++) {
            float d = sqrtf((prev[i].x - c.x) * (prev[i].x - c.x) +
                            (prev[i].y - c.y) * (prev[i].y - c.y) +
                            (prev[i].z - c.z) * (prev[i].z - c.z));
            if (d < bestd) { bestd = d; bi = (int)i; }
        }
        if (bi >= 0 && bestd < 2.5f) {
            t.id = prev[bi].id;
            t.alive_ticks = prev[bi].alive_ticks + 1;
            t.hp = prev[bi].hp;
            t.team = prev[bi].team;
            memcpy(t.nick, prev[bi].nick, sizeof(t.nick));
            float k = 0.5f;   // EMA-сглаживание
            t.x = prev[bi].x + (c.x - prev[bi].x) * k;
            t.y = prev[bi].y + (c.y - prev[bi].y) * k;
            t.z = prev[bi].z + (c.z - prev[bi].z) * k;
            t.vx = c.x - prev[bi].x;
            t.vy = c.y - prev[bi].y;
            t.vz = c.z - prev[bi].z;
            t.is_self = prev[bi].is_self;
        } else {
            static uint32_t next_id = 1;
            t.id = next_id++;
            t.alive_ticks = 1;
        }
        t.conf = t.alive_ticks >= 3 ? 1.f : t.alive_ticks / 3.f;
        out.push_back(t);
    }
    // self = максимум зеркал (гистерезис: прошлый self держится пока жив)
    if (!out.empty()) {
        int self_i = -1;
        for (size_t i = 0; i < out.size(); i++)
            if (out[i].is_self) { self_i = (int)i; break; }
        if (self_i < 0 || out[self_i].alive_ticks <= 1) {
            size_t best = 0;
            for (size_t i = 0; i < out.size(); i++)
                if (out[i].mirrors > out[best].mirrors) best = i;
            for (auto& t : out) t.is_self = false;
            out[best].is_self = true;
        }
    }
    {
        std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
        targets_cache_.swap(out);
    }
}

void PoolScanner::fast_loop() {
    while (!stop_) {
        DWORD t0 = GetTickCount();
        tick_scan();
        tick_++;
        last_ms_ = GetTickCount() - t0;
        Sleep(33);   // ~30 Гц
    }
    LOG("[poolscan] остановлен");
}

} // namespace so2
