// renderer.hpp — общий каркас рендера оверлея
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstddef>
#include "game/unity_types.hpp"

namespace so2 {

enum class SceneVisibility : unsigned char { unknown, visible, invisible };

// Вызывается из хука свопа каждый кадр ПОСЛЕ ImGui::NewFrame:
// обновляет данные игры, рисует оверлей, крутит аимбот.
void overlay_frame();
bool render_window_focused();
SceneVisibility scene_visibility(const float* view_projection, const Vector3* points,
                                std::size_t count, float screen_width, float screen_height);
bool scene_depth_available();
// Completed scene's GPU VP, at most 80 ms old; may include an RT Y flip.
// False clears output. The caller must validate pose against its current view.
bool scene_camera_matrix(float out[16]);
// Driver hooks record the scene's shader camera and depth state; full depth
// clears publish a completed image. Unknown/stale images never imply visibility.
void scene_depth_note_draw();
void scene_depth_before_fbo_change(unsigned target, unsigned new_fbo);
void scene_depth_before_clear(unsigned mask, const float* clear_value = nullptr);
// Debug console queues changes; only the render thread mutates UI config.
void render_debug_request(int mode);

//true когда ImGui инициализирован (после первого успешного кадра)
extern bool g_imgui_ready;

// живая view-projection матрица из GL-потока игры (хук glUniformMatrix4fv):
// кадровой свежести, без сканов памяти. g_vp_live_ms — возраст; g_vp_seq —
// seqlock (нечёт = запись идёт, копию делать нельзя)
extern volatile long g_vp_seq;
extern float g_vp_live[16];
extern volatile uint64_t g_vp_live_ms;
extern volatile long g_vp_um4_seen;   // сколько юниформ-вызовов прошли фильтр
extern volatile long g_vp_um4_total;  // сколько вообще было (UBO-детект)

// ввод: подкласс WndProc (true = событие съедено менюшкой)
extern "C" bool imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// установка хуков (возвращает true если какой-то путь активен)
bool install_gl_hook();     // wglSwapBuffers (графика BlueStacks = OpenGL)
bool unhook_gl_overlay();   // снять хук (смена поколения DLL)
bool install_dxgi_hook();   // IDXGISwapChain::Present (графика = DirectX)

} // namespace so2
