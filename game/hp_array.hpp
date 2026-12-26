#pragma once
// hp_array.hpp — массив entity-структур игроков: HP int32 + ник (Il2CppString)
// + позиция float3 в той же структуре. Якорь — валидированная ячейка HP врага
// (сегодня 0x2211A3E88E0); плывёт по сессиям — rediscover по сигнатуре.
#include <cstdint>
#include <vector>
#include <mutex>

namespace so2 {

struct HpEntry {
    uintptr_t base = 0;     // адрес структуры
    int hp = -1;
    int max_hp = -1;
    char nick[26] = {0};
    float x = 0, y = 0, z = 0;
    bool has_pos = false;
};

class HpArray {
public:
    void start();
    void set_anchor(uintptr_t a) { anchor_ = a; }
    uintptr_t anchor() const { return anchor_; }
    void tick();                          // 2-5 Гц: обход + чтение
    std::vector<HpEntry> entries();
    bool ready() const { return started_ && !cache_.empty(); }
    uint32_t count() const { return (uint32_t)cache_.size(); }

private:
    void scan_entries();
    volatile bool started_ = false;
    void* thread_ = nullptr;
    void* mutex_ = nullptr;
    uintptr_t anchor_ = 0;
    std::vector<HpEntry> cache_;
};

extern HpArray g_hparray;

} // namespace so2
