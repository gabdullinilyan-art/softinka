#pragma once
// pool_scan.hpp — пул-скан живых целей: чтение известных регионов трансформ-зеркал
// по stride 0x24 (только float3-слот, кватернион игнорируется), кластеризация
// по близости, ID-трекинг между тиками. Заменяет поадресный трекинг для врагов.
#include <cstdint>
#include <string>
#include <vector>
#include <mutex>

namespace so2 {

struct LiveTarget {
    float x = 0, y = 0, z = 0;
    float vx = 0, vy = 0, vz = 0;     // скорость EMA (м/тик)
    uint32_t mirrors = 0;             // размер кластера
    bool is_self = false;
    int hp = -1;                      // из HpArray (матчинг снаружи)
    int team = -1;
    char nick[26] = {0};
    uint32_t id = 0;                  // стабильный ID
    uint32_t alive_ticks = 0;
    float conf = 0.f;
};

class PoolScanner {
public:
    void start();
    void stop();
    // медленный проход трекера докладывает адреса движущихся float3 —
    // вокруг них открываются окна сканирования
    void on_slow_diff(const std::vector<uintptr_t>& mover_addrs);
    // ручные пулы из конфига (тёплый старт): строки "base:size,base:size"
    void set_manual_pools(const std::vector<uintptr_t>& bases, const std::vector<uint32_t>& sizes);
    std::vector<LiveTarget> targets();     // копия под мьютексом
    bool ready() const { return started_ && !targets_cache_.empty(); }
    // диагностика
    uint32_t pools() const { return (uint32_t)wins_.size(); }
    uint32_t ticks() const { return tick_; }
    uint32_t last_tick_ms() const { return last_ms_; }

    // напрямую заполнить HP/ник (после матчинга снаружи)
    void set_annotations(const std::vector<std::pair<uint32_t, std::pair<int, const char*>>>& ann);

private:
    void fast_loop();
    void tick_scan();

    struct PoolWin {
        uintptr_t base = 0;        // выровнено на 64КБ
        uint32_t hits = 1;
        uint32_t misses = 0;
    };
    std::vector<PoolWin> wins_;

    volatile bool started_ = false;
    volatile bool stop_ = false;
    void* thread_ = nullptr;
    void* mutex_ = nullptr;
    std::vector<LiveTarget> targets_cache_;
    uint32_t tick_ = 0;
    uint32_t last_ms_ = 0;
};

extern PoolScanner g_poolscan;

} // namespace so2
