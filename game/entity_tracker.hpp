// entity_tracker.hpp — data-only трекер позиций: дифф по чек-суммам страниц,
// меняющиеся float3 группируются в «зеркала» одной позиции.
// Не зависит от дампа/вызовов il2cpp — работает и под ARM-трансляцией.
#pragma once
#include <cstdint>
#include <vector>
#include <string>

namespace so2 {

struct TrackedPoint {
    uintptr_t addr = 0;
    float x = 0, y = 0, z = 0;
    uint32_t hits = 0;      // сколько проходов подряд значение менялось
    uint32_t misses = 0;    // проходов без изменения
    uint32_t age = 0;       // всего проходов
    float dsum = 0.f;       // сумма дельт изменений значения
    uint32_t dcnt = 0;      // сколько изменений (для avg-дельты)
    float ylo = 0.f;        // диапазон Y за жизнь точки
    float yhi = 0.f;
    bool yinit = false;
};

struct MirrorGroup {
    float x = 0, y = 0, z = 0;
    std::vector<uintptr_t> addrs;
    bool is_self = false;
    int hp = -1;      // 0..100 из нативной entity-структуры, -1 = не прочитано
    float avg_delta = 0.f;  // средняя дельта за проход (гладкость движения)
};

class EntityTracker {
public:
    // Passive compatibility API. Nerest owns entities; renderer owns VP scans.
    void start();
    void stop();

    // снимок для рендера (копия под мьютексом)
    std::vector<MirrorGroup> groups();
    // VP-матрица (16 float, column-major; пустая если не найдена)
    bool vp(float out16[16]);
    // адрес залоченной матрицы в ХОСТ-памяти (для RCS-потока, memcpy-чтение)
    uintptr_t vp_address() const { return vp_valid_ ? vp_addr_ : 0; }
    // НАПРАВЛЕНИЕ КАМЕРЫ из VP (кэш — живёт даже когда VP разлочена):
    // вперёд-вектор (m3,m7,m11) → yaw/pitch. Обновляется только когда
    // матрица валидна. Этого достаточно для проекции.
    float cached_yaw() const { return vp_yaw_cache_; }
    float cached_pitch() const { return vp_pitch_cache_; }
    bool has_direction() const { return vp_dir_valid_; }
    bool ready() const { return started_ && pass_count_ > 1; }
    uint32_t passes() const { return pass_count_; }
    uint32_t last_pass_ms() const { return last_pass_ms_; }
    uint32_t tracked_count() const { return (uint32_t)tracked_.size(); }
    uint32_t changed_pages() const { return last_changed_pages_; }

private:
    void thread_fn();
    void fast_loop();
    bool refresh_vp_locked();
    uint32_t scan_pass();
    void refresh_movers();
    bool mover_filter(const TrackedPoint& t, float& avg_out) const;
    void rebuild_cache();

    volatile bool started_ = false;
    volatile bool stop_ = false;

    std::vector<TrackedPoint> tracked_;
    // быстрый контур: проверенные мover-адреса + кеш групп для рендера
    std::vector<TrackedPoint> movers_;
    std::vector<MirrorGroup> groups_cache_;
    uintptr_t vp_addr_ = 0;
    // кандидаты VP: addr -> {hits, m[16]}
    struct VPCand { uint32_t hits = 0; float m[16]; };
    std::vector<std::pair<uintptr_t, VPCand>> vp_cands_;
    float vp_[16];
    bool vp_valid_ = false;
    // кэш направления камеры (градусы): переживает разлоку VP
    float vp_yaw_cache_ = 0.f;
    float vp_pitch_cache_ = 0.f;
    bool vp_dir_valid_ = false;
    uint32_t vp_bad_ = 0;        // подряд тиков fast_loop без камеры на сущности
    volatile bool vp_rescan_all_ = false;  // анлок: следующий проход — полный пересбор VP
    uint32_t pass_count_ = 0;
    uint32_t last_pass_ms_ = 0;
    uint32_t last_changed_pages_ = 0;
    void* mutex_ = nullptr; // CRITICAL_SECTION*
};

extern EntityTracker g_tracker;

} // namespace so2
