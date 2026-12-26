#include "visuals/render/renderer.hpp"
#include "visuals/chams/unity_chams.hpp"
#include "visuals/world/sky_color.hpp"
#include "visuals/ui/plutonium_ui.hpp"
#include "visuals/ui/skeet_background.hpp"
#include "visuals/render/scene_depth.hpp"
#include "game/game_data.hpp"
#include "features/features.hpp"
#include "core/common.hpp"
#include "game/nerest_engine.hpp"   // g_stop (поколения копий DLL)
#include "visuals/camera/camera_projection.hpp"

#include <cstring>
#include <intrin.h>
#include <thread>
#include <atomic>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <GL/gl.h>

#include "imgui.h"
#include <cfloat>
#include "imgui_impl_win32.h"
#include "imgui_impl_opengl3.h"
#include "MinHook.h"
#ifdef SO2_DX_BACKEND
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include "imgui_impl_dx11.h"
#endif

// imgui 1.91: декларация вынесена в #if 0 — форвард на глобальном скоупе
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace so2 {

bool g_imgui_ready = false;
static WNDPROC g_orig_wndproc = nullptr;
static WNDPROC g_orig_wndproc_parent = nullptr;
static HWND g_hook_hwnd = nullptr;

#ifdef SO2_DX_BACKEND
void dx_release_rtv(); // освобождает render target при ресайзе
#else
inline void dx_release_rtv() {}
#endif

// ---------------- общий кадр ----------------

// Ввод по опросу: клики в окне BlueStacks уходят в Qt/другого ребёнка, а не
// в окно рендера, чей WndProc мы подсанкционировали — сообщений мыши ImGui
// не видит. Читаем состояние кнопок и позицию курсора напрямую каждый кадр.
static void input_poll_mouse() {
    if (!g_imgui_ready) return;

    // INSERT по опросу: физическая клавиша не зависит от фокуса окна
    // (Qt-дети перехватывают сообщения — WndProc-путь не срабатывает)
    static bool ins_state = false;
    bool ins = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
    if (ins && !ins_state) g_menu_open = !g_menu_open;
    ins_state = ins;

    if (!g_menu_open) return;
    ImGuiIO& io = ImGui::GetIO();

    POINT pt;
    HWND hwnd = g_hook_hwnd;
    if (!hwnd) return;
    if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (pt.x >= 0 && pt.y >= 0 && pt.x < rc.right && pt.y < rc.bottom)
            io.AddMousePosEvent((float)pt.x, (float)pt.y);
        else
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX); // курсор вне окна
    }

    static bool btn[3] = { false, false, false };
    const int vk[3] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
    for (int i = 0; i < 3; i++) {
        bool cur = (GetAsyncKeyState(vk[i]) & 0x8000) != 0;
        if (cur != btn[i]) {
            io.AddMouseButtonEvent(i, cur);
            btn[i] = cur;
        }
    }
}

static int ov_exc_filter(DWORD code, EXCEPTION_POINTERS* ep);   // ниже, у gl_swap_body

bool render_window_focused() {
    const HWND foreground = GetForegroundWindow();
    return foreground && g_hook_hwnd &&
        GetAncestor(foreground, GA_ROOT) == GetAncestor(g_hook_hwnd, GA_ROOT);
}

static std::atomic<int> render_debug_mode{-1};
void render_debug_request(int mode) { render_debug_mode.store(mode); }

void overlay_frame() {
    const int debug_mode=render_debug_mode.exchange(-1);
    if (debug_mode>=0) {
        g_cfg.chams=(debug_mode&1)!=0;
        g_cfg.esp_visibility_check=(debug_mode&2)!=0;
        LOG("[render-debug] chams=%d visibility=%d", (int)g_cfg.chams,(int)g_cfg.esp_visibility_check);
    }
    ImGuiIO& io = ImGui::GetIO();

    // биссект AV: каждый блок гасится отдельно, тег в коде исключения
#define OV_TRY(tag, expr) \
    __try { expr; } \
    __except (ov_exc_filter((DWORD)0xEAD0000 | (tag), GetExceptionInformation())) {}

    OV_TRY(1, input_poll_mouse())

    // v30 (D18/D21): размер хоста ВСЕГДА из DisplaySize (data-only не знает guest res)
    const GameSnap& s = g_game.snap();
    g_host_w = io.DisplaySize.x;
    g_host_h = io.DisplaySize.y;
    if (s.guest_w > 1 && s.guest_h > 1) {
        g_scale_x = io.DisplaySize.x / s.guest_w;
        g_scale_y = io.DisplaySize.y / s.guest_h;
    } else {
        g_scale_x = g_scale_y = 1.f;
    }

    // Aim and auto-fire consume the independent nerest snapshot.  Run them
    // before the unrelated GameData scan, whose full pass can stall a frame.
    OV_TRY(4, aimbot_tick(g_game))

    // тик данных (матрицы каждый кадр, сущности по таймеру)
    static uint64_t last = 0;
    uint64_t now = GetTickCount64();
    if (now - last > 8) { // ~120 Гц максимум
        last = now;
        OV_TRY(3, g_game.tick())
    }

    OV_TRY(5, draw_overlay(g_game))
#undef OV_TRY
}

// ---------------- ввод ----------------
extern "C" bool imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_imgui_ready) return false;
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp))
        return true;
    if (!g_menu_open) return false;
    // пока меню открыто — не пускаем клинки/колёсико в игру
    switch (msg) {
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
    case WM_KEYDOWN: case WM_KEYUP:
        return true;
    }
    return false;
}

static LRESULT CALLBACK hk_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC orig = (hwnd == g_hook_hwnd) ? g_orig_wndproc : g_orig_wndproc_parent;
    if (msg == WM_KEYDOWN && wp == (WPARAM)g_cfg.menu_key) {
        g_menu_open = !g_menu_open;
        return 0;
    }
#ifdef SO2_DX_BACKEND
    // пересоздаём RTV при ресайзе окна BlueStacks
    if (msg == WM_SIZE && wp != SIZE_MINIMIZED) dx_release_rtv();
#endif
    if (imgui_wndproc(hwnd, msg, wp, lp)) return 0;
    return CallWindowProcW(orig, hwnd, msg, wp, lp);
}

bool subclass_window(HWND hwnd) {
    if (!hwnd || hwnd == g_hook_hwnd) return g_hook_hwnd != nullptr;
    if (g_orig_wndproc) return true;
    g_orig_wndproc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)hk_wndproc);
    if (g_orig_wndproc) {
        g_hook_hwnd = hwnd;
        LOG("[render] WndProc подклассирован: hwnd=%p", (void*)hwnd);
        // фокус и клинки живут в Qt-топе — подсанкционируем и его
        HWND parent = GetAncestor(hwnd, GA_ROOT);
        if (parent && parent != hwnd) {
            g_orig_wndproc_parent = (WNDPROC)SetWindowLongPtrW(parent, GWLP_WNDPROC, (LONG_PTR)hk_wndproc);
            if (g_orig_wndproc_parent)
                LOG("[render] топ-окно подклассировано: hwnd=%p", (void*)parent);
        }
        return true;
    }
    return false;
}

void input_attach_window(HWND hwnd) { subclass_window(hwnd); }

// ---------------- GL путь ----------------
typedef BOOL(__stdcall* wglSwapBuffers_t)(HDC);
static wglSwapBuffers_t g_orig_swap = nullptr;
static bool g_gl_inited = false;

// Driver hooks only route calls. Materials and player matching live in unity_chams.
using fn_draw_t=void(APIENTRY*)(unsigned,int,unsigned,const void*);
using fn_bind_fbo_t=void(APIENTRY*)(unsigned,unsigned);
static fn_draw_t g_orig_draw=nullptr;
static fn_bind_fbo_t g_orig_bind_fbo=nullptr,g_orig_bind_fbo_ext=nullptr;
using fn_arrays_t=void(APIENTRY*)(unsigned,int,int);
using fn_blit_t=void(APIENTRY*)(int,int,int,int,int,int,int,int,unsigned,unsigned);
using fn_flush_t=void(APIENTRY*)();
static fn_arrays_t g_orig_arrays=nullptr;
static fn_blit_t g_orig_blit=nullptr;
static fn_flush_t g_orig_gl_flush=nullptr,g_orig_gl_finish=nullptr;
using fn_make_current_t=BOOL(WINAPI*)(HDC,HGLRC);
static fn_make_current_t g_orig_make_current=nullptr;
static void* g_make_current_target=nullptr;
static void* g_arrays_target=nullptr;
static void* g_blit_target=nullptr;
static void* g_flush_target=nullptr;
static void* g_finish_target=nullptr;
static void* g_bind_ext_target=nullptr;
static decltype(&glClear) g_orig_clear=nullptr;
using fn_clear_buffer_fv_t=void(APIENTRY*)(unsigned,int,const float*);
using fn_clear_buffer_iv_t=void(APIENTRY*)(unsigned,int,const int*);
using fn_clear_buffer_uiv_t=void(APIENTRY*)(unsigned,int,const unsigned*);
using fn_clear_buffer_fi_t=void(APIENTRY*)(unsigned,int,float,int);
static fn_clear_buffer_fv_t g_orig_clear_buffer_fv=nullptr;
static fn_clear_buffer_iv_t g_orig_clear_buffer_iv=nullptr;
static fn_clear_buffer_uiv_t g_orig_clear_buffer_uiv=nullptr;
static fn_clear_buffer_fi_t g_orig_clear_buffer_fi=nullptr;
static void* g_clear_buffer_fv_target=nullptr;
static void* g_clear_buffer_iv_target=nullptr;
static void* g_clear_buffer_uiv_target=nullptr;
static void* g_clear_buffer_fi_target=nullptr;
static void* g_draw_hook_target=nullptr;
static void* g_bind_fbo_target=nullptr;
static void* g_clear_target=nullptr;
static thread_local bool ch_overlay=false;
volatile int g_chams_on=0,g_chams_lo=4000,g_chams_hi=4800,g_chams_broken=0;
volatile long g_chams_draws=0,g_chams_candidates=0,g_chams_accepted=0,g_chams_passes=0;
static int render_feature_fault(EXCEPTION_POINTERS* ep) {
    g_chams_broken=1;g_chams_on=0;
    LOG("[render-feature] disabled chams exception=%08lX address=%p",
        ep->ExceptionRecord->ExceptionCode,ep->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_EXECUTE_HANDLER;
}
static void* wgl_fn(const char* name) {
    void* p = (void*)wglGetProcAddress(name);
    if (!p || p == (void*)1 || p == (void*)2 || p == (void*)3 || p == (void*)-1) {
        HMODULE gl = GetModuleHandleA("opengl32.dll");
        if (gl) p = (void*)GetProcAddress(gl, name);
    }
    return p;
}


static int sky_feature_fault(EXCEPTION_POINTERS* ep);
static void APIENTRY hk_draw(unsigned mode,int count,unsigned type,const void* ind) {
    if(!nerest::g_stop && !ch_overlay && g_chams_on && !g_chams_broken) {
        __try {unity_chams::before_draw(g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
    g_orig_draw(mode,count,type,ind);
    if(nerest::g_stop || ch_overlay) return;
    if(g_cfg.sky_color_enabled) {
        __try {sky_color::note_draw(mode,count,true);}
        __except(sky_feature_fault(GetExceptionInformation())) {}
    }
    if(g_chams_on && !g_chams_broken) {
        _InterlockedIncrement(&g_chams_draws);
        __try {unity_chams::draw(mode,count,type,ind,g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
}
static int sky_feature_fault(EXCEPTION_POINTERS* ep) {
    g_cfg.sky_color_enabled=false;
    LOG("[sky] disabled after exception=%08lX address=%p",
        ep->ExceptionRecord->ExceptionCode,ep->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_EXECUTE_HANDLER;
}
static void sky_before_fbo(unsigned target,unsigned fbo) {
    if(!nerest::g_stop && !ch_overlay && g_cfg.sky_color_enabled && g_orig_arrays) {
        __try {sky_color::before_fbo_change(target,fbo,g_orig_arrays);}
        __except(sky_feature_fault(GetExceptionInformation())) {}
    }
}
static void APIENTRY hk_bind_fbo(unsigned target,unsigned fbo) {
    sky_before_fbo(target,fbo);
    if(!nerest::g_stop && !ch_overlay && g_chams_on && !g_chams_broken) {
        __try {unity_chams::before_fbo_change(target,fbo,g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
    g_orig_bind_fbo(target,fbo);
}
static void APIENTRY hk_clear(unsigned mask) {
    if(!nerest::g_stop && !ch_overlay && g_cfg.sky_color_enabled) {
        __try {
            if((mask&GL_COLOR_BUFFER_BIT) && !(mask&GL_DEPTH_BUFFER_BIT))sky_color::discard();
            else sky_color::before_clear(mask);
        }
        __except(sky_feature_fault(GetExceptionInformation())) {}
    }
    if(!nerest::g_stop && !ch_overlay && g_chams_on && !g_chams_broken) {
        __try {unity_chams::before_clear(mask,g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
    g_orig_clear(mask);
}
static void chams_finish_scene() {
    if(!nerest::g_stop && !ch_overlay && g_chams_on && !g_chams_broken && g_orig_draw) {
        __try {unity_chams::finish_scene(g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
}
static void chams_before_clear_buffer(unsigned buffer,const float* depth_value=nullptr) {
    if(!nerest::g_stop && !ch_overlay && g_cfg.sky_color_enabled) {
        __try {
            if(buffer==0x1800)sky_color::discard();
            else sky_color::before_clear_buffer(buffer,depth_value);
        }
        __except(sky_feature_fault(GetExceptionInformation())) {}
    }
    if(!nerest::g_stop && !ch_overlay && g_chams_on && !g_chams_broken && g_orig_draw) {
        __try {unity_chams::before_clear_buffer(buffer,g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
}
static void APIENTRY hk_clear_buffer_fv(unsigned buffer,int drawbuffer,const float* value) {
    chams_before_clear_buffer(buffer,buffer==0x1801?value:nullptr);g_orig_clear_buffer_fv(buffer,drawbuffer,value);
}
static void APIENTRY hk_clear_buffer_iv(unsigned buffer,int drawbuffer,const int* value) {
    chams_before_clear_buffer(buffer);g_orig_clear_buffer_iv(buffer,drawbuffer,value);
}
static void APIENTRY hk_clear_buffer_uiv(unsigned buffer,int drawbuffer,const unsigned* value) {
    chams_before_clear_buffer(buffer);g_orig_clear_buffer_uiv(buffer,drawbuffer,value);
}
static void APIENTRY hk_clear_buffer_fi(unsigned buffer,int drawbuffer,float depth,int stencil) {
    chams_before_clear_buffer(buffer,buffer==0x84F9?&depth:nullptr);g_orig_clear_buffer_fi(buffer,drawbuffer,depth,stencil);
}
static void APIENTRY hk_arrays(unsigned mode,int first,int count) {
    if(!nerest::g_stop && !ch_overlay && g_chams_on && !g_chams_broken) {
        __try {unity_chams::before_draw(g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
    g_orig_arrays(mode,first,count);
    if(!nerest::g_stop && !ch_overlay && g_chams_on && !g_chams_broken && g_orig_draw) {
        _InterlockedIncrement(&g_chams_draws);
        __try {unity_chams::draw_arrays(mode,first,count,g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
    if(!nerest::g_stop && !ch_overlay && g_cfg.sky_color_enabled) {
        __try {sky_color::note_draw(mode,count,false);}
        __except(sky_feature_fault(GetExceptionInformation())) {}
    }
}
static void sky_finish_scene() {
    if(!nerest::g_stop && !ch_overlay && g_cfg.sky_color_enabled && g_orig_arrays) {
        __try {sky_color::finish(g_orig_arrays);}
        __except(sky_feature_fault(GetExceptionInformation())) {}
    }
}
static void APIENTRY hk_blit(int sx0,int sy0,int sx1,int sy1,int dx0,int dy0,int dx1,int dy1,unsigned mask,unsigned filter) {
    sky_finish_scene();chams_finish_scene();g_orig_blit(sx0,sy0,sx1,sy1,dx0,dy0,dx1,dy1,mask,filter);
}
static BOOL WINAPI hk_make_current(HDC dc,HGLRC context) {
    if(wglGetCurrentContext()!=context){sky_finish_scene();chams_finish_scene();}
    return g_orig_make_current(dc,context);
}
static void APIENTRY hk_gl_flush(){sky_finish_scene();chams_finish_scene();g_orig_gl_flush();}
static void APIENTRY hk_gl_finish(){sky_finish_scene();chams_finish_scene();g_orig_gl_finish();}
static void APIENTRY hk_bind_fbo_ext(unsigned target,unsigned fbo) {
    sky_before_fbo(target,fbo);
    if(!nerest::g_stop && !ch_overlay && g_chams_on && !g_chams_broken) {
        __try {unity_chams::before_fbo_change(target,fbo,g_orig_draw);}
        __except(render_feature_fault(GetExceptionInformation())) {}
    }
    g_orig_bind_fbo_ext(target,fbo);
}
static bool chams_install() {
    if(g_orig_draw) return true;
    void* draw_fn=wgl_fn("glDrawElements");
    if(!draw_fn || MH_CreateHook(draw_fn,(void*)&hk_draw,(void**)&g_orig_draw)!=MH_OK) {g_orig_draw=nullptr;return false;}
    if(MH_EnableHook(draw_fn)!=MH_OK) {MH_RemoveHook(draw_fn);g_orig_draw=nullptr;return false;}
    g_draw_hook_target=draw_fn;
    void* bind_fn=wgl_fn("glBindFramebuffer");
    if(bind_fn && MH_CreateHook(bind_fn,(void*)&hk_bind_fbo,(void**)&g_orig_bind_fbo)==MH_OK) {
        if(MH_EnableHook(bind_fn)==MH_OK)g_bind_fbo_target=bind_fn;
        else {MH_RemoveHook(bind_fn);g_orig_bind_fbo=nullptr;}
    }
    void* clear_fn=wgl_fn("glClear");
    if(clear_fn && MH_CreateHook(clear_fn,(void*)&hk_clear,(void**)&g_orig_clear)==MH_OK) {
        if(MH_EnableHook(clear_fn)==MH_OK)g_clear_target=clear_fn;
        else {MH_RemoveHook(clear_fn);g_orig_clear=nullptr;}
    }
    const auto extra_hook=[](const char* name,void* detour,void** original,void*& target) {
        void* address=wgl_fn(name);if(!address)return;
        if(MH_CreateHook(address,detour,original)!=MH_OK)return;
        if(MH_EnableHook(address)==MH_OK)target=address;
        else {MH_RemoveHook(address);*original=nullptr;}
    };
    extra_hook("glClearBufferfv",(void*)&hk_clear_buffer_fv,(void**)&g_orig_clear_buffer_fv,g_clear_buffer_fv_target);
    extra_hook("glClearBufferiv",(void*)&hk_clear_buffer_iv,(void**)&g_orig_clear_buffer_iv,g_clear_buffer_iv_target);
    extra_hook("glClearBufferuiv",(void*)&hk_clear_buffer_uiv,(void**)&g_orig_clear_buffer_uiv,g_clear_buffer_uiv_target);
    extra_hook("glClearBufferfi",(void*)&hk_clear_buffer_fi,(void**)&g_orig_clear_buffer_fi,g_clear_buffer_fi_target);
    extra_hook("wglMakeCurrent",(void*)&hk_make_current,(void**)&g_orig_make_current,g_make_current_target);
    extra_hook("glDrawArrays",(void*)&hk_arrays,(void**)&g_orig_arrays,g_arrays_target);
    extra_hook("glBlitFramebuffer",(void*)&hk_blit,(void**)&g_orig_blit,g_blit_target);
    extra_hook("glFlush",(void*)&hk_gl_flush,(void**)&g_orig_gl_flush,g_flush_target);
    extra_hook("glFinish",(void*)&hk_gl_finish,(void**)&g_orig_gl_finish,g_finish_target);
    if(wgl_fn("glBindFramebufferEXT")!=g_bind_fbo_target)
        extra_hook("glBindFramebufferEXT",(void*)&hk_bind_fbo_ext,(void**)&g_orig_bind_fbo_ext,g_bind_ext_target);
    LOG("[render-hooks] draw=%p bind=%p clear=%p clear_fv=%p clear_iv=%p clear_uiv=%p clear_fi=%p arrays=%p blit=%p flush=%p finish=%p bind_ext=%p",g_draw_hook_target,g_bind_fbo_target,g_clear_target,g_clear_buffer_fv_target,g_clear_buffer_iv_target,g_clear_buffer_uiv_target,g_clear_buffer_fi_target,g_arrays_target,g_blit_target,g_flush_target,g_finish_target,g_bind_ext_target);
    return true;
}
static void chams_uninstall() {
    g_chams_on=0;
    if(g_draw_hook_target)MH_DisableHook(g_draw_hook_target);
    if(g_bind_fbo_target)MH_DisableHook(g_bind_fbo_target);
    if(g_clear_target)MH_DisableHook(g_clear_target);
    if(g_clear_buffer_fv_target)MH_DisableHook(g_clear_buffer_fv_target);
    if(g_clear_buffer_iv_target)MH_DisableHook(g_clear_buffer_iv_target);
    if(g_clear_buffer_uiv_target)MH_DisableHook(g_clear_buffer_uiv_target);
    if(g_clear_buffer_fi_target)MH_DisableHook(g_clear_buffer_fi_target);
    if(g_make_current_target)MH_DisableHook(g_make_current_target);
    if(g_arrays_target)MH_DisableHook(g_arrays_target);
    if(g_blit_target)MH_DisableHook(g_blit_target);
    if(g_flush_target)MH_DisableHook(g_flush_target);
    if(g_finish_target)MH_DisableHook(g_finish_target);
    if(g_bind_ext_target)MH_DisableHook(g_bind_ext_target);
    unity_chams::shutdown();
    sky_color::shutdown();
}

// ===== LIVE VP: view-projection матрица прямо из GL-потока игры =====
// Unity каждый draw шлёт unity_MatrixVP юниформом → translator зовёт
// драйверную glUniformMatrix4fv. Хукаем её (как glDrawElements) и
// распознаём VP признаками, обкатанными host-сканером трекера:
//   |(m3,m7,m11)|≈1 — единичный forward; m15 — дистанция вдоль взгляда;
//   aspect 1.2..2.6; cot(FOV/2) 0.95..3.0; forward не осевой (не свет).
// Итог: матрица кадровой свежести — W2S без лага и без ожидания локов.
typedef void (APIENTRY* fn_um4_t)(int, int, unsigned char, const float*);
static fn_um4_t g_orig_um4 = nullptr;
static void* g_um4_hook_target = nullptr;
// DSA: void glProgramUniformMatrix4fv(GLuint program, GLint location,
//      GLsizei count, GLboolean transpose, const GLfloat* value)
typedef void (APIENTRY* fn_pum4_t)(unsigned, int, int, unsigned char, const float*);
static fn_pum4_t g_orig_prog_um4 = nullptr;
static void* g_pum4_hook_target = nullptr;

volatile long g_vp_seq = 0;           // seqlock: нечёт = запись идёт
float g_vp_live[16] = {};
volatile uint64_t g_vp_live_ms = 0;   // когда последний раз признана VP
volatile long g_vp_um4_seen = 0;      // вызовов, прошедших форму-фильтр
volatile long g_vp_um4_total = 0;     // вообще всех вызовов (диагностика)
volatile long g_pum4_seen = 0;        // DSA-вызовов с формой VP

static bool vp_form_ok(const float* m) {
    camera_projection::CameraFrame camera;
    return camera_projection::inspect(m, camera, g_host_h > 0.f ? g_host_w / g_host_h : 0.f);
}

// A near-zero W only locates a plane; use the recovered 3D eye position.
// Players behind the camera are valid and never disqualify a view matrix.
static const nerest::Player* vp_camera_owner(const float* m,
        const std::vector<nerest::Player>& players, float* eye_error = nullptr) {
    camera_projection::CameraFrame camera;
    if (!camera_projection::inspect(m, camera, g_host_h > 0.f ? g_host_w / g_host_h : 0.f))
        return nullptr;
    const auto owner = nerest::g_engine.effective_owner();
    const float setback = nerest::g_engine.camera_setback();
    const nerest::Player* local = nullptr;
    for (const auto& p : players)
        if (p.local && p.alive && p.hp > 0) { local = &p; break; }
    if (!local && owner)
        for (const auto& p : players)
            if (p.owner == owner && p.alive && p.hp > 0) { local = &p; break; }
    if (local) {
        const float error = camera_projection::local_eye_error(camera, {local->x, local->y, local->z}, setback);
        if (eye_error) *eye_error = error;
        return error <= 1.75f ? local : nullptr;
    }
    if (setback > 0.f) return nullptr;
    const nerest::Player* match = nullptr;
    for (const auto& p : players) {
        if (!p.alive || p.hp == 0 || !p.owner) continue;
        const float error = camera_projection::local_eye_error(camera, {p.x, p.y, p.z});
        if (error > 1.75f) continue;
        if (match) return nullptr; // Ambiguous identity must not feed itself back.
        match = &p;
        if (eye_error) *eye_error = error;
    }
    return match;
}

// Дискриминатор VP vs MVP: VP шлётся на КАЖДЫЙ draw сцены — одно и то же
// значение десятки раз за 16мс. MVP объекта уникален (1-3 раза за кадр).
// Ловим серию повторов значения в окне 40мс; вращение камеры внутри серии
// отслеживаем плавностью forward (dot>0.92) с повторами ≥2.
struct Um4Ring { uint64_t h; uint64_t ms; };
static Um4Ring s_ring[16] = {};
static int s_ring_pos = 0;
static uint64_t s_vp_hash = 0;        // хеш залоченной серии (0 = нет)
static uint64_t s_last_accept = 0;
static float s_fwd_acc[3] = { 0.f, 0.f, 0.f };

static inline uint64_t m4_hash(const float* m) {
    uint64_t h = 1469598103934665603ULL;
    const uint64_t* v = (const uint64_t*)(const void*)m;
    for (int i = 0; i < 8; i++) { h ^= v[i]; h *= 1099511628211ULL; }
    return h;
}

// ИМЕНОВАННЫЙ путь (точный): translator пробрасывает glGetUniformLocation
// в драйвер → мы видим имя юниформа. «unity_MatrixVP» → бит локации →
// приём по локации без серии. До первого резолва — серия-дискриминатор.
static volatile unsigned char g_vp_loc_bits[512] = {};  // битсет 4096 локаций
volatile long g_vp_named_hits = 0;
static inline void vp_loc_mark(int loc) {
    if (loc >= 0 && loc < 4096)
        _InterlockedOr8((volatile char*)&g_vp_loc_bits[loc >> 3],
                        (char)(1 << (loc & 7)));
}
static inline bool vp_loc_is(int loc) {
    if (loc < 0 || loc >= 4096) return false;
    return ((g_vp_loc_bits[loc >> 3] >> (loc & 7)) & 1) != 0;
}

// слабый фильтр для named-локации: все значения конечны и разумны
static bool vp_sane(const float* m) {
    for (int i = 0; i < 16; i++)
        if (!(m[i] > -10000.f && m[i] < 10000.f)) return false;  // NaN тоже отсечёт
    float fl = sqrtf(m[3]*m[3] + m[7]*m[7] + m[11]*m[11]);
    return fl > 0.5f && fl < 1.5f;
}

typedef int (APIENTRY* fn_get_loc_t)(unsigned, const char*);
static fn_get_loc_t g_orig_get_loc = nullptr;
static void* g_get_loc_hook_target = nullptr;

static int APIENTRY hk_get_loc(unsigned program, const char* name) {
    __try {
        int loc = g_orig_get_loc(program, name);
        if (loc >= 0 && name && strcmp(name, "unity_MatrixVP") == 0) {
            vp_loc_mark(loc);
            static uint64_t s_loc_log = 0;
            if (GetTickCount64() > s_loc_log) {
                s_loc_log = GetTickCount64() + 5000;
                LOG("[vp-live] unity_MatrixVP виден: prog=%u loc=%d", program, loc);
            }
        }
        return loc;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// transpose=1: Unity на GL хранит Matrix4x4 row-major и шлёт с
// GL_TRUE (транспонирование делает драйвер). row-major: fwd живёт на
// элементах [12..14], мы нормализуем в column-major при приёме.
static inline void m4_from_rowmajor(float* out, const float* v) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            out[c * 4 + r] = v[r * 4 + c];
}

static void APIENTRY hk_um4(int location, int count, unsigned char transpose, const float* value) {
#ifdef _MSC_VER
    __try {
#endif
    if (count == 1 && value && transpose <= 1) {
        _InterlockedIncrement(&g_vp_um4_total);
        float m[16];
        if (transpose == 0) memcpy(m, value, sizeof(float) * 16);
        else                m4_from_rowmajor(m, value);
        bool named = vp_loc_is(location);
        if (named && vp_sane(m)) {
            // точный путь: локация = unity_MatrixVP (по имени от самой игры)
            _InterlockedIncrement(&g_vp_um4_seen);
            _InterlockedIncrement(&g_vp_named_hits);
            _InterlockedIncrement(&g_vp_seq);
            memcpy((void*)g_vp_live, m, sizeof(float) * 16);
            g_vp_live_ms = GetTickCount64();
            _InterlockedIncrement(&g_vp_seq);
            g_orig_um4(location, count, transpose, value);
            return;
        }
        if (vp_form_ok(m)) {
            _InterlockedIncrement(&g_vp_um4_seen);
            uint64_t now = GetTickCount64();
            uint64_t h = m4_hash(m);
            int reps = 0;
            for (int i = 0; i < 16; i++)
                if (s_ring[i].h == h && now - s_ring[i].ms < 40) reps++;
            s_ring[s_ring_pos].h = h; s_ring[s_ring_pos].ms = now;
            s_ring_pos = (s_ring_pos + 1) & 15;

            bool take = false;
            float dot = m[3]*s_fwd_acc[0] + m[7]*s_fwd_acc[1] + m[11]*s_fwd_acc[2];
            if (h == s_vp_hash) take = true;                                    // та же серия
            else if (reps >= 6) { s_vp_hash = h; take = true; }                 // новая серия
            else if (s_vp_hash && now - s_last_accept < 250 && reps >= 2 && dot > 0.92f)
                { s_vp_hash = h; take = true; }                                 // камера вращается
            if (take) {
                s_fwd_acc[0] = m[3]; s_fwd_acc[1] = m[7]; s_fwd_acc[2] = m[11];
                s_last_accept = now;
                _InterlockedIncrement(&g_vp_seq);          // нечёт: пишем
                memcpy((void*)g_vp_live, m, sizeof(float) * 16);
                g_vp_live_ms = now;
                _InterlockedIncrement(&g_vp_seq);          // чёт: готово
            }
        }
    }
#ifdef _MSC_VER
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // юниформ-хук ронял игру в матче — выключаем его насовсем
        static long s_um4_crashes = 0;
        if (++s_um4_crashes <= 2)
            LOG("[vp-live] EXCEPTION в um4-хуке — отключаю (код 0x%08lX)",
                (unsigned long)GetExceptionCode());
        if (g_um4_hook_target) { MH_DisableHook(g_um4_hook_target); g_orig_um4 = nullptr; }
        return;
    }
#endif
    g_orig_um4(location, count, transpose, value);
}

// UBO-путь (Unity 2019.3+/2021+: константы шейдеров через
// glBufferSubData/glBufferData на GL_UNIFORM_BUFFER). Скан данных
// буфера на VP-матрицу (форма-фильтр, выравнивание std140 = 16 байт).
volatile long g_vp_ubo_seen = 0;    // матриц найдено в UBO-байтах
volatile long g_vp_ubo_calls = 0;   // вызовов с UBO-таргетом

typedef void (APIENTRY* fn_bufsub_t)(unsigned, long long, long long, const void*);
static fn_bufsub_t g_orig_bufsub = nullptr;
static void* g_bufsub_hook_target = nullptr;

static void ubo_scan_vp(const void* data, long long size) {
    if (!data || size < 64) return;
    const float* f = (const float*)data;
    long long n = size / 4;
    // std140: матрица начинается на границе 16 байт
    for (long long i = 0; i + 16 <= n; i += 4) {
        const float* m = f + i;
        if (!vp_form_ok(m)) continue;
        // серия-подобный приём: UBO пишется один раз на кадр — сразу в live
        uint64_t now = GetTickCount64();
        _InterlockedIncrement(&g_vp_ubo_seen);
        _InterlockedIncrement(&g_vp_seq);
        memcpy((void*)g_vp_live, m, sizeof(float) * 16);
        g_vp_live_ms = now;
        _InterlockedIncrement(&g_vp_seq);
        return;   // первый найденный в этом буфере
    }
}

// PERSISTENT-MAPPED UBO (главный путь translator'а): Unity пишет константы
// прямо в замапленную память мимо всех GL-вызовов. Ловим glMapBufferRange
// с PERSISTENT-флагом на UBO-таргете, запоминаем (ptr,len) и сканим
// раз в кадр из свопа. Скан только UBO-таргета, первые 64KB, шаг 16 (std140).
struct UboMap { void* ptr; long long len; unsigned target; };
static UboMap s_ubo_maps[32] = {};
static int s_ubo_map_n = 0;

static void ubo_map_add(void* ptr, long long len, unsigned target) {
    if (!ptr || len < 64 || len > (1 << 20)) return;
    for (int i = 0; i < s_ubo_map_n; i++)
        if (s_ubo_maps[i].ptr == ptr) { s_ubo_maps[i].len = len; return; }
    if (s_ubo_map_n < 32) {
        s_ubo_maps[s_ubo_map_n].ptr = ptr;
        s_ubo_maps[s_ubo_map_n].len = len;
        s_ubo_maps[s_ubo_map_n].target = target;
        s_ubo_map_n++;
    }
}
static void ubo_map_del(void* ptr) {
    for (int i = 0; i < s_ubo_map_n; i++)
        if (s_ubo_maps[i].ptr == ptr) {
            s_ubo_maps[i] = s_ubo_maps[--s_ubo_map_n];
            return;
        }
}

// HOST-SCAN (финальный путь): persistent-UBO translator'а созданы до
// инжекта — вызовы GL их больше не видят. Но матрица ЖИВЁТ в памяти
// нашего процесса: диф-скан страниц находим адрес один раз (страница
// изменилась + внутри форма VP), дальше 64 байта перечитываются КАЖДЫЙ
// КАДР — мгновенная свежесть без полных проходов.
// ПАРАЛЛЕЛЬНО: регионы раздаются 4 воркерам атомарным индексом; регион
// найденный в прошлый раз сканируется первым (VP живёт в том же буфере).
static std::atomic<uintptr_t> s_vp_addr{0}; // адрес матрицы в host-памяти
static int s_vp_addr_bad = 0;           // кадров подряд форма сломана
static std::atomic<uintptr_t> s_vp_last_region{0}; // регион прошлой находки
volatile long g_vp_scan_hits = 0;       // матриц найдено сканом
volatile long g_vp_scan_pages = 0;      // страниц в последнем проходе

static bool vp_read_host(uintptr_t addr, void* output, size_t size = sizeof(float) * 16) {
    __try {
        memcpy(output, (const void*)addr, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// счётчики живого рендер-пути (GL vs DX) — диагностика бэкенда
volatile uint64_t g_last_gl_frame = 0;   // время последнего ЖИВОГО GL-свопа
volatile long g_swap_total = 0;          // сколько GL-свопов видели
volatile long g_present_total = 0;       // сколько DXGI Present видели
volatile long g_present1_total = 0;      // сколько Present1 видели
volatile long g_imgui_vtx = -1;          // вершины ImGui (пишет GL-поток;
                                         // из чужого потока ImGui звать НЕЛЬЗЯ —
                                         // крашило эмулятор, RVA 0x13324)

static void vp_diag_log();   // вперёд: зовётся из host-scan потока

struct ScanRegion { uintptr_t base; uintptr_t size; };

// One low-priority cursor, at most 2ms of search per 20ms. Never scan on
// the render thread and never start another all-memory pass when one is pending.
static void vp_host_scan_thread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    LOG("[vp-live] bounded camera search: 1 worker, 2ms/20ms");
    std::vector<ScanRegion> regions;
    size_t region_index = 0;
    uintptr_t offset = 0;
    uint8_t page[0x1000];
    uint64_t last_list = 0;
    while (!nerest::g_stop) {
        vp_diag_log();
        const auto players = nerest::cached_players();
        float direct_matrix[16]{};
        if (players.empty() || nerest::g_engine.camera_matrix(direct_matrix) || (s_vp_addr.load() && g_vp_live_ms &&
            GetTickCount64() - g_vp_live_ms < 500)) {
            Sleep(50);
            continue;
        }
        if (region_index >= regions.size()) {
            if (GetTickCount64() - last_list < 1000) { Sleep(20); continue; }
            regions.clear(); region_index = 0; offset = 0;
            MEMORY_BASIC_INFORMATION mbi{};
            uintptr_t address = 0;
            while (VirtualQuery((void*)address, &mbi, sizeof(mbi)) == sizeof(mbi)) {
                const uintptr_t next = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
                if (next <= address) break;
                address = next;
                const DWORD protection = mbi.Protect & 0xFF;
                if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) ||
                    mbi.Type != MEM_PRIVATE || mbi.RegionSize > (64ULL << 20) ||
                    (protection != PAGE_READWRITE && protection != PAGE_WRITECOPY)) continue;
                regions.push_back({(uintptr_t)mbi.BaseAddress, mbi.RegionSize});
            }
            const auto preferred = s_vp_last_region.load();
            for (auto& region : regions)
                if (region.base == preferred) { std::swap(region, regions.front()); break; }
            last_list = GetTickCount64();
        }
        const uint64_t started = GetTickCount64();
        long pages = 0;
        bool found = false;
        while (region_index < regions.size() && !nerest::g_stop &&
               GetTickCount64() - started < 2 && pages < 256) {
            const auto& region = regions[region_index];
            if (offset + sizeof(page) > region.size) { ++region_index; offset = 0; continue; }
            const uintptr_t address = region.base + offset;
            offset += sizeof(page); ++pages;
            if (!vp_read_host(address, page, sizeof(page))) continue;
            for (size_t at = 0; at + 64 <= sizeof(page); at += 16) {
                float m[16]; memcpy(m, page + at, sizeof(m));
                // Cheap perspective rejection before the full eye/matrix solve.
                const float length2 = m[3]*m[3] + m[7]*m[7] + m[11]*m[11];
                if (!(length2 > .81f && length2 < 1.21f)) continue;
                float error = 0.f;
                const auto* local = vp_camera_owner(m, players, &error);
                if (!local) continue;
                s_vp_last_region.store(region.base);
                s_vp_addr.store(address + at);
                _InterlockedIncrement(&g_vp_scan_hits);
                LOG("[vp-live] host VP @ 0x%llX eye-error=%.2f owner=%u",
                    (unsigned long long)(address + at), error, local->owner);
                found = true;
                break;
            }
            if (found) break;
        }
        _InterlockedExchange(&g_vp_scan_pages, pages);
        Sleep(20);
    }
}

static void vp_host_scan_start() {
    static long started = 0;
    if (_InterlockedCompareExchange(&started, 1, 0) != 0) return;
    HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        vp_host_scan_thread();
        return 0;
    }, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    LOG("[vp-live] host-scan поток запущен (адрес VP в памяти хоста)");
}

typedef void* (APIENTRY* fn_maprange_t)(unsigned, long long, long long, unsigned);
static fn_maprange_t g_orig_maprange = nullptr;
static void* g_maprange_hook_target = nullptr;
typedef unsigned char (APIENTRY* fn_unmap_t)(unsigned);
static fn_unmap_t g_orig_unmap = nullptr;
static void* g_unmap_hook_target = nullptr;
// DSA: void* glMapNamedBufferRange(GLuint buffer, GLintptr offset, GLsizeiptr length, GLbitfield access)
typedef void* (APIENTRY* fn_mapnamed_t)(unsigned, long long, long long, unsigned);
static fn_mapnamed_t g_orig_mapnamed = nullptr;
static void* g_mapnamed_hook_target = nullptr;

#define GL_PERSISTENT_BIT 0x0040
#define GL_UNIFORM_BUFFER 0x8A11

static void* APIENTRY hk_maprange(unsigned target, long long offset, long long len, unsigned access) {
    __try {
        void* p = g_orig_maprange(target, offset, len, access);
        if (p && target == GL_UNIFORM_BUFFER && (access & GL_PERSISTENT_BIT) && offset == 0)
            ubo_map_add(p, len, target);
        return p;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static long c = 0;
        if (++c <= 2) LOG("[vp-live] EXCEPTION в maprange — отключаю (0x%08lX)",
                           (unsigned long)GetExceptionCode());
        if (g_maprange_hook_target) { MH_DisableHook(g_maprange_hook_target); g_orig_maprange = nullptr; }
        return nullptr;
    }
}
static unsigned char APIENTRY hk_unmap(unsigned target) {
    // имя буфера не видно; чистим только UBO-записи — ptr не знаем, оставляем
    // (persistent-мапы не анмапятся до удаления буфера — редкость)
    return g_orig_unmap(target);
}
static void* APIENTRY hk_mapnamed(unsigned buffer, long long offset, long long len, unsigned access) {
    __try {
        void* p = g_orig_mapnamed(buffer, offset, len, access);
        if (p && (access & GL_PERSISTENT_BIT) && offset == 0)
            ubo_map_add(p, len, GL_UNIFORM_BUFFER);   // DSA: таргет по буферу неизвестен — считаем UBO-кандидатом
        return p;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static long c = 0;
        if (++c <= 2) LOG("[vp-live] EXCEPTION в mapnamed — отключаю (0x%08lX)",
                           (unsigned long)GetExceptionCode());
        if (g_mapnamed_hook_target) { MH_DisableHook(g_mapnamed_hook_target); g_orig_mapnamed = nullptr; }
        return nullptr;
    }
}

static void APIENTRY hk_bufsub(unsigned target, long long offset, long long size, const void* data) {
    __try {
        if (target == GL_UNIFORM_BUFFER && data) {
            _InterlockedIncrement(&g_vp_ubo_calls);
            if (offset == 0) ubo_scan_vp(data, size);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static long c = 0;
        if (++c <= 2) LOG("[vp-live] EXCEPTION в bufsub — отключаю (0x%08lX)",
                           (unsigned long)GetExceptionCode());
        if (g_bufsub_hook_target) { MH_DisableHook(g_bufsub_hook_target); g_orig_bufsub = nullptr; }
        return;
    }
    g_orig_bufsub(target, offset, size, data);
}

// DSA-вариант (GL 4.1+/GLES 3.1): program первый аргумент, те же данные
static void APIENTRY hk_prog_um4(unsigned program, int location, int count,
                                 unsigned char transpose, const float* value) {
    __try {
        if (count == 1 && value && transpose <= 1) {
            float m[16];
            if (transpose == 0) memcpy(m, value, sizeof(float) * 16);
            else                m4_from_rowmajor(m, value);
            if (vp_form_ok(m)) {
                _InterlockedIncrement(&g_vp_um4_seen);
                _InterlockedIncrement(&g_pum4_seen);
                uint64_t now = GetTickCount64();
                _InterlockedIncrement(&g_vp_seq);
                memcpy((void*)g_vp_live, m, sizeof(float) * 16);
                g_vp_live_ms = now;
                _InterlockedIncrement(&g_vp_seq);
            }
            _InterlockedIncrement(&g_vp_um4_total);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static long c = 0;
        if (++c <= 2) LOG("[vp-live] EXCEPTION в DSA um4 — отключаю (0x%08lX)",
                           (unsigned long)GetExceptionCode());
        if (g_pum4_hook_target) { MH_DisableHook(g_pum4_hook_target); g_orig_prog_um4 = nullptr; }
        return;
    }
    g_orig_prog_um4(program, location, count, transpose, value);
}

// установка: юниформ-хуки УБРАНЫ — MinHook-патч glMapBufferRange/
// glBufferSubData/DSA в разгар вызовов ронял эмулятор при загрузке матча
// (fastfail, без исключения). Все они дали ноль результата (мапы создаются
// до инжекта). VP-матрицу даёт host-scan — хуков не требует вообще.
static bool vp_live_install() {
    return true;   // хуков нет; host-scan стартует из gl_swap_body
}

// The swap context is a color-only compositor on BlueStacks. Capture depth
// immediately before the next full scene depth clear, then sample the immutable
// CPU snapshot from the overlay context. Read-FBO/pack changes are restored.
static thread_local void (APIENTRY* g_glReadPixels)(int, int, int, int, unsigned, unsigned, void*) = nullptr;
static thread_local void (APIENTRY* g_glGetIntegerv)(unsigned, int*) = nullptr;
static thread_local void (APIENTRY* g_glGetFloatv)(unsigned, float*) = nullptr;
static thread_local void (APIENTRY* g_scene_get_boolean)(unsigned, GLboolean*) = nullptr;
static thread_local GLboolean (APIENTRY* g_scene_is_enabled)(unsigned) = nullptr;
static thread_local void (APIENTRY* g_scene_get_attachment)(unsigned, unsigned, unsigned, int*) = nullptr;
static thread_local void (APIENTRY* g_scene_bind_framebuffer)(unsigned, unsigned) = nullptr;
static thread_local void (APIENTRY* g_scene_bind_buffer)(unsigned, unsigned) = nullptr;
static thread_local void (APIENTRY* g_scene_pixel_store)(unsigned, int) = nullptr;
static thread_local void (APIENTRY* g_scene_program_iv)(unsigned, unsigned, int*) = nullptr;
static thread_local void (APIENTRY* g_scene_uniform_info)(unsigned, unsigned, int, int*, int*, unsigned*, char*) = nullptr;
static thread_local int (APIENTRY* g_scene_uniform_location)(unsigned, const char*) = nullptr;
static thread_local void (APIENTRY* g_scene_uniform_fv)(unsigned, int, float*) = nullptr;
static thread_local bool g_scene_clip_control = false;
static thread_local HGLRC g_scene_symbol_context = nullptr;
// Depth readback is valid only on the render thread while the game's GL
// context is current.  UI/config code can run without a current context.
static thread_local bool g_scene_readback_context = false;
volatile float g_depth_probe[5] = { -1.f, -1.f, -1.f, -1.f, -1.f };
volatile int g_depth_alive = 0;   // 1 = глубина меняется между кадрами
static float s_prev_probe[5] = { -1.f, -1.f, -1.f, -1.f, -1.f };
static int s_probe_frame = 0;

static void* gl_symbol(const char* name) {
    // BlueStacks' translated GL context requires the same driver dispatch as
    // ImGui/chams; opengl32 exports can silently leave query outputs unchanged.
    return wgl_fn(name);
}

static bool scene_depth_resolve() {
    const HGLRC context = wglGetCurrentContext();
    if (!context) return false;
    if (context != g_scene_symbol_context) {
        g_glReadPixels = nullptr;
        g_glGetIntegerv = nullptr;
        g_glGetFloatv = nullptr;
        g_scene_get_boolean = nullptr;
        g_scene_is_enabled = nullptr;
        g_scene_get_attachment = nullptr;
        g_scene_bind_framebuffer = nullptr;
        g_scene_bind_buffer = nullptr;
        g_scene_pixel_store = nullptr;
        g_scene_program_iv = nullptr;
        g_scene_uniform_info = nullptr;
        g_scene_uniform_location = nullptr;
        g_scene_uniform_fv = nullptr;
        g_scene_clip_control = gl_symbol("glClipControl") != nullptr;
        g_scene_symbol_context = context;
    }
    if (!g_glReadPixels) g_glReadPixels = reinterpret_cast<decltype(g_glReadPixels)>(gl_symbol("glReadPixels"));
    if (!g_glGetIntegerv) g_glGetIntegerv = reinterpret_cast<decltype(g_glGetIntegerv)>(gl_symbol("glGetIntegerv"));
    if (!g_glGetFloatv) g_glGetFloatv = reinterpret_cast<decltype(g_glGetFloatv)>(gl_symbol("glGetFloatv"));
    if (!g_scene_get_boolean) g_scene_get_boolean = reinterpret_cast<decltype(g_scene_get_boolean)>(gl_symbol("glGetBooleanv"));
    if (!g_scene_is_enabled) g_scene_is_enabled = reinterpret_cast<decltype(g_scene_is_enabled)>(gl_symbol("glIsEnabled"));
    if (!g_scene_get_attachment) g_scene_get_attachment = reinterpret_cast<decltype(g_scene_get_attachment)>(gl_symbol("glGetFramebufferAttachmentParameteriv"));
    if (!g_scene_bind_framebuffer) g_scene_bind_framebuffer = reinterpret_cast<decltype(g_scene_bind_framebuffer)>(gl_symbol("glBindFramebuffer"));
    if (!g_scene_bind_buffer) g_scene_bind_buffer = reinterpret_cast<decltype(g_scene_bind_buffer)>(gl_symbol("glBindBuffer"));
    if (!g_scene_pixel_store) g_scene_pixel_store = reinterpret_cast<decltype(g_scene_pixel_store)>(gl_symbol("glPixelStorei"));
    if (!g_scene_program_iv) g_scene_program_iv = reinterpret_cast<decltype(g_scene_program_iv)>(gl_symbol("glGetProgramiv"));
    if (!g_scene_uniform_info) g_scene_uniform_info = reinterpret_cast<decltype(g_scene_uniform_info)>(gl_symbol("glGetActiveUniform"));
    if (!g_scene_uniform_location) g_scene_uniform_location = reinterpret_cast<decltype(g_scene_uniform_location)>(gl_symbol("glGetUniformLocation"));
    if (!g_scene_uniform_fv) g_scene_uniform_fv = reinterpret_cast<decltype(g_scene_uniform_fv)>(gl_symbol("glGetUniformfv"));
    return g_glReadPixels && g_glGetIntegerv && g_glGetFloatv &&
        g_scene_get_boolean && g_scene_is_enabled && g_scene_bind_framebuffer &&
        g_scene_bind_buffer && g_scene_pixel_store;
}

struct SceneDepthFrame {
    unsigned depth_draws = 0;
    uint64_t last_draw_ms = 0, camera_ms = 0;
    bool began_with_clear = false;
    bool has_camera = false, zero_to_one = false, upper_left = false;
    int viewport[4]{};
    float matrix[16]{}, range[2]{0.f,1.f}, clear_depth = 1.f;
};
struct SceneDepthPass {
    int fbo = -1;
    unsigned depth_draws = 0;
    std::unordered_map<int, SceneDepthFrame> frames;
};
struct SceneDepthSnapshot {
    uint64_t sampled_ms = 0;
    HGLRC context = nullptr;
    int fbo = -1;
    int viewport[4]{};
    float clear_depth = 1.f;
    float depth_range[2]{0.f, 1.f};
    std::size_t stride = 0;
    std::vector<float> pixels;
    float matrix[16]{};
    bool has_camera = false;
    bool zero_to_one = false, upper_left = false;
    int depth_bits = 24;
};
static thread_local std::unordered_map<HGLRC, SceneDepthPass> g_scene_passes;
static std::shared_ptr<const SceneDepthSnapshot> g_scene_snapshot;
static std::atomic<uint64_t> g_scene_capture_after_ms{0};
static std::atomic<uint64_t> g_scene_note_count{0}, g_scene_pass_count{0};
static std::atomic<uint64_t> g_scene_depth_draw_count{0};
static std::atomic<uint64_t> g_scene_clear_count{0};
static std::atomic<uint64_t> g_scene_pass_histogram[6]{};
static std::atomic<unsigned> g_scene_pass_max{0};
static std::atomic<uint64_t> g_scene_candidate_count{0}, g_scene_read_count{0}, g_scene_publish_count{0};
static std::atomic<unsigned> g_scene_reject_reason{0};

static bool scene_depth_camera(SceneDepthFrame& frame) {
    if (!g_scene_program_iv || !g_scene_uniform_info || !g_scene_uniform_location || !g_scene_uniform_fv)
        return false;
    // The CPU camera identifies the world view, but only the shader's VP gives
    // the actual GL depth convention (including reversed depth/RT Y flips).
    float reference[16]{};
    const uint64_t now = GetTickCount64(), camera_ms = g_vp_live_ms;
    const long sequence = _InterlockedCompareExchange(&g_vp_seq,0,0);
    if ((sequence & 1) || !camera_ms || now < camera_ms || now-camera_ms > 100) return false;
    std::memcpy(reference,g_vp_live,sizeof(reference));
    if (sequence != _InterlockedCompareExchange(&g_vp_seq,0,0)) return false;
    camera_projection::CameraFrame expected;
    if (!camera_projection::inspect(reference,expected)) return false;
    int program = 0;
    g_glGetIntegerv(0x8B8D /* GL_CURRENT_PROGRAM */,&program);
    if (program <= 0) return false;
    struct Uniform {int locations[4]{-1,-1,-1,-1};bool mat4=false;uint64_t inspected=0;};
    static thread_local std::unordered_map<HGLRC,std::unordered_map<int,Uniform>> caches;
    if (caches.size() > 32) caches.clear();
    auto& programs=caches[g_scene_symbol_context];
    if (programs.size() > 512) programs.clear();
    auto& uniform=programs[program];
    if (!uniform.inspected || now-uniform.inspected > 5000) {
        uniform={};uniform.inspected=now;
        int count=0;g_scene_program_iv(program,0x8B86 /* GL_ACTIVE_UNIFORMS */,&count);
        if (count<0 || count>1024) return false;
        for (int i=0;i<count;++i) {
            char name[512]{};int size=0;unsigned type=0;
            g_scene_uniform_info(program,i,511,nullptr,&size,&type,name);
            if (!std::strstr(name,"MatrixVP")) continue;
            if (type==0x8B5C /* GL_FLOAT_MAT4 */ && size==1) {
                uniform.locations[0]=g_scene_uniform_location(program,name);uniform.mat4=true;
            } else if (type==0x8B52 /* GL_FLOAT_VEC4 */ && size>=4) {
                std::string base(name);const auto bracket=base.find('[');
                if (bracket!=std::string::npos) base.resize(bracket);
                for (int row=0;row<4;++row)
                    uniform.locations[row]=g_scene_uniform_location(program,(base+"["+std::to_string(row)+"]").c_str());
            }
            break;
        }
    }
    if (uniform.locations[0]<0 || (!uniform.mat4 &&
        (uniform.locations[1]<0 || uniform.locations[2]<0 || uniform.locations[3]<0))) return false;
    float matrix[16];std::fill(matrix,matrix+16,std::numeric_limits<float>::quiet_NaN());
    if (uniform.mat4) g_scene_uniform_fv(program,uniform.locations[0],matrix);
    else for (int i=0;i<4;++i) g_scene_uniform_fv(program,uniform.locations[i],matrix+i*4);
    camera_projection::CameraFrame camera;
    if (!camera_projection::inspect(matrix,camera,expected.aspect) ||
        len3(camera.eye-expected.eye)>.75f || dot(camera.forward,expected.forward)<.98f ||
        std::fabs(camera.focal_y/expected.focal_y-1.f)>.08f) return false;
    g_glGetIntegerv(GL_VIEWPORT,frame.viewport);
    if (frame.viewport[0]<0 || frame.viewport[1]<0 || frame.viewport[2]<320 || frame.viewport[3]<180 ||
        frame.viewport[2]>4096 || frame.viewport[3]>4096 ||
        static_cast<uint64_t>(frame.viewport[2])*frame.viewport[3]>4000000 ||
        std::fabs(float(frame.viewport[2])/frame.viewport[3]/expected.aspect-1.f)>.08f) return false;
    g_glGetFloatv(GL_DEPTH_RANGE,frame.range);
    if (!std::isfinite(frame.range[0]) || !std::isfinite(frame.range[1]) ||
        std::fabs(frame.range[1]-frame.range[0])<.000001f) return false;
    int clip_mode=0x935E /* GL_NEGATIVE_ONE_TO_ONE */;
    int origin=0x8CA1 /* GL_LOWER_LEFT */;
    if (g_scene_clip_control) {
        g_glGetIntegerv(0x935D /* GL_CLIP_DEPTH_MODE */,&clip_mode);
        g_glGetIntegerv(0x935C /* GL_CLIP_ORIGIN */,&origin);
    }
    frame.zero_to_one=clip_mode==0x935F /* GL_ZERO_TO_ONE */;
    frame.upper_left=origin==0x8CA2 /* GL_UPPER_LEFT */;
    frame.camera_ms=now;
    std::copy(matrix,matrix+16,frame.matrix);frame.has_camera=true;
    return true;
}

void scene_depth_note_draw() {
    if (!scene_depth_resolve()) return;
    g_scene_note_count.fetch_add(1, std::memory_order_relaxed);
    if (g_scene_passes.size() > 32) g_scene_passes.clear();
    auto& pass = g_scene_passes[g_scene_symbol_context];
    if (pass.fbo < 0)
        g_glGetIntegerv(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &pass.fbo);
    if (!g_scene_is_enabled(GL_DEPTH_TEST)) return;
    GLboolean depth_write = GL_FALSE;
    g_scene_get_boolean(GL_DEPTH_WRITEMASK, &depth_write);
    int depth_function=0;
    g_glGetIntegerv(GL_DEPTH_FUNC,&depth_function);
    if (depth_write && depth_function!=GL_ALWAYS && depth_function!=GL_NEVER && pass.depth_draws < 1000000) {
        ++pass.depth_draws;
        g_scene_depth_draw_count.fetch_add(1, std::memory_order_relaxed);
        if (pass.frames.size() > 128) pass.frames.clear();
        auto& frame = pass.frames[pass.fbo];
        const uint64_t now = GetTickCount64();
        if (frame.last_draw_ms && now - frame.last_draw_ms > 500) frame = {};
        if (frame.depth_draws < 1000000) ++frame.depth_draws;
        frame.last_draw_ms = now;
        if (frame.began_with_clear && !frame.has_camera) scene_depth_camera(frame);
    }
}

static void scene_depth_inspect_target(int draw_fbo, const SceneDepthFrame& frame, bool completed_frame);

void scene_depth_before_fbo_change(unsigned target, unsigned new_fbo) {
    if ((target != 0x8D40 /* GL_FRAMEBUFFER */ && target != 0x8CA9 /* GL_DRAW_FRAMEBUFFER */) ||
        !scene_depth_resolve()) return;
    int draw_fbo = -1;
    g_glGetIntegerv(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &draw_fbo);
    if (draw_fbo < 0 || static_cast<unsigned>(draw_fbo) == new_fbo) return;
    g_scene_pass_count.fetch_add(1, std::memory_order_relaxed);
    auto& pass = g_scene_passes[g_scene_symbol_context];
    const unsigned depth_draws = pass.fbo == draw_fbo ? pass.depth_draws : 0;
    pass.fbo = static_cast<int>(new_fbo);
    pass.depth_draws = 0;
    const unsigned bucket = !depth_draws ? 0 : depth_draws == 1 ? 1 :
        depth_draws < 4 ? 2 : depth_draws < 8 ? 3 : depth_draws < 16 ? 4 : 5;
    g_scene_pass_histogram[bucket].fetch_add(1, std::memory_order_relaxed);
    unsigned maximum = g_scene_pass_max.load(std::memory_order_relaxed);
    while (depth_draws > maximum && !g_scene_pass_max.compare_exchange_weak(
        maximum, depth_draws, std::memory_order_relaxed)) {}
    // Rebinding does not end a scene: the translator restores FBOs between
    // individual draws. Keep cumulative evidence until the next depth clear.
}

// No C++ objects require unwinding here: even a driver exception restores every
// GL binding/pack setting before the outer hook disables this feature.
static void scene_depth_read(int source, const int* viewport, float* pixels) {
    int read_fbo=0,pack_buffer=0,alignment=4,row=0,skip_rows=0,skip_pixels=0,swap=0;
    g_glGetIntegerv(0x8CAA,&read_fbo);
    g_glGetIntegerv(0x88ED,&pack_buffer);
    g_glGetIntegerv(GL_PACK_ALIGNMENT,&alignment);
    g_glGetIntegerv(GL_PACK_ROW_LENGTH,&row);
    g_glGetIntegerv(GL_PACK_SKIP_ROWS,&skip_rows);
    g_glGetIntegerv(GL_PACK_SKIP_PIXELS,&skip_pixels);
    g_glGetIntegerv(GL_PACK_SWAP_BYTES,&swap);
    __try {
        g_scene_bind_framebuffer(0x8CA8 /* GL_READ_FRAMEBUFFER */,source);
        g_scene_bind_buffer(0x88EB /* GL_PIXEL_PACK_BUFFER */,0);
        g_scene_pixel_store(GL_PACK_ALIGNMENT,4);
        g_scene_pixel_store(GL_PACK_ROW_LENGTH,0);
        g_scene_pixel_store(GL_PACK_SKIP_ROWS,0);
        g_scene_pixel_store(GL_PACK_SKIP_PIXELS,0);
        g_scene_pixel_store(GL_PACK_SWAP_BYTES,GL_FALSE);
        g_glReadPixels(viewport[0],viewport[1],viewport[2],viewport[3],GL_DEPTH_COMPONENT,GL_FLOAT,pixels);
    } __finally {
        g_scene_pixel_store(GL_PACK_ALIGNMENT,alignment);
        g_scene_pixel_store(GL_PACK_ROW_LENGTH,row);
        g_scene_pixel_store(GL_PACK_SKIP_ROWS,skip_rows);
        g_scene_pixel_store(GL_PACK_SKIP_PIXELS,skip_pixels);
        g_scene_pixel_store(GL_PACK_SWAP_BYTES,swap);
        g_scene_bind_buffer(0x88EB,pack_buffer);
        g_scene_bind_framebuffer(0x8CA8,read_fbo);
    }
}

static void scene_depth_inspect_target(int draw_fbo, const SceneDepthFrame& frame, bool completed_frame) {
    const uint64_t now=GetTickCount64();
    if (now<g_scene_capture_after_ms.load(std::memory_order_relaxed)) return;
    g_scene_candidate_count.fetch_add(1,std::memory_order_relaxed);
    if (!completed_frame || !frame.depth_draws || !frame.has_camera ||
        !scene_depth::fresh(frame.last_draw_ms,now)) {
        g_scene_reject_reason.fetch_or(frame.has_camera?1u:1024u,std::memory_order_relaxed);
        return;
    }
    int bits=0,type=GL_NONE,name=0,samples=0;
    if (g_scene_get_attachment) {
        const unsigned attachment=draw_fbo?0x8D00 /* GL_DEPTH_ATTACHMENT */:0x1801 /* GL_DEPTH */;
        g_scene_get_attachment(0x8CA9,attachment,0x8CD0,&type);
        if (type!=GL_NONE) {
            g_scene_get_attachment(0x8CA9,attachment,0x8216,&bits);
            if (draw_fbo) g_scene_get_attachment(0x8CA9,attachment,0x8CD1,&name);
        }
    }
    g_glGetIntegerv(0x80A9 /* GL_SAMPLES */,&samples);
    // glReadPixels cannot resolve a multisample FBO. Such images stay unknown;
    // color MRTs, independent read bindings and nondefault pack states are valid.
    const bool eligible=bits>=16 && samples==0;
    if (!eligible) g_scene_reject_reason.fetch_or((bits<16?2u:0u)|(samples?16u:0u),std::memory_order_relaxed);
    static thread_local uint64_t last_source_log=0;
    if (now-last_source_log>=3000) {
        last_source_log=now;
        LOG("[visibility-source] context=%p fbo=%d depth_bits=%d depth_type=0x%X depth_name=%d viewport=%d,%d,%d,%d draws=%u samples=%d gpu_camera=1 zero_to_one=%d eligible=%d",
            (void*)g_scene_symbol_context,draw_fbo,bits,type,name,frame.viewport[0],frame.viewport[1],
            frame.viewport[2],frame.viewport[3],frame.depth_draws,samples,(int)frame.zero_to_one,(int)eligible);
    }
    if (!eligible) return;
    uint64_t allowed_at=g_scene_capture_after_ms.load(std::memory_order_relaxed);
    if (now<allowed_at || !g_scene_capture_after_ms.compare_exchange_strong(allowed_at,now+16,std::memory_order_relaxed)) return;
    auto snapshot=std::make_shared<SceneDepthSnapshot>();
    snapshot->context=g_scene_symbol_context;snapshot->fbo=draw_fbo;
    snapshot->clear_depth=frame.clear_depth;snapshot->depth_bits=bits;snapshot->zero_to_one=frame.zero_to_one;
    snapshot->upper_left=frame.upper_left;
    std::copy(frame.viewport,frame.viewport+4,snapshot->viewport);
    std::copy(frame.range,frame.range+2,snapshot->depth_range);
    std::copy(frame.matrix,frame.matrix+16,snapshot->matrix);snapshot->has_camera=true;
    const int* viewport=frame.viewport;
    snapshot->stride=static_cast<std::size_t>(viewport[2]);
    snapshot->pixels.assign(snapshot->stride*viewport[3],std::numeric_limits<float>::quiet_NaN());
    g_scene_read_count.fetch_add(1,std::memory_order_relaxed);
    scene_depth_read(draw_fbo,viewport,snapshot->pixels.data());
    unsigned finite_pixels=0,surfaces=0;
    for (const float value:snapshot->pixels) {
        if (!std::isfinite(value) || value<0.f || value>1.f) continue;
        ++finite_pixels;
        if (std::fabs(value-snapshot->clear_depth)>.000001f) ++surfaces;
    }
    const uint64_t read_elapsed_ms = GetTickCount64() - now;
    // A full-frame synchronous depth read has taken over 100 ms on BlueStacks.
    // Bound its render-thread duty cycle to roughly 1/8 even when the user
    // explicitly enables this expensive visibility mode.
    const uint64_t cooldown_ms = (std::clamp)(read_elapsed_ms * 8, 250ULL, 1500ULL);
    const uint64_t next_capture_ms = now + cooldown_ms;
    uint64_t current_capture_ms = g_scene_capture_after_ms.load(std::memory_order_relaxed);
    while (current_capture_ms < next_capture_ms &&
           !g_scene_capture_after_ms.compare_exchange_weak(current_capture_ms, next_capture_ms,
               std::memory_order_relaxed)) {}
    const auto pixel_count=static_cast<unsigned>(snapshot->pixels.size());
    const bool read_ok=finite_pixels==pixel_count && surfaces>=64;
    static thread_local uint64_t last_read_log=0;
    if (now-last_read_log>=3000) {
        last_read_log=now;
        LOG("[visibility-capture] context=%p fbo=%d size=%dx%d finite=%u/%u surfaces=%u gpu_camera=1 clear=%.6f range=%.3f,%.3f read_ok=%d elapsed=%llums",
            (void*)snapshot->context,draw_fbo,viewport[2],viewport[3],finite_pixels,pixel_count,surfaces,
            snapshot->clear_depth,snapshot->depth_range[0],snapshot->depth_range[1],(int)read_ok,GetTickCount64()-now);
    }
    if (!read_ok) {g_scene_reject_reason.fetch_or(512,std::memory_order_relaxed);return;}
    snapshot->sampled_ms=(std::min)(frame.last_draw_ms,frame.camera_ms);
    std::shared_ptr<const SceneDepthSnapshot> published=std::move(snapshot);
    std::atomic_store_explicit(&g_scene_snapshot,std::move(published),std::memory_order_release);
    g_scene_publish_count.fetch_add(1,std::memory_order_relaxed);
}

void scene_depth_before_clear(unsigned mask, const float* clear_value) {
    if (!(mask & GL_DEPTH_BUFFER_BIT) || !scene_depth_resolve()) return;
    GLboolean depth_write = GL_FALSE;
    g_scene_get_boolean(GL_DEPTH_WRITEMASK, &depth_write);
    if (!depth_write) return; // The pending clear will not modify depth.
    g_scene_clear_count.fetch_add(1, std::memory_order_relaxed);
    int draw_fbo = -1, viewport[4]{};
    g_glGetIntegerv(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &draw_fbo);
    g_glGetIntegerv(GL_VIEWPORT, viewport);
    if (draw_fbo < 0) return;
    auto& pass = g_scene_passes[g_scene_symbol_context];
    auto& frame = pass.frames[draw_fbo];
    const int* covered = frame.has_camera ? frame.viewport : viewport;
    bool full_clear = true;
    if (g_scene_is_enabled(GL_SCISSOR_TEST)) {
        int scissor[4]{};
        g_glGetIntegerv(GL_SCISSOR_BOX, scissor);
        full_clear = scissor[0] <= covered[0] && scissor[1] <= covered[1] &&
            static_cast<int64_t>(scissor[0]) + scissor[2] >= static_cast<int64_t>(covered[0]) + covered[2] &&
            static_cast<int64_t>(scissor[1]) + scissor[3] >= static_cast<int64_t>(covered[1]) + covered[3];
    }
    const uint64_t now = GetTickCount64();
    const bool complete = full_clear && frame.began_with_clear && scene_depth::fresh(frame.last_draw_ms,now);
    // The previous scene is complete immediately before the next full depth
    // clear. Its camera/range come from its own original geometry draw.
    if (frame.depth_draws)
        scene_depth_inspect_target(draw_fbo, frame, complete);
    frame = {};
    frame.began_with_clear = full_clear;
    if (clear_value) frame.clear_depth=std::clamp(*clear_value,0.f,1.f);
    else g_glGetFloatv(GL_DEPTH_CLEAR_VALUE,&frame.clear_depth);
    if (pass.fbo == draw_fbo) pass.depth_draws = 0;
}

bool scene_depth_available() {
    const auto snapshot = std::atomic_load_explicit(&g_scene_snapshot, std::memory_order_acquire);
    const uint64_t now = GetTickCount64();
    const bool available = snapshot && snapshot->has_camera && scene_depth::fresh(snapshot->sampled_ms,now);
    static std::atomic<uint64_t> next_log{0};
    uint64_t log_at = next_log.load(std::memory_order_relaxed);
    if (now >= log_at && next_log.compare_exchange_strong(log_at, now + 3000, std::memory_order_relaxed)) {
        LOG("[visibility] notes=%llu passes=%llu candidates=%llu reads=%llu snapshots=%llu rejected=0x%X age=%llums available=%d",
            g_scene_note_count.load(), g_scene_pass_count.load(), g_scene_candidate_count.load(),
            g_scene_read_count.load(), g_scene_publish_count.load(),
            g_scene_reject_reason.exchange(0), snapshot ? now - snapshot->sampled_ms : 999999ULL, (int)available);
        LOG("[visibility-passes] depth_draws=%llu clears=%llu max=%u histogram(0,1,2-3,4-7,8-15,16+)=%llu,%llu,%llu,%llu,%llu,%llu",
            g_scene_depth_draw_count.load(), g_scene_clear_count.load(), g_scene_pass_max.load(),
            g_scene_pass_histogram[0].load(), g_scene_pass_histogram[1].load(),
            g_scene_pass_histogram[2].load(), g_scene_pass_histogram[3].load(),
            g_scene_pass_histogram[4].load(), g_scene_pass_histogram[5].load());
    }
    return available;
}

bool scene_camera_matrix(float out[16]) {
    if (!out) return false;
    std::fill(out,out+16,0.f);
    const auto snapshot=std::atomic_load_explicit(&g_scene_snapshot,std::memory_order_acquire);
    if (!snapshot || !snapshot->has_camera || !scene_depth::fresh(snapshot->sampled_ms,GetTickCount64())) return false;
    std::copy(snapshot->matrix,snapshot->matrix+16,out);
    return true;
}

SceneVisibility scene_visibility(const float* matrix, const Vector3* points,
                                std::size_t count, float screen_width, float screen_height) {
    if (!matrix || !points || !count || !std::isfinite(screen_width) ||
        !std::isfinite(screen_height) || screen_width<=0.f || screen_height<=0.f) return SceneVisibility::unknown;
    const auto snapshot=std::atomic_load_explicit(&g_scene_snapshot,std::memory_order_acquire);
    if (!snapshot || !snapshot->has_camera || !scene_depth::fresh(snapshot->sampled_ms,GetTickCount64()))
        return SceneVisibility::unknown;
    camera_projection::CameraFrame camera,current;
    if (!camera_projection::inspect(matrix,current,screen_width/screen_height) ||
        !camera_projection::inspect(snapshot->matrix,camera,screen_width/screen_height) ||
        len3(camera.eye-current.eye)>.5f || dot(camera.forward,current.forward)<.99f ||
        std::fabs(camera.focal_y/current.focal_y-1.f)>.08f) return SceneVisibility::unknown;
    const scene_depth::Image image{snapshot->viewport[2],snapshot->viewport[3],snapshot->stride,
        snapshot->pixels.data(),snapshot->matrix,snapshot->depth_range[0],snapshot->depth_range[1],
        snapshot->clear_depth,snapshot->depth_bits,snapshot->zero_to_one,snapshot->upper_left};
    switch (scene_depth::sample(image,points,count)) {
    case scene_depth::Visibility::visible:return SceneVisibility::visible;
    case scene_depth::Visibility::invisible:return SceneVisibility::invisible;
    default:return SceneVisibility::unknown;
    }
}

static void depth_probe_tick() {
    if (!g_glReadPixels) {
        HMODULE gl = GetModuleHandleA("opengl32.dll");
        if (!gl) return;
        g_glReadPixels = (void (APIENTRY*)(int,int,int,int,unsigned,unsigned,void*))
            gl_symbol("glReadPixels");
        g_glGetIntegerv = (void (APIENTRY*)(unsigned,int*)) gl_symbol("glGetIntegerv");
        if (!g_glReadPixels) return;
        LOG("[render] glReadPixels резолвнут");
    }
    if ((++s_probe_frame % 15) != 0) return;   // каждые ~15 кадров
    {
        static uint64_t s_chams_log = 0;
        if (GetTickCount64() > s_chams_log) {
            s_chams_log = GetTickCount64() + 3000;
            long cp = _InterlockedExchange((long*)&g_chams_passes, 0);
            LOG("[chams-v2] проходов:%ld broken=%d", cp, (int)g_chams_broken);
        }
    }
    int vp[4] = {};
    if (g_glGetIntegerv) g_glGetIntegerv(0x0BA2 /*GL_VIEWPORT*/, vp);   // x,y,w,h
    if (vp[2] < 100 || vp[3] < 100) return;
    int px[5] = { vp[0] + vp[2] / 2, vp[0] + vp[2] / 4, vp[0] + vp[2] * 3 / 4,
                  vp[0] + vp[2] / 2, vp[0] + vp[2] / 2 };
    int py[5] = { vp[1] + vp[3] / 2, vp[1] + vp[3] / 2, vp[1] + vp[3] / 2,
                  vp[1] + vp[3] / 4, vp[1] + vp[3] * 3 / 4 };
    int changed = 0;
    for (int i = 0; i < 5; i++) {
        float d = 1.f;
        g_glReadPixels(px[i], py[i], 1, 1, 0x1902 /*GL_DEPTH_COMPONENT*/, 0x1406 /*GL_FLOAT*/, &d);
        g_depth_probe[i] = d;
        if (s_prev_probe[i] >= 0.f && fabsf(s_prev_probe[i] - d) > 0.0005f) changed++;
        s_prev_probe[i] = d;
    }
    g_depth_alive = (changed >= 2) ? 1 : 0;
    static uint64_t s_log_gate = 0;
    if (GetTickCount64() > s_log_gate) {
        s_log_gate = GetTickCount64() + 3000;
        LOG("[render] depth vp=%dx%d probes=%.3f %.3f %.3f %.3f %.3f alive=%d",
            vp[2], vp[3], g_depth_probe[0], g_depth_probe[1], g_depth_probe[2],
            g_depth_probe[3], g_depth_probe[4], g_depth_alive);
    }
}
static bool g_gl_disabled = false; // после исключения в кадре — только оригинальный своп

volatile float* g_depth_probe_ptr = nullptr;   // внутри so2 (см. hpp-объявление)

static void vp_diag_log() {
    static uint64_t s_gate = 0;
    if (GetTickCount64() <= s_gate) return;
    s_gate = GetTickCount64() + 3000;
    LOG("[vp-live] GL-свопов:%ld DX-Present:%ld DX-Present1:%ld | UBO-выз:%ld VP:%ld | PM-мапов:%d | SCAN:hits=%ld addr=0x%llX стр/прох=%ld | возраст:%llums fwd=(%.2f,%.2f,%.2f) m15=%.1f | imgui vtx:%d menu:%d",
        (long)g_swap_total, (long)g_present_total, (long)g_present1_total,
        (long)g_vp_ubo_calls, (long)g_vp_ubo_seen,
        s_ubo_map_n, (long)g_vp_scan_hits,
        (unsigned long long)s_vp_addr.load(), (long)g_vp_scan_pages,
        (unsigned long long)(g_vp_live_ms ? GetTickCount64() - g_vp_live_ms : 999999),
        g_vp_live[3], g_vp_live[7], g_vp_live[11], g_vp_live[15],
        (long)g_imgui_vtx,
        (int)g_menu_open);
}

// гейт повторного входа: AV внутри фильтра порождал цепочку фильтр→LOG→AV→
// фильтр = STACK OVERFLOW (краши без лога). Первый вход логирует, дальше молчим
static volatile LONG s_in_exc_filter = 0;

static int ov_exc_filter(DWORD code, EXCEPTION_POINTERS* ep) {
    if (_InterlockedIncrement(&s_in_exc_filter) != 1) {
        _InterlockedDecrement(&s_in_exc_filter);
        return EXCEPTION_EXECUTE_HANDLER;
    }
    void* a = ep ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    HMODULE m = nullptr;
    char mname[64] = "?";
    if (a && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCSTR)a, &m))
        GetModuleFileNameA(m, mname, sizeof(mname));
    LOG("[render] overlay AV тег=0x%08lX @ %p [%s+0x%llX] code=0x%08lX",
        code, a, mname,
        m ? (unsigned long long)((uintptr_t)a - (uintptr_t)m) : 0ULL,
        (DWORD)(ep ? ep->ExceptionRecord->ExceptionCode : 0));
    // полный стек первых двух срабатываний — найти источник
    static LONG s_traced = 0;
    if (_InterlockedIncrement(&s_traced) <= 2) {
        CONTEXT* cx = ep ? ep->ContextRecord : nullptr;
        void* st[28] = {};
        USHORT n = 0;
        if (cx) { st[0] = (void*)cx->Rip; n = 1; }
        n += CaptureStackBackTrace(0, 27, st + n, nullptr);
        for (USHORT i = 0; i < n; i++) {
            HMODULE fm = nullptr;
            char fn[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)st[i], &fm))
                GetModuleFileNameA(fm, fn, MAX_PATH);
            const char* fb = fn;
            for (const char* p = fn; *p; p++) if (*p == '\\' || *p == '/') fb = p + 1;
            unsigned long fro = fm ? (unsigned long)((unsigned long long)st[i] - (unsigned long long)fm) : 0;
            LOG("  #%02u %s+0x%lX", (unsigned)i, fb, fro);
        }
    }
    _InterlockedDecrement(&s_in_exc_filter);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Validate the complete camera every frame; never publish failed reads.
static __declspec(noinline) bool vp_live_tick(uintptr_t addr, int* bad_ctr) {
    float m[16];
    const auto players = so2::nerest::cached_players();
    if (!vp_read_host(addr, m) || !vp_camera_owner(m, players)) {
        _InterlockedIncrement(&g_vp_seq);
        g_vp_live_ms = 0;
        _InterlockedIncrement(&g_vp_seq);
        return ++(*bad_ctr) <= 30;
    }
    *bad_ctr = 0;
    _InterlockedIncrement(&g_vp_seq);
    memcpy((void*)g_vp_live, m, sizeof(m));
    g_vp_live_ms = GetTickCount64();
    _InterlockedIncrement(&g_vp_seq);
    return true;
}

static BOOL gl_swap_body(HDC hdc) {
    _InterlockedIncrement(&g_swap_total);
    g_last_gl_frame = GetTickCount64();
    // новая копия DLL загрузилась — эта больше не рисует, только passthrough
    if (so2::nerest::g_stop) return g_orig_swap(hdc);
    if (g_gl_disabled) return g_orig_swap(hdc);
    if (!g_gl_inited) {
        if (!wglGetCurrentContext()) return g_orig_swap(hdc);
        HWND hwnd = WindowFromDC(hdc);
        if (!hwnd) return g_orig_swap(hdc);
        // мелкие/скрытые DC (сплэши, служебные контексты BlueStacks) пропускаем:
        // оверлей должен жить в большом видимом окне игры
        RECT rc;
        if (!GetClientRect(hwnd, &rc) || rc.right < 800 || rc.bottom < 500)
            return g_orig_swap(hdc);
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        plutonium::initialize();
        ImGui_ImplWin32_Init(hwnd);
        ImGui_ImplOpenGL3_Init("#version 130");
        skeet_background::init_gl();
        input_attach_window(hwnd);
        g_gl_inited = true;
        so2::g_depth_probe_ptr = g_depth_probe;
        g_imgui_ready = true;
        LOG("[render] ImGui GL3 init OK (hwnd=%p)", (void*)hwnd);
    }
    if ((g_chams_on || g_cfg.sky_color_enabled) && !g_orig_draw) chams_install();
    // Swap is the last boundary for scenes that never unbind their FBO or
    // enter a postprocess draw. Finish the previous scene BEFORE replacing its
    // player snapshot (and before ImGui changes the GL state).
    sky_finish_scene();
    chams_finish_scene();
    unity_chams::publish_frame();
    if (!g_orig_um4) vp_live_install();  // ретрай: юниформ-хук для живой VP
    vp_host_scan_start();
    // перечитываем матрицу по найденному адресу — каждый кадр, 64 байта.
    // Позиция камеры и форма проверяются на каждом кадре; осевой взгляд допустим.
    float direct_matrix[16]{};
    if (nerest::g_engine.camera_matrix(direct_matrix)) {
        _InterlockedIncrement(&g_vp_seq);
        memcpy(g_vp_live, direct_matrix, sizeof(direct_matrix));
        g_vp_live_ms = GetTickCount64();
        _InterlockedIncrement(&g_vp_seq);
    } else if (s_vp_addr && !vp_live_tick(s_vp_addr, &s_vp_addr_bad))
        s_vp_addr = 0;   // чужая/протухшая — host-sан найдёт новую
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    g_scene_readback_context = true;
    __try {
        overlay_frame();      // движение/меню/ESP — AV здесь гасим адресом,
                              // кадр продолжается (не выключаем оверлей)
    } __except (ov_exc_filter(GetExceptionCode(), GetExceptionInformation())) {}
    g_scene_readback_context = false;
    ImGui::Render();
    ch_overlay = true;
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    ch_overlay = false;
    g_imgui_vtx = ImGui::GetDrawData()->TotalVtxCount;   // diag: только здесь,
                                                          // в GL-потоке
    // Depth probes force GPU/CPU sync and are only useful for explicit diagnostics.
    // Normal overlay drawing does not read back the depth buffer.
    vp_diag_log();
    return g_orig_swap(hdc);
}

// Кадровый путь под SEH: исключение в ImGui/GL гасим, оверлей выключаем,
// эмулятор продолжает работать.
#ifdef _MSC_VER
static int gl_exc_filter(DWORD code, EXCEPTION_POINTERS* ep) {
    if (_InterlockedIncrement(&s_in_exc_filter) != 1) {
        _InterlockedDecrement(&s_in_exc_filter);
        return EXCEPTION_EXECUTE_HANDLER;   // уже внутри: молча гасим
    }
    void* a = ep ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    HMODULE m = nullptr;
    char mname[64] = "?";
    if (a && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCSTR)a, &m))
        GetModuleFileNameA(m, mname, sizeof(mname));
    LOG("[render] GL-кадр AV @ %p [%s+0x%llX] code=0x%08lX",
        a, mname, m ? (unsigned long long)((uintptr_t)a - (uintptr_t)m) : 0ULL, code);
    _InterlockedDecrement(&s_in_exc_filter);
    return EXCEPTION_EXECUTE_HANDLER;
}
static BOOL __stdcall hk_wglSwapBuffers(HDC hdc) {
    __try {
        return gl_swap_body(hdc);
    } __except (gl_exc_filter(GetExceptionCode(), GetExceptionInformation())) {
        if (!g_gl_disabled) {
            g_gl_disabled = true;
            g_gl_inited = false;
            g_imgui_ready = false;
            LOG("[render] EXCEPTION в GL-кадре (0x%08lX) — оверлей выключен, игра работает",
                (unsigned long)GetExceptionCode());
        }
        return g_orig_swap ? g_orig_swap(hdc) : TRUE;
    }
}
#else
static BOOL __stdcall hk_wglSwapBuffers(HDC hdc) { return gl_swap_body(hdc); }
#endif

static void* g_gl_hook_target = nullptr;   // для снятия при смене поколения DLL

bool install_gl_hook() {
    HMODULE opengl = GetModuleHandleW(L"opengl32.dll");
    if (!opengl) {
        LOG("[render] opengl32.dll не загружен (графика BlueStacks не OpenGL?)");
        return false;
    }
    void* target = (void*)GetProcAddress(opengl, "wglSwapBuffers");
    if (!target) return false;
    if (MH_CreateHook(target, (void*)hk_wglSwapBuffers, (void**)&g_orig_swap) != MH_OK)
        return false;
    if (MH_EnableHook(target) != MH_OK) return false;
    g_gl_hook_target = target;
    LOG("[render] wglSwapBuffers захучен @ %p", target);
    // ВАЖНО: gdi32!SwapBuffers НЕ хукать — opengl32!wglSwapBuffers и
    // gdi32!SwapBuffers форвардят друг в друга: хук обеих = бесконечная
    // рекурсия = STACK OVERFLOW (краш эмулятора в матче)
    return true;
}

bool unhook_gl_overlay() {
    chams_uninstall();
    if (!g_gl_hook_target) return false;
    MH_STATUS d = MH_DisableHook(g_gl_hook_target);
    MH_STATUS r = MH_RemoveHook(g_gl_hook_target);
    g_gl_hook_target = nullptr;
    g_gl_inited = false;
    LOG("[render] хук снят (поколение сменилось): disable=%d remove=%d", (int)d, (int)r);
    return true;
}

// ---------------- DX11 путь (фолбэк) ----------------
#ifdef SO2_DX_BACKEND
static ID3D11Device* g_d3d_device = nullptr;
static ID3D11DeviceContext* g_d3d_ctx = nullptr;
static ID3D11RenderTargetView* g_main_rtv = nullptr;
static bool g_dx_inited = false;

static void dx_create_rtv(IDXGISwapChain* sc) {
    ID3D11Texture2D* bb = nullptr;
    if (sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb) == S_OK) {
        if (g_main_rtv) { g_main_rtv->Release(); g_main_rtv = nullptr; }
        g_d3d_device->CreateRenderTargetView(bb, nullptr, &g_main_rtv);
        bb->Release();
    }
}

void dx_release_rtv() {
    if (g_main_rtv) { g_main_rtv->Release(); g_main_rtv = nullptr; }
}

static HRESULT __stdcall hk_present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    _InterlockedIncrement(&g_present_total);
    // GL-оверлей жив (свопы за последние 3с) — DX-кадр не трогаем: двойной
    // ImGui-бэкенд в одном контексте нельзя
    if (g_last_gl_frame && GetTickCount64() - g_last_gl_frame < 3000)
        return sc->Present(sync, flags);
    if (!g_dx_inited) {
        if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&g_d3d_device)))
            return sc->Present(sync, flags);
        g_d3d_device->GetImmediateContext(&g_d3d_ctx);
        DXGI_SWAP_CHAIN_DESC desc;
        sc->GetDesc(&desc);
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        plutonium::initialize();
        ImGui_ImplWin32_Init(desc.OutputWindow);
        ImGui_ImplDX11_Init(g_d3d_device, g_d3d_ctx);
        skeet_background::init_dx11(g_d3d_device);
        dx_create_rtv(sc);
        input_attach_window(desc.OutputWindow);
        g_dx_inited = true;
        g_imgui_ready = true;
        LOG("[render] ImGui DX11 init OK");
    }
    ID3D11RenderTargetView* rtv = g_main_rtv;
    if (!rtv) dx_create_rtv(sc), rtv = g_main_rtv;
    if (rtv) {
        g_d3d_ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        overlay_frame();
        ImGui::Render();
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        vp_diag_log();
    }
    return sc->Present(sync, flags);
}

// Present1-обёртка: 4-й аргумент (DXGI_PRESENT_PARAMETERS*) игнорируем
static HRESULT __stdcall hk_present1(IDXGISwapChain* sc, UINT sync, UINT flags, const void*) {
    _InterlockedIncrement(&g_present1_total);
    return hk_present(sc, sync, flags);
}

bool install_dxgi_hook() {
    // dummy device+swapchain => vtable IDXGISwapChain::Present (index 8)
    // + Present1 (DComposition-путь: Qt/WinStore презентуют через него)
    DXGI_RATIONAL r{ 60, 1 };
    DXGI_MODE_DESC mode{};
    mode.Width = 2; mode.Height = 2; mode.RefreshRate = r;
    mode.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    mode.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
    mode.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
    DXGI_SAMPLE_DESC samp{ 1, 0 };
    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2;
    scd.BufferDesc = mode;
    scd.SampleDesc = samp;
    scd.OutputWindow = GetForegroundWindow();
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    IDXGISwapChain* sc = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                               nullptr, 0, D3D11_SDK_VERSION, &scd,
                                               &sc, &g_d3d_device, nullptr, &g_d3d_ctx);
    if (FAILED(hr) || !sc) {
        LOG("[render] dummy D3D11 не создан: 0x%lX", (unsigned long)hr);
        return false;
    }
    void** vtbl = *(void***)sc;
    void* present = vtbl[8];
    // Present1 (DComposition-приложения): IDXGISwapChain1 vtable индекс 22
    void* present1 = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    if (sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1) == S_OK && sc1) {
        void** vtbl1 = *(void***)sc1;
        present1 = vtbl1[22];
        sc1->Release();
    }
    sc->Release(); // dummy не нужен: vtable живёт в модуле dxgi
    static HRESULT(__stdcall* orig_present)(IDXGISwapChain*, UINT, UINT) = nullptr;
    if (MH_CreateHook(present, (void*)hk_present, (void**)&orig_present) != MH_OK) return false;
    if (MH_EnableHook(present) != MH_OK) return false;
    LOG("[render] IDXGISwapChain::Present захучен @ %p", present);
    if (present1) {
        static HRESULT(__stdcall* orig_present1)(IDXGISwapChain*, UINT, UINT, const void*) = nullptr;
        if (MH_CreateHook(present1, (void*)hk_present1, (void**)&orig_present1) == MH_OK &&
            MH_EnableHook(present1) == MH_OK)
            LOG("[render] IDXGISwapChain1::Present1 захучен @ %p", present1);
    }
    return true;
}
#else
bool install_dxgi_hook() { return false; }
#endif

} // namespace so2
