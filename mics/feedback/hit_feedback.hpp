// hit_feedback.hpp — host ImGui визуалы и звук по событиям локального игрока:
//   * число урона и частицы в проекции точки попадания;
//   * центрированный градиентный hit log с именем, частью тела и уроном;
//   * настраиваемые 2D/3D bullet tracers по SHOT/impact событиям;
//   * звуки попадания / килла из встроенного набора (PCM в памяти, PlaySound).
#pragma once
#include <cstdint>

namespace so2 {
class GameData;
namespace hit_feedback {

struct Status {
    uint64_t queued_tracers = 0;
    uint64_t queued_markers = 0;
    uint64_t queued_logs = 0;
    uint64_t dropped_visuals = 0;
    uint64_t rendered_frames = 0;
    uint32_t active_tracers = 0;
    uint32_t active_markers = 0;
    uint32_t active_logs = 0;
};

// Event processing and sound run independently of GL rendering.
void start();
void stop();
// Called on the ImGui render thread after NewFrame; owns all visual state.
void draw(GameData& gd);
// тестовый звук из меню (true = килл-вариант)
void test_sound(bool kill);
Status status();

} // namespace hit_feedback
} // namespace so2
