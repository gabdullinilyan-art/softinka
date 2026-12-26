// entity_tracker.cpp — data-only трекер живых позиций.
// Идея: позиция игрока (и её зеркала) меняется каждый кадр. Проход
// считает чек-суммы всех читаемых страниц; для изменившихся страниц ищет
// float3-кандидаты и ведёт их историю: кто меняется N проходов подряд —
// живая позиция. Зеркала одной позиции группируются по близости значений.
#include "game/entity_tracker.hpp"
#include "visuals/camera/camera_projection.hpp"
#include "core/common.hpp"
#include "core/scanner.hpp"
#include "game/entity_finder.hpp"
#include "game/nerest_engine.hpp"
#include <windows.h>
#include <cstring>
#include <unordered_map>
#include <mutex>
#include <cmath>
#include <algorithm>

namespace so2 {

EntityTracker g_tracker;

#ifdef _MSC_VER
// копия страницы под SEH: страницы гостя декоммитятся VM на лету.
// memcpy (не побайтовый цикл): векторизуется, GB/s вместо MB/s.
static bool read_page_seh(uintptr_t base, uint8_t* out, uint32_t len) {
    __try {
        memcpy(out, (const void*)base, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
#else
static bool read_page_seh(uintptr_t base, uint8_t* out, uint32_t len) {
    if (!ptr_readable((void*)base, len)) return false;
    memcpy(out, (void*)base, len);
    return true;
}
#endif

static inline uint64_t mix64(uint64_t h) {
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33; return h;
}

// пословный хеш страницы: ~8x быстрее побайтового FNV
static inline uint64_t page_hash(const uint8_t* d) {
    uint64_t h = 1469598103934665603ULL;
    for (uint32_t i = 0; i < 0x1000; i += 8) {
        uint64_t v;
        memcpy(&v, d + i, 8);
        h = mix64(h ^ v);
    }
    return h;
}

static inline bool plausible(float f) {
    if (!(f == f)) return false;              // NaN
    if (f > 3000.f || f < -3000.f) return false;
    if (f != 0.f && (f > -0.001f && f < 0.001f)) return false; // мусор/бесконечная точность
    return true;
}

void EntityTracker::start() {
    if (started_) return;
    if (!mutex_) mutex_ = new std::mutex();
    started_ = true;
    stop_ = false;
    // Nerest supplies player positions and renderer owns VP discovery. The
    // legacy all-RAM float3 scan duplicated both and blocked render snapshots
    // while merging candidates. Keep the API initialized without scan threads.
}

void EntityTracker::stop() {
    stop_ = true;
    if (mutex_) {
        std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
        vp_addr_ = 0;
        vp_valid_ = false;
        vp_dir_valid_ = false;
    }
    started_ = false;
}

void EntityTracker::thread_fn() {
    LOG("[tracker] поток запущен");
    // прогреваем один проход без Sleep, дальше цикл
    // g_stop: зомби-трекеры старых поколений гаснут при выходе новой копии
    while (!stop_ && !nerest::g_stop) {
        DWORD t0 = GetTickCount();
        uint32_t changed = scan_pass();
        refresh_movers();   // здесь мьютекс свободен — обновляем movers_ для fast_loop
        last_pass_ms_ = GetTickCount() - t0;
        last_changed_pages_ = changed;
        pass_count_++;
        if (pass_count_ <= 3 || (pass_count_ % 20) == 0)
            LOG("[tracker] проход %u: страниц изменилось=%u трекается=%u (%u мс)",
                pass_count_, changed, tracked_count(), last_pass_ms_);
        // обход по оффсетам дампа отключён: рантайм тегированный, морфологии ake в памяти нет
        // if (pass_count_ % 6 == 0)
        //     g_finder.resolve(groups());
        for (int i = 0; i < 14 && !stop_; i++) Sleep(50); // ~700 мс между проходами
    }
    LOG("[tracker] поток остановлен");
}

// Full eye position disambiguates matrices sharing the same camera plane.
static const nerest::Player* camera_player(const camera_projection::CameraFrame& camera,
                                          const std::vector<nerest::Player>& players,
                                          float& error) {
    error = INFINITY;
    const auto owner = nerest::g_engine.effective_owner();
    const float setback = nerest::g_engine.camera_setback();
    const nerest::Player* known = nullptr;
    for (const auto& p : players) if (p.local) { known = &p; break; }
    if (!known && owner)
        for (const auto& p : players) if (p.owner == owner) { known = &p; break; }
    auto matches = [&](const nerest::Player& p) {
        return p.alive && p.hp > 0 && p.owner > 0 && p.owner < 64 &&
            camera_projection::matches_local(camera, {p.x, p.y, p.z}, setback);
    };
    if (known) {
        if (!matches(*known)) return nullptr;
        error = camera_projection::local_eye_error(camera, {known->x, known->y, known->z}, setback);
        return known;
    }
    if (owner) return nullptr; // Missing known player is not permission to change identity.
    const nerest::Player* unique = nullptr;
    for (const auto& p : players) {
        if (!matches(p)) continue;
        if (unique) return nullptr;
        unique = &p;
    }
    if (unique)
        error = camera_projection::local_eye_error(camera, {unique->x, unique->y, unique->z}, setback);
    return unique;
}

uint32_t EntityTracker::scan_pass() {
    static std::unordered_map<uintptr_t, uint64_t> prev_hash;
    // после потери VP все страницы снова «первый раз»: пересобираем кандидатов
    // со всей памяти (статичная камера не даёт диффа страницы)
    if (vp_rescan_all_) { prev_hash.clear(); vp_rescan_all_ = false; }
    uint8_t page[0x1000];
    uint32_t changed_pages = 0;
    std::vector<TrackedPoint> snapshot;
    struct VPCandEntry { uintptr_t addr; float m[16]; };
    std::vector<VPCandEntry> vp_snapshot;

    for (auto& r : scan_regions()) {
        if (r.protect & (PAGE_NOACCESS | PAGE_GUARD)) continue;
        DWORD p = r.protect & 0xFF;
        // позиции живут в записываемой памяти гостя
        if (p != PAGE_READWRITE && p != PAGE_WRITECOPY &&
            p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY)
            continue;
        if (r.size < 0x1000) continue;
        for (uintptr_t off = 0; off + 0x1000 <= r.size; off += 0x1000) {
            uintptr_t base = r.base + off;
            if (!read_page_seh(base, page, 0x1000)) continue;
            uint64_t h = page_hash(page);
            auto it = prev_hash.find(base);
            if (it != prev_hash.end() && it->second == h) continue; // не изменилась
            bool first = (it == prev_hash.end());
            prev_hash[base] = h;
            if (!first) {
                changed_pages++;

                // страница изменилась: собрать float3-кандидаты (4-байт выравнивание)
                for (uint32_t o = 0; o + 12 <= 0x1000; o += 4) {
                    float x, y, z;
                    memcpy(&x, page + o, 4); memcpy(&y, page + o + 4, 4); memcpy(&z, page + o + 8, 4);
                    if (!plausible(x) || !plausible(y) || !plausible(z)) continue;
                    if (x == 0.f && y == 0.f && z == 0.f) continue;
                    TrackedPoint tp;
                    tp.addr = base + o; tp.x = x; tp.y = y; tp.z = z;
                    snapshot.push_back(tp);
                }
            }

            // кандидаты VP-матрицы: собираем И ПРИ ПЕРВОМ взгляде на страницу —
            // статичная камера (стоим) не меняет страницу, диффа не будет никогда;
            // 16 конечных float, не-единичная 3x3,
            // нижняя строка (row-major m[12..15]) почти нулевая кроме m[15]~1,
            // либо (column-major) правая колонка похожа на перспективу
            for (uint32_t o = 0; o + 64 <= 0x1000; o += 4) {
                float m[16];
                bool bad = false;
                for (int i = 0; i < 16; i++) {
                    memcpy(&m[i], page + o + i * 4, 4);
                    if (m[i] != m[i] || m[i] > 10000.f || m[i] < -10000.f) { bad = true; break; }
                }
                if (bad) continue;
                camera_projection::CameraFrame camera;
                if (!camera_projection::inspect(m, camera)) continue;
                VPCandEntry e;
                e.addr = base + o;
                memcpy(e.m, m, sizeof(float) * 16);
                vp_snapshot.push_back(e);
                if (vp_snapshot.size() > 20000) break;
            }
        }
    }

    // сопоставить кандидатов с трекаемыми (по адресу)
    std::sort(snapshot.begin(), snapshot.end(),
              [](const TrackedPoint& a, const TrackedPoint& b) { return a.addr < b.addr; });

    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    // обновить существующие / добавить новые
    static std::vector<TrackedPoint> next;
    next.clear();
    size_t si = 0;
    for (auto& t : tracked_) {
        while (si < snapshot.size() && snapshot[si].addr < t.addr) si++;
        if (si < snapshot.size() && snapshot[si].addr == t.addr) {
            TrackedPoint nt = t;
            nt.age++;
            if (nt.x != snapshot[si].x || nt.y != snapshot[si].y || nt.z != snapshot[si].z) {
                float d = sqrtf((snapshot[si].x - nt.x) * (snapshot[si].x - nt.x) +
                                (snapshot[si].y - nt.y) * (snapshot[si].y - nt.y) +
                                (snapshot[si].z - nt.z) * (snapshot[si].z - nt.z));
                nt.x = snapshot[si].x; nt.y = snapshot[si].y; nt.z = snapshot[si].z;
                if (d > 0.02f && d < 200.f) { nt.hits++; nt.misses = 0; nt.dsum += d; nt.dcnt++;
                    if (!nt.yinit) { nt.ylo = nt.y; nt.yhi = nt.y; nt.yinit = true; }
                    if (nt.y < nt.ylo) nt.ylo = nt.y;
                    if (nt.y > nt.yhi) nt.yhi = nt.y;
                }
                else { nt.misses++; if (nt.misses > 8) nt.hits /= 2; }
            } else {
                nt.misses++;
                if (nt.misses > 24) continue; // застыл надолго — забыть
            }
            if (nt.hits >= 2 || nt.age < 3) next.push_back(nt);
            // возраст <3 держим: вдруг со следующего прохода побежит
        }
        // адрес исчез из изменившихся страниц — не трогаем: значение могло
        // просто не измениться за проход;hits уже учитывает это через misses
        else {
            t.age++; t.misses++;
            if (t.misses <= 24) next.push_back(t);
        }
    }
    // новые адреса
    for (auto& s : snapshot) {
        // snapshot отсортирован; вставка только если адреса нет в next (грубая проверка через бинарный)
        auto it = std::lower_bound(next.begin(), next.end(), s.addr,
            [](const TrackedPoint& a, uintptr_t v) { return a.addr < v; });
        if (it != next.end() && it->addr == s.addr) continue;
        if (next.size() > 120000) break;
        s.age = 1; s.hits = 0; s.misses = 0;
        next.insert(it, s);
    }
    tracked_.swap(next);

    // Merge by address, then confirm from current RAM even when a page did not
    // change. A stationary camera must not require mouse movement to be found.
    std::sort(vp_cands_.begin(), vp_cands_.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& e : vp_snapshot) {
        auto it = std::lower_bound(vp_cands_.begin(), vp_cands_.end(), e.addr,
            [](const auto& candidate, uintptr_t addr) { return candidate.first < addr; });
        if (it != vp_cands_.end() && it->first == e.addr) continue;
        if (vp_cands_.size() >= 800) break;
        VPCand candidate{};
        memcpy(candidate.m, e.m, sizeof(candidate.m));
        vp_cands_.insert(it, {e.addr, candidate});
    }
    vp_cands_.erase(std::remove_if(vp_cands_.begin(), vp_cands_.end(),
        [](auto& candidate) {
            camera_projection::CameraFrame camera;
            if (!read_page_seh(candidate.first, reinterpret_cast<uint8_t*>(candidate.second.m), 64) ||
                !camera_projection::inspect(candidate.second.m, camera)) return true;
            if (candidate.second.hits < 1000000) ++candidate.second.hits;
            return false;
        }), vp_cands_.end());

    if (!vp_addr_ && !vp_cands_.empty()) {
        const auto players = nerest::cached_players();
        const VPCand* best = nullptr;
        const nerest::Player* matched = nullptr;
        uintptr_t address = 0;
        float best_error = INFINITY;
        for (const auto& candidate : vp_cands_) {
            if (candidate.second.hits < 2) continue;
            camera_projection::CameraFrame camera;
            if (!camera_projection::inspect(candidate.second.m, camera)) continue;
            float error;
            const auto* player = camera_player(camera, players, error);
            if (!player || error >= best_error) continue;
            best = &candidate.second;
            matched = player;
            best_error = error;
            address = candidate.first;
        }
        if (best) {
            vp_addr_ = address;
            vp_bad_ = 0;
            if (refresh_vp_locked()) {
                // Never replace an authoritative owner with a camera guess.
                if (!nerest::g_engine.effective_owner() && matched && !matched->local)
                    nerest::g_engine.set_identity_hint(matched->owner, matched->ake_ptr);
                LOG("[tracker] VP locked: addr=0x%llX eye_error=%.2f owner=%u",
                    (unsigned long long)address, best_error, matched ? matched->owner : 0u);
            }
        }
    }
    return changed_pages;   // refresh_movers() в thread_fn: здесь мьютекс занят lock_guard'ом выше
}

bool EntityTracker::refresh_vp_locked() {
    float current[16];
    camera_projection::CameraFrame camera;
    float error;
    const bool valid = vp_addr_ &&
        read_page_seh(vp_addr_, reinterpret_cast<uint8_t*>(current), sizeof(current)) &&
        camera_projection::inspect(current, camera) &&
        camera_player(camera, nerest::cached_players(), error);
    vp_valid_ = valid;
    vp_dir_valid_ = valid;
    if (!valid) {
        if (vp_addr_ && ++vp_bad_ >= 8) {
            vp_addr_ = 0;
            vp_bad_ = 0;
            vp_rescan_all_ = true;
        }
        return false;
    }
    vp_bad_ = 0;
    memcpy(vp_, current, sizeof(current));
    vp_yaw_cache_ = fmodf(atan2f(camera.forward.x, camera.forward.z) * 57.29578f + 360.f, 360.f);
    vp_pitch_cache_ = asinf(std::clamp(camera.forward.y, -1.f, 1.f)) * 57.29578f;
    return true;
}

bool EntityTracker::vp(float out16[16]) {
    if (!mutex_ || !out16) return false;
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    if (!refresh_vp_locked()) return false;
    memcpy(out16, vp_, sizeof(float) * 16);
    return true;
}

std::vector<MirrorGroup> EntityTracker::groups() {
    if (!mutex_) return {};
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    return groups_cache_;   // быстрый контур поддерживает кеш ~8 Гц
}

// фильтр «похоже на игрока»: гладкие дельты, значимые X и Z, живой Y
bool EntityTracker::mover_filter(const TrackedPoint& t, float& avg_out) const {
    if (t.hits < 4 || t.dcnt < 4) return false;
    float avg = t.dsum / t.dcnt;
    // бег: до ~20 юнитов за проход (спринт между проходами)
    if (avg < 0.02f || avg > 20.f) return false;
    // ОБА X и Z значимы (убивает осевые таблицы (0,0,z)/(x,y,0.0))
    if (fabsf(t.x) < 1.5f || fabsf(t.z) < 1.5f) return false;
    // Y менялся за жизнь точки (прыжки/рельеф) ИЛИ персонаж стоит выше пола
    if (t.yinit && (t.yhi - t.ylo) < 0.15f && fabsf(t.y) < 1.0f) return false;
    avg_out = avg;
    return true;
}

// пересборка кеша групп из текущих позиций movers_ (вызов под мьютексом)
void EntityTracker::rebuild_cache() {
    std::vector<MirrorGroup> out;
    for (auto& t : movers_) {
        if (fabsf(t.x) > 10000.f || fabsf(t.y) > 10000.f || fabsf(t.z) > 10000.f) continue;
        if (t.x != t.x || t.y != t.y || t.z != t.z) continue;
        float avg = t.dcnt ? t.dsum / t.dcnt : 0.f;
        bool merged = false;
        for (auto& g : out) {
            if (fabsf(g.x - t.x) < 0.7f && fabsf(g.y - t.y) < 0.7f && fabsf(g.z - t.z) < 0.7f) {
                size_t n = g.addrs.size();
                g.x = (g.x * n + t.x) / (n + 1);
                g.y = (g.y * n + t.y) / (n + 1);
                g.z = (g.z * n + t.z) / (n + 1);
                g.addrs.push_back(t.addr);
                merged = true;
                break;
            }
        }
        if (!merged && out.size() < 64) {
            MirrorGroup g;
            g.x = t.x; g.y = t.y; g.z = t.z;
            g.avg_delta = avg;
            g.addrs.push_back(t.addr);
            out.push_back(g);
        }
    }
    // self = самая зеркалируемая
    if (!out.empty()) {
        size_t best = 0;
        for (size_t i = 0; i < out.size(); i++)
            if (out[i].addrs.size() > out[best].addrs.size()) best = i;
        out[best].is_self = true;
    }
    // HP: int32 1..100 в окне +0x1F0..+0x218 от float3
    for (auto& g : out) {
        g.hp = -1;
        uint8_t win[0x28];
        if (!read_page_seh(g.addrs[0] + 0x1F0, win, sizeof(win))) continue;
        for (uint32_t o = 0; o + 4 <= sizeof(win); o += 4) {
            int32_t v;
            memcpy(&v, win + o, 4);
            if (v >= 1 && v <= 100) { g.hp = v; break; }
        }
    }
    groups_cache_.swap(out);
}

// медленный проход обновляет список mover-адресов для быстрого контура
void EntityTracker::refresh_movers() {
    std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
    std::vector<TrackedPoint> mv;
    mv.reserve(512);
    for (auto& t : tracked_) {
        float avg;
        if (!mover_filter(t, avg)) continue;
        mv.push_back(t);
        if (mv.size() >= 512) break;
    }
    movers_.swap(mv);
    rebuild_cache();
}

// быстрый контур ~8 Гц: перечитываем только известные mover-адреса и VP
void EntityTracker::fast_loop() {
    LOG("[tracker] быстрый контур запущен");
    std::vector<uintptr_t> addrs;
    while (!stop_ && !nerest::g_stop) {
        Sleep(66);
        {
            std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
            addrs.clear();
            for (auto& m : movers_) addrs.push_back(m.addr);
        }
        // свежие позиции
        std::vector<TrackedPoint> fresh(addrs.size());
        for (size_t i = 0; i < addrs.size(); i++) {
            fresh[i].addr = addrs[i];
            read_page_seh(addrs[i], (uint8_t*)&fresh[i].x, 12);
        }
        {
            std::lock_guard<std::mutex> lk(*(std::mutex*)mutex_);
            // Camera refresh is independent of mover discovery and never leaves
            // a stale matrix marked usable after a failed read or local match.
            refresh_vp_locked();
            // обновляем позиции movers_ (сохраняя статы)
            size_t fi = 0;
            for (auto& t : movers_) {
                while (fi < fresh.size() && fresh[fi].addr < t.addr) fi++;
                if (fi < fresh.size() && fresh[fi].addr == t.addr) {
                    float d = sqrtf((fresh[fi].x - t.x) * (fresh[fi].x - t.x) +
                                    (fresh[fi].y - t.y) * (fresh[fi].y - t.y) +
                                    (fresh[fi].z - t.z) * (fresh[fi].z - t.z));
                    if (d < 200.f) {
                        t.x = fresh[fi].x; t.y = fresh[fi].y; t.z = fresh[fi].z;
                    }
                }
            }
            rebuild_cache();
        }
    }
    LOG("[tracker] быстрый контур остановлен");
}

} // namespace so2
