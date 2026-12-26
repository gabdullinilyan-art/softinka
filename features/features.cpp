#include "features/features.hpp"
#include "mics/movement/bunnyhop.hpp"
#include "features/anti_aim/anti_aim.hpp"
#include "mics/assets/asset_bundles.hpp"
#include "visuals/world/world_lighting.hpp"
#include "visuals/grenades/grenade_prediction.hpp"
#include "mics/feedback/hit_feedback.hpp"
#include "mics/feedback/hit_hooks.hpp"
#include "mics/feedback/feedback_bridge.hpp"
#include "visuals/ui/plutonium_ui.hpp"
#include "visuals/esp/plutonium_esp.hpp"
#include "visuals/esp/radar_overlay.hpp"
#include "game/game_data.hpp"
#include "game/entity_tracker.hpp"
#include "visuals/camera/camera_projection.hpp"
#include "visuals/esp/player_screen_box.hpp"
#include "game/player_equipment.hpp"
#include "features/aim/aim_target.hpp"
#include "features/aim/aim_modes.hpp"
#include "features/aim/auto_fire_input.hpp"
#include "features/aim/auto_fire.hpp"
#include "mics/feedback/damage_bridge.hpp"
#include "features/aim/smooth_aim.hpp"
#include "game/entity_finder.hpp"
#include "game/world_finder.hpp"
#include "game/guest_bridge.hpp"
#include "features/aim/silent_bridge.hpp"
#include "features/aim/silent_assist_gate.hpp"
#include "visuals/visibility/visibility_bridge.hpp"
#include "mics/cosmetics/skin_bridge.hpp"
#include "mics/cosmetics/glove_bridge.hpp"
#include "visuals/chams/chams_bridge.hpp"
#include "visuals/esp/esp_visibility_hold.hpp"
#include "guest/skin/skin_catalog_libmain.h"
#include "guest/skin/skin_catalog_display.hpp"
#include "guest/damage/damage_protocol.h"
#include "guest/anti_aim/anti_aim_protocol.h"
#include "game/nerest_engine.hpp"
#include "visuals/render/renderer.hpp"   // живая VP-матрица из GL-хука
#include "core/common.hpp"

#include "imgui.h"
#include "core/il2cpp_api.hpp"
#include <cmath>
#include <cstdio>
#include <thread>
#include <mutex>
#include <atomic>
#include <fstream>
#include <sstream>
#include <chrono>
#include <array>
#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstring>
#include <limits>
#include <optional>

namespace so2 {
extern volatile long g_chams_draws, g_chams_candidates, g_chams_accepted, g_chams_passes;


extern volatile float* g_depth_probe_ptr;
extern volatile int g_chams_on, g_chams_lo, g_chams_hi, g_chams_broken;

Config g_cfg;
bool g_menu_open = false;
static bool g_grenade_throw_profile_ready = false;
static unsigned g_grenade_held_id = 0;
float g_scale_x = 1.f, g_scale_y = 1.f, g_host_w = 1920.f, g_host_h = 1080.f;
static std::mutex g_auto_fire_mouse_mutex;
static auto_fire_input::Pulse g_auto_fire_mouse;
static HANDLE g_auto_fire_watchdog_stop = nullptr;
static HANDLE g_auto_fire_watchdog_thread = nullptr;
static bool g_auto_fire_watchdog_stopping = false;
static bool g_auto_fire_mouse_fault = false;
static std::atomic<bool> g_auto_fire_os_down{false};
static std::atomic<std::uint64_t> g_auto_fire_sent_down{0};
static std::atomic<std::uint64_t> g_auto_fire_sent_up{0};
static std::atomic<std::uint64_t> g_auto_fire_down_failed{0};
static std::atomic<std::uint64_t> g_auto_fire_last_hold_ms{0};
static std::uint64_t g_auto_fire_down_ms = 0; // guarded by g_auto_fire_mouse_mutex
static const char* g_auto_fire_wait = "Выключено";
static auto_fire::Decision g_auto_fire_last;
static double g_auto_fire_frame_ms = 0.0;
static double g_auto_fire_frame_peak_ms = 0.0;

struct AutoFireFrameTimer {
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    ~AutoFireFrameTimer() {
        const double elapsed = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        g_auto_fire_frame_ms = elapsed;
        g_auto_fire_frame_peak_ms = std::max(g_auto_fire_frame_peak_ms, elapsed);
        static std::uint64_t next_log = 0;
        const auto now = GetTickCount64();
        if (g_cfg.auto_fire_enabled && now >= next_log) {
            next_log = now + 3000;
            LOG("[auto-fire] frame_ms=%.3f peak_ms=%.3f wait=%s candidates=%zu visible=%zu predicted=%zu best_damage=%d min=%d input_down=%llu input_up=%llu down_failed=%llu last_hold_ms=%llu",
                elapsed, g_auto_fire_frame_peak_ms, g_auto_fire_wait,
                g_auto_fire_last.candidates, g_auto_fire_last.visible_hitbox_points,
                g_auto_fire_last.predicted_points,
                g_auto_fire_last.highest_predicted_damage, g_cfg.auto_fire_min_damage,
                static_cast<unsigned long long>(g_auto_fire_sent_down.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_auto_fire_sent_up.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_auto_fire_down_failed.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_auto_fire_last_hold_ms.load(std::memory_order_relaxed)));
            g_auto_fire_frame_peak_ms = elapsed;
        }
    }
};

// Only the synthetic pulse owns these button-up events. A failed release
// disables further presses in this DLL generation, so a transient input
// failure cannot accumulate held clicks.
static void dispatch_auto_fire_locked(auto_fire_input::Action action,
                                      std::uint64_t now) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = action == auto_fire_input::Action::press
        ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    if (SendInput(1, &input, sizeof(input)) == 1) {
        g_auto_fire_mouse.dispatched(action, now);
        if (action == auto_fire_input::Action::press) {
            g_auto_fire_down_ms = now;
            g_auto_fire_sent_down.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_auto_fire_last_hold_ms.store(now >= g_auto_fire_down_ms
                ? now - g_auto_fire_down_ms : 0, std::memory_order_relaxed);
            g_auto_fire_sent_up.fetch_add(1, std::memory_order_relaxed);
        }
        g_auto_fire_os_down.store(action == auto_fire_input::Action::press,
                                  std::memory_order_release);
        return;
    }
    if (action == auto_fire_input::Action::press)
        g_auto_fire_down_failed.fetch_add(1, std::memory_order_relaxed);
    if (action == auto_fire_input::Action::release) {
        // A second Win32 path gives the button an up event even if SendInput
        // returned a transient failure. Do not issue another synthetic down.
        mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
        g_auto_fire_mouse.dispatched(action, now);
        g_auto_fire_os_down.store(false, std::memory_order_release);
        g_auto_fire_mouse_fault = true;
    }
}

static DWORD WINAPI auto_fire_watchdog_main(LPVOID) {
    for (;;) {
        const DWORD wait = WaitForSingleObject(g_auto_fire_watchdog_stop, 4);
        if (wait != WAIT_TIMEOUT) break;
        std::lock_guard<std::mutex> lock(g_auto_fire_mouse_mutex);
        const auto now = GetTickCount64();
        if (g_auto_fire_mouse.release_due(now))
            dispatch_auto_fire_locked(auto_fire_input::Action::release, now);
    }
    std::lock_guard<std::mutex> lock(g_auto_fire_mouse_mutex);
    if (g_auto_fire_mouse.down())
        dispatch_auto_fire_locked(auto_fire_input::Action::release,
                                  GetTickCount64());
    return 0;
}

bool start_auto_fire_watchdog() {
    std::lock_guard<std::mutex> lock(g_auto_fire_mouse_mutex);
    if (g_auto_fire_watchdog_stopping) return false;
    if (g_auto_fire_watchdog_thread) return true;
    g_auto_fire_watchdog_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_auto_fire_watchdog_stop) return false;
    g_auto_fire_watchdog_thread = CreateThread(
        nullptr, 0, auto_fire_watchdog_main, nullptr, 0, nullptr);
    if (!g_auto_fire_watchdog_thread) {
        CloseHandle(g_auto_fire_watchdog_stop);
        g_auto_fire_watchdog_stop = nullptr;
        return false;
    }
    return true;
}

bool shutdown_auto_fire_watchdog() {
    HANDLE thread = nullptr;
    HANDLE stop_event = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_auto_fire_mouse_mutex);
        g_auto_fire_watchdog_stopping = true;
        thread = g_auto_fire_watchdog_thread;
        stop_event = g_auto_fire_watchdog_stop;
    }
    stop_auto_fire();
    if (stop_event) SetEvent(stop_event);
    // The caller must not acknowledge a DLL generation handoff until this
    // worker has left DLL code and its handle has been joined.
    if (thread && WaitForSingleObject(thread, 2000) != WAIT_OBJECT_0)
        return false;
    std::lock_guard<std::mutex> lock(g_auto_fire_mouse_mutex);
    if (g_auto_fire_watchdog_thread) {
        CloseHandle(g_auto_fire_watchdog_thread);
        g_auto_fire_watchdog_thread = nullptr;
    }
    if (g_auto_fire_watchdog_stop) {
        CloseHandle(g_auto_fire_watchdog_stop);
        g_auto_fire_watchdog_stop = nullptr;
    }
    return !g_auto_fire_mouse.down();
}

static void drive_auto_fire(bool eligible, std::uint32_t owner, int bone,
                            bool force_release = false) {
    std::lock_guard<std::mutex> lock(g_auto_fire_mouse_mutex);
    const auto now = GetTickCount64();
    if (eligible && g_auto_fire_mouse_fault)
        g_auto_fire_wait = "Ошибка отправки кнопки мыши";
    else if (eligible && !g_auto_fire_watchdog_thread)
        g_auto_fire_wait = "Ожидание потока автострельбы";
    eligible = eligible && !g_auto_fire_watchdog_stopping &&
        !g_auto_fire_mouse_fault && g_auto_fire_watchdog_thread &&
        WaitForSingleObject(g_auto_fire_watchdog_thread, 0) == WAIT_TIMEOUT;
    const bool left_held = !g_auto_fire_mouse.down() &&
        (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const auto action = g_auto_fire_mouse.next(now, eligible, owner, bone,
                                               left_held, force_release);
    if (action == auto_fire_input::Action::none) return;
    dispatch_auto_fire_locked(action, now);
}

void stop_auto_fire() {
    drive_auto_fire(false, 0, 0, true);
}

void release_auto_fire_on_process_exit() {
    // Process termination has already stopped other threads. Avoid the mouse
    // mutex here: Windows may have killed its owner before DLL_PROCESS_DETACH.
    if (!g_auto_fire_os_down.exchange(false, std::memory_order_acq_rel)) return;
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = MOUSEEVENTF_LEFTUP;
    if (SendInput(1, &input, sizeof(input)) != 1)
        mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
}

// ---------------------------------------------------------------- конфиг
static void ini_write(const char* k, const std::string& v, std::string& out) {
    out += k; out += "="; out += v; out += "\n";
}
void Config::save() {
    std::string o;
    char b[64];
    auto f = [&](const char* k, float v) { snprintf(b, 64, "%f", v); ini_write(k, b, o); };
    auto i = [&](const char* k, int v)   { snprintf(b, 64, "%d", v);  ini_write(k, b, o); };
    auto bo = [&](const char* k, bool v) { ini_write(k, v ? "1" : "0", o); };
    bo("esp_enabled", esp_enabled); bo("esp_box", esp_box); bo("esp_skeleton_line", esp_skeleton_line);
    bo("esp_distance", esp_distance); bo("esp_name", esp_name); bo("esp_hpbar", esp_hpbar);
    bo("esp_snapline", esp_snapline); bo("esp_ignore_team", esp_ignore_team);
    i("esp_line_origin", esp_line_origin); f("esp_line_thickness", esp_line_thickness);
    bo("esp_line_custom_color", esp_line_custom_color);
    f("esp_line_color_0", esp_line_color[0]); f("esp_line_color_1", esp_line_color[1]);
    f("esp_line_color_2", esp_line_color[2]); f("esp_line_color_3", esp_line_color[3]);
    bo("esp_ignore_local", esp_ignore_local); f("esp_max_dist", esp_max_dist);
    f("esp_box_width", esp_box_width); i("esp_visibility_mode", esp_visibility_mode);
    bo("esp_visibility_check", esp_visibility_check);
    f("esp_visible_r", esp_visible_color[0]); f("esp_visible_g", esp_visible_color[1]);
    f("esp_visible_b", esp_visible_color[2]); f("esp_visible_a", esp_visible_color[3]);
    f("esp_invisible_r", esp_invisible_color[0]); f("esp_invisible_g", esp_invisible_color[1]);
    f("esp_invisible_b", esp_invisible_color[2]); f("esp_invisible_a", esp_invisible_color[3]);
    i("team_field", team_field); i("hp_field", hp_field);
    bo("aim_enabled", aim_enabled); bo("silent_aim", silent_aim);
    bo("auto_fire_enabled", auto_fire_enabled); bo("auto_wall_enabled", auto_wall_enabled);
    i("auto_fire_bone", auto_fire_bone); i("auto_fire_min_damage", auto_fire_min_damage);
    bo("skinchanger_enabled", skinchanger_enabled);
    i("glove_id", glove_id);
    for (std::size_t weapon_id = 0; weapon_id < skin_ids.size(); ++weapon_id)
        if (skin_ids[weapon_id] > 0)
            ini_write(("skin_id_" + std::to_string(weapon_id)).c_str(),
                      std::to_string(skin_ids[weapon_id]), o);
    f("aim_fov_px", aim_fov_px); f("silent_fov_px", silent_fov_px); f("aim_smooth", aim_smooth);
    i("aim_bone", aim_bone); i("silent_bone", silent_bone);
    bo("aim_draw_fov", aim_draw_fov); bo("aim_team_check", aim_team_check);
    f("aim_max_dist", aim_max_dist); f("aim_mouse_gain", aim_mouse_gain);
    i("aim_key", aim_key); i("aim_key2", aim_key2);
    bo("remove_spread", remove_spread); bo("recoil_control", recoil_control);
    bo("third_person", third_person); i("third_person_distance", third_person_distance);
    bo("bunnyhop_enabled", bunnyhop_enabled); f("bunnyhop_gain", bunnyhop_gain); f("bunnyhop_limit", bunnyhop_limit);
    bo("anti_aim_enabled", anti_aim_enabled); i("anti_aim_pitch_mode", anti_aim_pitch_mode);
    f("anti_aim_pitch_a", anti_aim_pitch_a); f("anti_aim_pitch_b", anti_aim_pitch_b);
    i("anti_aim_interval_ms", anti_aim_interval_ms);
    i("anti_aim_yaw_mode", anti_aim_yaw_mode);
    f("anti_aim_yaw_a", anti_aim_yaw_a); f("anti_aim_yaw_b", anti_aim_yaw_b);
    f("anti_aim_spin_dps", anti_aim_spin_dps);
    bo("sky_color_enabled", sky_color_enabled); f("sky_color_r", sky_color[0]);
    f("sky_color_g", sky_color[1]); f("sky_color_b", sky_color[2]);
    bo("night_mode", night_mode);
    f("night_sky", night_sky); f("night_equator", night_equator);
    f("night_ground", night_ground); f("night_sun", night_sun);
    f("night_reflection", night_reflection);
    f("night_tint_r", night_tint[0]); f("night_tint_g", night_tint[1]);
    f("night_tint_b", night_tint[2]);
    bo("ambient_overlay_enabled", ambient_overlay_enabled);
    f("ambient_overlay_r", ambient_overlay_color[0]);
    f("ambient_overlay_g", ambient_overlay_color[1]);
    f("ambient_overlay_b", ambient_overlay_color[2]);
    f("ambient_overlay_intensity", ambient_overlay_intensity);
    bo("ambient_overlay_pulse", ambient_overlay_pulse);
    f("ambient_overlay_pulse_speed", ambient_overlay_pulse_speed);
    bo("grenade_prediction", grenade_prediction);
    f("grenade_color_r", grenade_color[0]); f("grenade_color_g", grenade_color[1]);
    f("grenade_color_b", grenade_color[2]); f("grenade_color_a", grenade_color[3]);
    f("grenade_glow", grenade_glow);
    bo("chams", chams); bo("chams_team_check",chams_team_check); i("chams_lo", chams_lo); i("chams_hi", chams_hi);
    i("chams_material", chams_material); f("chams_cr", chams_color[0]);
    f("chams_cg", chams_color[1]); f("chams_cb", chams_color[2]);
    f("chams_strength", chams_strength);
    bo("chams_visible", chams_visible); bo("chams_hidden", chams_hidden);
    f("chams_vr", chams_visible_color[0]); f("chams_vg", chams_visible_color[1]); f("chams_vb", chams_visible_color[2]);
    f("aim_height", aim_height); bo("aim_visible_only", aim_visible_only);
    bo("radar_enabled", radar_enabled); f("radar_pos0", radar_pos[0]); f("radar_pos1", radar_pos[1]);
    f("radar_size", radar_size); f("radar_range", radar_range); i("radar_style", radar_style);
    bo("watermark", watermark);
    f("col_ally_0", col_ally[0]);
    f("col_ally_1", col_ally[1]);
    f("col_ally_2", col_ally[2]);
    f("col_ally_3", col_ally[3]);
    f("col_enemy_0", col_enemy[0]);
    f("col_enemy_1", col_enemy[1]);
    f("col_enemy_2", col_enemy[2]);
    f("col_enemy_3", col_enemy[3]);
    f("col_local_0", col_local[0]);
    f("col_local_1", col_local[1]);
    f("col_local_2", col_local[2]);
    f("col_local_3", col_local[3]);
    f("esp_thickness", esp_thickness); i("esp_box_style", esp_box_style);
    bo("esp_head_dot", esp_head_dot);
    f("chams_wire_thickness", chams_wire_thickness);
    bo("esp_gradient", esp_gradient);
    bo("esp_color_by_visibility", esp_color_by_visibility);
    f("esp_box_color_0", esp_box_color[0]);
    f("esp_box_color_1", esp_box_color[1]);
    f("esp_box_color_2", esp_box_color[2]);
    f("esp_box_color_3", esp_box_color[3]);

    bo("esp_armor", esp_armor);
    bo("esp_weapon", esp_weapon);
    bo("esp_distance_limit", esp_distance_limit);
    bo("chams_wire_discard", chams_wire_discard);
    bo("debug_hud", debug_hud);
    f("esp_outline_color_0", esp_outline_color[0]);
    f("esp_outline_color_1", esp_outline_color[1]);
    f("esp_outline_color_2", esp_outline_color[2]);
    f("esp_outline_color_3", esp_outline_color[3]);
    f("esp_skeleton_visible_0", esp_skeleton_visible[0]);
    f("esp_skeleton_visible_1", esp_skeleton_visible[1]);
    f("esp_skeleton_visible_2", esp_skeleton_visible[2]);
    f("esp_skeleton_visible_3", esp_skeleton_visible[3]);
    f("esp_skeleton_hidden_0", esp_skeleton_hidden[0]);
    f("esp_skeleton_hidden_1", esp_skeleton_hidden[1]);
    f("esp_skeleton_hidden_2", esp_skeleton_hidden[2]);
    f("esp_skeleton_hidden_3", esp_skeleton_hidden[3]);
    f("chams_fill_color_0", chams_fill_color[0]);
    f("chams_fill_color_1", chams_fill_color[1]);
    f("chams_fill_color_2", chams_fill_color[2]);
    f("chams_fill_color_3", chams_fill_color[3]);
    f("menu_accent_0", menu_accent[0]);
    f("menu_accent_1", menu_accent[1]);
    f("menu_accent_2", menu_accent[2]);

    bo("hits_markers", hits_markers); bo("hits_logs", hits_logs);
    bo("hits_particles", hits_particles);
    bo("hits_death_effect", hits_death_effect);
    bo("hits_death_ring", hits_death_ring);
    f("hits_log_size", hits_log_size);
    f("hits_log_duration", hits_log_duration);
    f("hits_log_mix", hits_log_mix);
    for (int channel = 0; channel < 4; ++channel) {
        f(("hits_log_color_a_" + std::to_string(channel)).c_str(), hits_log_color_a[channel]);
        f(("hits_log_color_b_" + std::to_string(channel)).c_str(), hits_log_color_b[channel]);
    }
    bo("hits_sound", hits_sound); f("hits_sound_vol", hits_sound_vol);
    i("hits_sound_hit_style", hits_sound_hit_style);
    i("hits_sound_kill_style", hits_sound_kill_style);
    bo("tracers_enabled", tracers_enabled); bo("tracer_mine_only", tracer_mine_only);
    f("tracer_color_0", tracer_color[0]); f("tracer_color_1", tracer_color[1]);
    f("tracer_color_2", tracer_color[2]); f("tracer_color_3", tracer_color[3]);
    i("tracer_mode", tracer_mode); f("tracer_lifetime", tracer_lifetime);
    f("tracer_thickness", tracer_thickness);
    bo("tracer_spark", tracer_spark); bo("tracer_fade", tracer_fade);

    ini_write("local_nick", local_nick, o);
    char hpbuf[32];
    snprintf(hpbuf, 32, "%llX", (unsigned long long)hp_addr);
    ini_write("hp_addr", hp_addr ? hpbuf : "0", o);
    std::ofstream(config_path()) << o;
}
void Config::load() {
    sky_color_enabled = false;
    // These controls are temporarily parked; old config files must not re-enable them.
    skinchanger_enabled = false;
    anti_aim_enabled = false;
    glove_id = -1;
    skin_ids.fill(-1);
    std::ifstream in(config_path());
    if (!in) return;
    bool line_thickness_loaded = false;
    std::string line;
    while (std::getline(in, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        auto fl = [&](const char* kk, float& t) { if (k == kk) t = (float)atof(v.c_str()); };
        auto in_ = [&](const char* kk, int& t)  { if (k == kk) t = atoi(v.c_str()); };
        auto bl = [&](const char* kk, bool& t)  { if (k == kk) t = v == "1"; };
        bl("esp_enabled", esp_enabled); bl("esp_box", esp_box); bl("esp_skeleton_line", esp_skeleton_line);
        bl("esp_distance", esp_distance); bl("esp_name", esp_name); bl("esp_hpbar", esp_hpbar);
        bl("esp_snapline", esp_snapline); bl("esp_ignore_team", esp_ignore_team);
        in_("esp_line_origin", esp_line_origin); fl("esp_line_thickness", esp_line_thickness);
        if (k == "esp_line_thickness") line_thickness_loaded = true;
        bl("esp_line_custom_color", esp_line_custom_color);
        fl("esp_line_color_0", esp_line_color[0]); fl("esp_line_color_1", esp_line_color[1]);
        fl("esp_line_color_2", esp_line_color[2]); fl("esp_line_color_3", esp_line_color[3]);
        bl("esp_ignore_local", esp_ignore_local); fl("esp_max_dist", esp_max_dist);
        fl("esp_box_width", esp_box_width); in_("esp_visibility_mode", esp_visibility_mode);
        bl("esp_visibility_check", esp_visibility_check);
        fl("esp_visible_r", esp_visible_color[0]); fl("esp_visible_g", esp_visible_color[1]);
        fl("esp_visible_b", esp_visible_color[2]); fl("esp_visible_a", esp_visible_color[3]);
        fl("esp_invisible_r", esp_invisible_color[0]); fl("esp_invisible_g", esp_invisible_color[1]);
        fl("esp_invisible_b", esp_invisible_color[2]); fl("esp_invisible_a", esp_invisible_color[3]);
        in_("team_field", team_field); in_("hp_field", hp_field);
        bl("aim_enabled", aim_enabled); bl("silent_aim", silent_aim);
        bl("auto_fire_enabled", auto_fire_enabled); bl("auto_wall_enabled", auto_wall_enabled);
        in_("auto_fire_bone", auto_fire_bone); in_("auto_fire_min_damage", auto_fire_min_damage);
        bl("skinchanger_enabled", skinchanger_enabled);
        in_("glove_id", glove_id);
        if (k.size() > 8 && k.compare(0, 8, "skin_id_") == 0) {
            unsigned weapon_id = 0;
            std::int32_t skin_id = -1;
            const auto key = std::from_chars(k.data() + 8, k.data() + k.size(), weapon_id);
            const auto value = std::from_chars(v.data(), v.data() + v.size(), skin_id);
            if (key.ec == std::errc{} && key.ptr == k.data() + k.size() &&
                value.ec == std::errc{} && value.ptr == v.data() + v.size() &&
                weapon_id < skin_ids.size() && skin_id > 0)
                skin_ids[weapon_id] = skin_id;
        }
        fl("aim_fov_px", aim_fov_px); fl("silent_fov_px", silent_fov_px); fl("aim_smooth", aim_smooth);
        in_("aim_bone", aim_bone); in_("silent_bone", silent_bone);
        bl("aim_draw_fov", aim_draw_fov); bl("aim_team_check", aim_team_check);
        fl("aim_max_dist", aim_max_dist); fl("aim_mouse_gain", aim_mouse_gain);
        in_("aim_key", aim_key); in_("aim_key2", aim_key2);
        bl("remove_spread", remove_spread); bl("recoil_control", recoil_control);
        bl("third_person", third_person); in_("third_person_distance", third_person_distance);
        bl("bunnyhop_enabled", bunnyhop_enabled); fl("bunnyhop_gain", bunnyhop_gain); fl("bunnyhop_limit", bunnyhop_limit);
        bl("anti_aim_enabled", anti_aim_enabled); in_("anti_aim_pitch_mode", anti_aim_pitch_mode);
        fl("anti_aim_pitch_a", anti_aim_pitch_a); fl("anti_aim_pitch_b", anti_aim_pitch_b);
        in_("anti_aim_interval_ms", anti_aim_interval_ms);
        in_("anti_aim_yaw_mode", anti_aim_yaw_mode);
        fl("anti_aim_yaw_a", anti_aim_yaw_a); fl("anti_aim_yaw_b", anti_aim_yaw_b);
        fl("anti_aim_spin_dps", anti_aim_spin_dps);
        bl("sky_color_enabled", sky_color_enabled); fl("sky_color_r", sky_color[0]);
        fl("sky_color_g", sky_color[1]); fl("sky_color_b", sky_color[2]);
        bl("night_mode", night_mode);
        fl("night_sky", night_sky); fl("night_equator", night_equator);
        fl("night_ground", night_ground); fl("night_sun", night_sun);
        fl("night_reflection", night_reflection);
        fl("night_tint_r", night_tint[0]); fl("night_tint_g", night_tint[1]);
        fl("night_tint_b", night_tint[2]);
        bl("ambient_overlay_enabled", ambient_overlay_enabled);
        fl("ambient_overlay_r", ambient_overlay_color[0]);
        fl("ambient_overlay_g", ambient_overlay_color[1]);
        fl("ambient_overlay_b", ambient_overlay_color[2]);
        fl("ambient_overlay_intensity", ambient_overlay_intensity);
        bl("ambient_overlay_pulse", ambient_overlay_pulse);
        fl("ambient_overlay_pulse_speed", ambient_overlay_pulse_speed);
        bl("grenade_prediction", grenade_prediction);
        fl("grenade_color_r", grenade_color[0]); fl("grenade_color_g", grenade_color[1]);
        fl("grenade_color_b", grenade_color[2]); fl("grenade_color_a", grenade_color[3]);
        fl("grenade_glow", grenade_glow);
        bl("chams", chams); bl("chams_team_check",chams_team_check); in_("chams_lo", chams_lo); in_("chams_hi", chams_hi);
        in_("chams_material", chams_material); fl("chams_cr", chams_color[0]);
        fl("chams_cg", chams_color[1]); fl("chams_cb", chams_color[2]);
        fl("chams_strength", chams_strength);
        bl("chams_visible", chams_visible); bl("chams_hidden", chams_hidden);
        fl("chams_vr", chams_visible_color[0]); fl("chams_vg", chams_visible_color[1]); fl("chams_vb", chams_visible_color[2]);
        fl("aim_height", aim_height); bl("aim_visible_only", aim_visible_only);
        bl("radar_enabled", radar_enabled); fl("radar_pos0", radar_pos[0]); fl("radar_pos1", radar_pos[1]);
        fl("radar_size", radar_size); fl("radar_range", radar_range); in_("radar_style", radar_style);
        bl("watermark", watermark);
        fl("col_ally_0", col_ally[0]);
        fl("col_ally_1", col_ally[1]);
        fl("col_ally_2", col_ally[2]);
        fl("col_ally_3", col_ally[3]);
        fl("col_enemy_0", col_enemy[0]);
        fl("col_enemy_1", col_enemy[1]);
        fl("col_enemy_2", col_enemy[2]);
        fl("col_enemy_3", col_enemy[3]);
        fl("col_local_0", col_local[0]);
        fl("col_local_1", col_local[1]);
        fl("col_local_2", col_local[2]);
        fl("col_local_3", col_local[3]);
        fl("esp_thickness", esp_thickness); in_("esp_box_style", esp_box_style);
        bl("esp_head_dot", esp_head_dot);
        fl("chams_wire_thickness", chams_wire_thickness);
        bl("esp_gradient", esp_gradient);
        bl("esp_color_by_visibility", esp_color_by_visibility);
        fl("esp_box_color_0", esp_box_color[0]);
        fl("esp_box_color_1", esp_box_color[1]);
        fl("esp_box_color_2", esp_box_color[2]);
        fl("esp_box_color_3", esp_box_color[3]);

        bl("esp_armor", esp_armor);
        bl("esp_weapon", esp_weapon);
        bl("esp_distance_limit", esp_distance_limit);
        bl("chams_wire_discard", chams_wire_discard);
        bl("debug_hud", debug_hud);
        fl("esp_outline_color_0", esp_outline_color[0]);
        fl("esp_outline_color_1", esp_outline_color[1]);
        fl("esp_outline_color_2", esp_outline_color[2]);
        fl("esp_outline_color_3", esp_outline_color[3]);
        fl("esp_skeleton_visible_0", esp_skeleton_visible[0]);
        fl("esp_skeleton_visible_1", esp_skeleton_visible[1]);
        fl("esp_skeleton_visible_2", esp_skeleton_visible[2]);
        fl("esp_skeleton_visible_3", esp_skeleton_visible[3]);
        fl("esp_skeleton_hidden_0", esp_skeleton_hidden[0]);
        fl("esp_skeleton_hidden_1", esp_skeleton_hidden[1]);
        fl("esp_skeleton_hidden_2", esp_skeleton_hidden[2]);
        fl("esp_skeleton_hidden_3", esp_skeleton_hidden[3]);
        fl("chams_fill_color_0", chams_fill_color[0]);
        fl("chams_fill_color_1", chams_fill_color[1]);
        fl("chams_fill_color_2", chams_fill_color[2]);
        fl("chams_fill_color_3", chams_fill_color[3]);
        fl("menu_accent_0", menu_accent[0]);
        fl("menu_accent_1", menu_accent[1]);
        fl("menu_accent_2", menu_accent[2]);

        bl("hits_markers", hits_markers); bl("hits_logs", hits_logs);
        bl("hits_particles", hits_particles);
        bl("hits_death_effect", hits_death_effect);
        bl("hits_death_ring", hits_death_ring);
        fl("hits_log_size", hits_log_size);
        fl("hits_log_duration", hits_log_duration);
        fl("hits_log_mix", hits_log_mix);
        for (int channel = 0; channel < 4; ++channel) {
            fl(("hits_log_color_a_" + std::to_string(channel)).c_str(), hits_log_color_a[channel]);
            fl(("hits_log_color_b_" + std::to_string(channel)).c_str(), hits_log_color_b[channel]);
        }
        bl("hits_sound", hits_sound); fl("hits_sound_vol", hits_sound_vol);
        in_("hits_sound_hit_style", hits_sound_hit_style);
        in_("hits_sound_kill_style", hits_sound_kill_style);
        bl("tracers_enabled", tracers_enabled); bl("tracer_mine_only", tracer_mine_only);
        fl("tracer_color_0", tracer_color[0]); fl("tracer_color_1", tracer_color[1]);
        fl("tracer_color_2", tracer_color[2]); fl("tracer_color_3", tracer_color[3]);
        in_("tracer_mode", tracer_mode); fl("tracer_lifetime", tracer_lifetime);
        fl("tracer_thickness", tracer_thickness);
        bl("tracer_spark", tracer_spark); bl("tracer_fade", tracer_fade);

        if (k == "local_nick") {
            strncpy(g_cfg.local_nick, v.c_str(), 23);
            g_cfg.local_nick[23] = 0;
        }
        if (k == "hp_addr") hp_addr = strtoull(v.c_str(), nullptr, 16);
    }
    /* Legacy framebuffer recolouring could affect matching world textures.
     * Sky selection now uses a Unity Material on the main camera. */
    sky_color_enabled = false;
    skinchanger_enabled = false;
    anti_aim_enabled = false;
    third_person_distance = nerest::clamp_third_person_distance(third_person_distance);
    auto bounded = [](float v, float lo, float hi, float fallback) {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
    };
    chams_material = std::clamp(chams_material,0,4);
    bunnyhop_gain = bounded(bunnyhop_gain, 0.f, 100.f, 35.f);
    bunnyhop_limit = bounded(bunnyhop_limit, 5.f, 40.f, 18.f);
    anti_aim_pitch_mode = std::clamp(anti_aim_pitch_mode, 1, 2);
    hits_sound_vol = bounded(hits_sound_vol, 0.f, 1.f, 0.5f);
    hits_sound_hit_style = std::clamp(hits_sound_hit_style, 0, 4);
    hits_sound_kill_style = std::clamp(hits_sound_kill_style, 0, 4);
    hits_log_size = bounded(hits_log_size, 10.f, 26.f, 13.f);
    hits_log_duration = bounded(hits_log_duration, 1.f, 8.f, 4.f);
    hits_log_mix = bounded(hits_log_mix, 0.f, .5f, 0.f);
    for (float& channel : hits_log_color_a) channel = bounded(channel, 0.f, 1.f, 1.f);
    for (float& channel : hits_log_color_b) channel = bounded(channel, 0.f, 1.f, 1.f);
    tracer_mode = std::clamp(tracer_mode, 0, 1);
    tracer_lifetime = bounded(tracer_lifetime, .08f, 3.f, .34f);
    tracer_thickness = bounded(tracer_thickness, .5f, 8.f, 2.f);
    radar_style = std::clamp(radar_style, 0, 2);
    radar_size = bounded(radar_size, 80.f, 500.f, 180.f);
    radar_range = bounded(radar_range, 20.f, 300.f, 80.f);
    radar_pos[0] = bounded(radar_pos[0], 0.f, 4096.f, 40.f);
    radar_pos[1] = bounded(radar_pos[1], 0.f, 4096.f, 40.f);
    for (float& channel : ambient_overlay_color)
        channel = bounded(channel, 0.f, 1.f, .5f);
    ambient_overlay_intensity = bounded(ambient_overlay_intensity, 0.f, .85f, .12f);
    ambient_overlay_pulse_speed = bounded(ambient_overlay_pulse_speed, .5f, 5.f, 1.5f);
    anti_aim_pitch_a = bounded(anti_aim_pitch_a, -89.f, 89.f, -80.f);
    anti_aim_pitch_b = bounded(anti_aim_pitch_b, -89.f, 89.f, 80.f);
    anti_aim_interval_ms = std::clamp(anti_aim_interval_ms, 50, 1000);
    anti_aim_yaw_mode = std::clamp(anti_aim_yaw_mode, 0, 3);
    anti_aim_yaw_a = bounded(anti_aim_yaw_a, -180.f, 180.f, -120.f);
    anti_aim_yaw_b = bounded(anti_aim_yaw_b, -180.f, 180.f, 120.f);
    anti_aim_spin_dps = bounded(anti_aim_spin_dps, -720.f, 720.f, 360.f);
    chams_strength = bounded(chams_strength,0.f,1.f,.85f);
    chams_lo = std::clamp(chams_lo,100,5000);
    if (chams_hi <= chams_lo) { chams_lo=4000; chams_hi=4800; }
    chams_hi = std::clamp(chams_hi,chams_lo+1,8000);
    for(float& c:chams_color) c=bounded(c,0.f,1.f,1.f);
    for(float& c:chams_visible_color) c=bounded(c,0.f,1.f,1.f);
    for(float& c:sky_color) c=bounded(c,0.f,1.f,.5f);
    aim_fov_px = bounded(aim_fov_px, 10.f, 1200.f, 120.f);
    silent_fov_px = bounded(silent_fov_px, 10.f, 1200.f, 1200.f);
    aim_smooth = bounded(aim_smooth, 1.f, 30.f, 6.f);
    aim_max_dist = bounded(aim_max_dist, 1.f, 1000.f, 200.f);
    aim_mouse_gain = bounded(aim_mouse_gain, .05f, 5.f, 1.f);
    aim_bone = std::clamp(aim_bone, 0, static_cast<int>(aim_target::Bone::nearest));
    silent_bone = std::clamp(silent_bone, 0, static_cast<int>(aim_target::Bone::nearest));
    auto_fire_bone = std::clamp(auto_fire_bone, 0, static_cast<int>(aim_target::Bone::nearest));
    auto_fire_min_damage = std::clamp(auto_fire_min_damage, 1, 200);
    aim_key = std::clamp(aim_key, 1, 254);
    aim_key2 = std::clamp(aim_key2, 0, 254);
    esp_max_dist = bounded(esp_max_dist, 20.f, 1000.f, 1000.f);
    if (esp_color_by_visibility) esp_visibility_check = true;
    esp_box_width = bounded(esp_box_width, .15f, .65f, .34f);
    esp_box_style = std::clamp(esp_box_style, 0, 1);
    esp_visibility_mode = std::clamp(esp_visibility_mode, 0, 2);
    esp_line_origin = std::clamp(esp_line_origin, 0, 2);
    if (!line_thickness_loaded)
        esp_line_thickness = 1.f + bounded(esp_thickness, 1.f, 10.f, 1.f) / 5.f;
    esp_line_thickness = bounded(esp_line_thickness, .5f, 5.f, 1.2f);
    for (float& channel : esp_line_color) channel = bounded(channel, 0.f, 1.f, 1.f);
    if (glove_id > 0 && !skin_display::skin_display_is_glove(glove_id)) glove_id = -1;
    if (glove_id < -1) glove_id = -1;
    for (float& channel : esp_visible_color) channel = bounded(channel, 0.f, 1.f, 1.f);
    for (float& channel : esp_invisible_color) channel = bounded(channel, 0.f, 1.f, 1.f);
    for(float& channel : esp_box_color) channel=bounded(channel,0.f,1.f,1.f);
    for(float& channel : col_ally) channel=bounded(channel,0.f,1.f,1.f);
    for(float& channel : col_enemy) channel=bounded(channel,0.f,1.f,1.f);
    for(float& channel : col_local) channel=bounded(channel,0.f,1.f,1.f);
    esp_thickness = bounded(esp_thickness,1.f,10.f,1.f);
    chams_wire_thickness = bounded(chams_wire_thickness,0.f,800.f,100.f);
    for(float& channel : esp_outline_color) channel=bounded(channel,0.f,1.f,1.f);
    for(float& channel : esp_skeleton_visible) channel=bounded(channel,0.f,1.f,1.f);
    for(float& channel : esp_skeleton_hidden) channel=bounded(channel,0.f,1.f,1.f);
    for(float& channel : chams_fill_color) channel=bounded(channel,0.f,1.f,1.f);
    for(float& channel : menu_accent) channel=bounded(channel,0.f,1.f,1.f);
    // The old menu wrote its gold default to config.ini. Move that unchanged
    // default to the reference menu's lime accent while keeping custom colors.
    if (std::fabs(menu_accent[0]-1.f)<.00001f &&
        std::fabs(menu_accent[1]-211.f/255.f)<.00001f &&
        std::fabs(menu_accent[2]-145.f/255.f)<.00001f) {
        menu_accent[0]=141.f/255.f;
        menu_accent[1]=188.f/255.f;
        menu_accent[2]=0.f;
    }
    nerest::g_engine.set_skeleton(esp_skeleton_line);
    nerest::g_engine.set_third_person(third_person);
    nerest::g_engine.set_third_person_distance(third_person_distance);
}

// ---------------------------------------------------------------- helpers
static ImU32 to_u32(const float* c) {
    return IM_COL32((int)(c[0] * 255), (int)(c[1] * 255), (int)(c[2] * 255), (int)(c[3] * 255));
}

// чтение HP (int32, 4 bytes — как в CE) по адресу из конфига, под SEH
float read_hp() {
    if (!g_cfg.hp_addr) return -1.f;
#ifdef _MSC_VER
    __try {
        return (float)*(const int*)g_cfg.hp_addr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1.f;
    }
#else
    if (!ptr_readable((void*)g_cfg.hp_addr, 4)) return -1.f;
    return (float)*(const int*)g_cfg.hp_addr;
#endif
}

static int ent_team(const PlayerEnt& p) {
    if (p.u16[0] == 0 && p.u16[1] == 0 && p.u16[2] == 0 && p.u16[3] == 0) return -1;
    return g_cfg.team_field >= 0 && g_cfg.team_field < 6 ? p.u16[g_cfg.team_field] : -1;
}
static float ent_hp(const PlayerEnt& p) {
    if (g_cfg.hp_field >= 0 && g_cfg.hp_field < 6) return (float)p.u16[g_cfg.hp_field];
    return p.sfloat;
}

static ImU32 ent_color(const PlayerEnt& p, const PlayerEnt* local) {
    if (p.is_local) return to_u32(g_cfg.col_local);
    if (local && g_cfg.esp_ignore_team) {
        int t1 = ent_team(p), t2 = ent_team(*local);
        if (t1 >= 0 && t1 == t2) return to_u32(g_cfg.col_ally);
        return to_u32(g_cfg.col_enemy);
    }
    return to_u32(g_cfg.col_enemy);
}

static bool esp_visibility_allowed(SceneVisibility visibility) {
    if (!g_cfg.esp_visibility_check || g_cfg.esp_visibility_mode == 0) return true;
    if (visibility == SceneVisibility::unknown) return false;
    return g_cfg.esp_visibility_mode == 1
        ? visibility == SceneVisibility::visible
        : visibility == SceneVisibility::invisible;
}

static ImU32 visibility_color(SceneVisibility visibility, ImU32 fallback) {
    if(!g_cfg.esp_color_by_visibility) return to_u32(g_cfg.esp_box_color);
    if (visibility == SceneVisibility::visible) return to_u32(g_cfg.esp_visible_color);
    if (visibility == SceneVisibility::invisible) return to_u32(g_cfg.esp_invisible_color);
    return to_u32(g_cfg.esp_box_color);
}

static ImU32 with_alpha(ImU32 color, int alpha) {
    return (color & 0x00FFFFFFu) | (static_cast<ImU32>(std::clamp(alpha, 0, 255)) << 24);
}

static ImU32 esp_color(const nerest::Player& player, int local_team,
                       SceneVisibility visibility) {
    if(!g_cfg.esp_color_by_visibility) return to_u32(g_cfg.esp_box_color);
    if (player.local) return to_u32(g_cfg.col_local);
    if (visibility == SceneVisibility::visible) return to_u32(g_cfg.esp_visible_color);
    if (visibility == SceneVisibility::invisible) return to_u32(g_cfg.esp_invisible_color);
    return to_u32(g_cfg.esp_box_color); // Unknown line of sight has a neutral color.
}

static ImU32 skeleton_color(SceneVisibility visibility) {
    if (!g_cfg.esp_color_by_visibility) return to_u32(g_cfg.esp_skeleton_visible);
    if (visibility == SceneVisibility::visible) return to_u32(g_cfg.esp_skeleton_visible);
    if (visibility == SceneVisibility::invisible) return to_u32(g_cfg.esp_skeleton_hidden);
    return to_u32(g_cfg.esp_box_color);
}

// ---------------------------------------------------------------- ESP
void draw_esp(GameData& gd) {
    // Once the authoritative reader is ready it owns ESP, including empty snapshots.
    if (nerest::g_engine.ready()) return;
    if (!g_cfg.esp_enabled) return;
    const GameSnap& s = gd.snap();
    if (!s.valid) return;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const PlayerEnt* local = s.local_index >= 0 ? &s.players[s.local_index] : nullptr;
    float visibility_vp[16]{};
    for (int col = 0; col < 4; ++col) for (int row = 0; row < 4; ++row)
        for (int k = 0; k < 4; ++k)
            visibility_vp[row + col * 4] += s.proj.get(row, k) * s.view.get(k, col);
    for (auto& p : s.players) {
        if (g_cfg.esp_ignore_local && p.is_local) continue;
        if (g_cfg.esp_ignore_team && local && ent_team(p)>=0 && ent_team(p)==ent_team(*local)) continue;
        if ((g_cfg.esp_distance_limit && p.dist > g_cfg.esp_max_dist) || p.dist < 0.1f) continue;
        // This legacy snapshot has no validated guest PID or actor generation.
        // It must not infer occlusion from a GL depth pass containing the viewmodel.
        const SceneVisibility visibility = SceneVisibility::unknown;
        if (!esp_visibility_allowed(visibility)) continue;
        const ImU32 col = visibility_color(visibility, ent_color(p, local));

        camera_projection::ScreenBox box;
        auto project_point = [&](Vector3 world, camera_projection::ScreenPoint& point) {
            return camera_projection::project(visibility_vp,world,g_host_w,g_host_h,point);
        };
        if (!camera_projection::player_box(p.pos,p.head.y,{}, {1.f,0.f,0.f},
                g_host_w,g_host_h,g_cfg.esp_box_width,project_point,box)) continue;
        const ImVec2 a(box.left,box.top),b(box.right,box.bottom);
        plutonium::box(dl,a,b,col,g_cfg);
        plutonium::labels(dl,a,b,col,p.name.c_str(),ent_hp(p),-1.f,p.dist,g_cfg,g_host_w,nullptr,100.f,g_host_h);

    }
}

// ---------------------------------------------------------------- радар
static void paint_radar(const std::array<radar_overlay::Point, 64>& points,
                        std::size_t count) {
    radar_overlay::draw(ImGui::GetBackgroundDrawList(),
        {g_cfg.radar_pos[0], g_cfg.radar_pos[1], g_cfg.radar_size,
         g_cfg.radar_range, g_cfg.radar_style, to_u32(g_cfg.col_local)},
        points.data(), count);
}

static bool draw_tracked_radar() {
    std::array<radar_overlay::Point, 64> points{};
    std::size_t count = 0;
    std::uint64_t published_ms = 0;
    bool in_match = false;
    const auto players = nerest::cached_players(&published_ms, &in_match);
    const auto now = GetTickCount64();
    if (in_match && published_ms && now >= published_ms &&
        now - published_ms <= 250) {
        const nerest::Player* self = nullptr;
        for (const auto& player : players) {
            if (!player.local || !player.alive || !player.hp) continue;
            if (self) return false; // identity неоднозначна
            self = &player;
        }
        if (!self) return false;
        for (const auto& player : players) {
            if (&player == self || !player.alive ||
                (player.health_valid && !player.hp) || count == points.size())
                continue;
            points[count++] = {player.x - self->x, player.z - self->z,
                player.team == self->team ? to_u32(g_cfg.col_ally)
                                          : to_u32(g_cfg.col_enemy)};
        }
        paint_radar(points, count);
        return true;
    }

    if (!gb::ready()) return false;
    const auto guest_players = gb::players();
    const gb::Player* self = nullptr;
    for (const auto& player : guest_players) {
        if (!player.local || player.hp_raw <= 0) continue;
        if (self) return false;
        self = &player;
    }
    if (!self) return false;
    for (const auto& player : guest_players) {
        if (&player == self || player.hp_raw <= 0 || count == points.size())
            continue;
        points[count++] = {player.x - self->x, player.z - self->z,
            player.team == self->team ? to_u32(g_cfg.col_ally)
                                      : to_u32(g_cfg.col_enemy)};
    }
    paint_radar(points, count);
    return true;
}

void draw_radar(GameData& gd) {
    if (!g_cfg.radar_enabled) return;
    // ARM player snapshots are the primary source; native GameSnap is a fallback.
    if (draw_tracked_radar()) return;
    const GameSnap& snap = gd.snap();
    if (!snap.valid || snap.local_index < 0 ||
        static_cast<std::size_t>(snap.local_index) >= snap.players.size())
        return;
    const PlayerEnt& self = snap.players[static_cast<std::size_t>(snap.local_index)];
    if (!self.is_local) return;
    const float yaw = atan2f(-snap.view.get(2, 0), snap.view.get(0, 0));
    const float cs = cosf(yaw), sn = sinf(yaw);
    std::array<radar_overlay::Point, 64> points{};
    std::size_t count = 0;
    for (const auto& player : snap.players) {
        if (player.is_local || ent_hp(player) <= 0.f || count == points.size())
            continue;
        const Vector3 delta = player.pos - self.pos;
        const float forward = delta.x * cs + delta.z * sn;
        const float right = -delta.x * sn + delta.z * cs;
        points[count++] = {right, forward, ent_color(player, &self)};
    }
    paint_radar(points, count);
}

// ---------------------------------------------------------------- aimbot
struct AutoFirePredictionContext {
    auto_fire::WeaponDamageProfile profile{};
};

static std::optional<visibility_bridge::WallScope> current_wall_scope(
    const nerest::Player& local, const auto_fire::WeaponDamageProfile& profile) {
    if (!g_cfg.auto_wall_enabled || !g_cfg.auto_fire_enabled ||
        !g_cfg.silent_aim || !local.local || !local.weapon_valid ||
        !local.ake_ptr || !local.weapon_part || !local.weapon_object ||
        profile.guest_pid != local.guest_pid ||
        profile.weapon_id != local.weapon_id ||
        profile.weapon_part != local.weapon_part ||
        profile.weapon_object != local.weapon_object ||
        !profile.damage_object || profile.penetration_power <= 0)
        return std::nullopt;
    visibility_bridge::WallScope scope{};
    scope.local_actor_key = local.ake_ptr;
    scope.weapon_object = profile.weapon_object;
    scope.weapon_part = profile.weapon_part;
    scope.damage_object = profile.damage_object;
    scope.penetration_power = profile.penetration_power;
    scope.weapon_instance = local.inst;
    scope.weapon_id = profile.weapon_id;
    scope.enabled = true;
    return scope;
}

static std::optional<visibility_bridge::HitboxGeometry> lookup_fire_hitbox(
    std::uint32_t guest_pid, std::uint64_t actor_key, std::uint8_t owner,
    std::uint16_t instance, std::uint8_t human_bone, Vector3 hint,
    Vector3 origin, const visibility_bridge::WallScope* wall) {
    if (wall) {
        auto geometry = visibility_bridge::lookup_hitbox(guest_pid, actor_key,
            owner, instance, human_bone, hint, origin, wall);
        if (geometry) return geometry;
    }
    return visibility_bridge::lookup_hitbox(guest_pid, actor_key, owner,
        instance, human_bone, hint, origin);
}

static auto_fire::Prediction predict_auto_fire_damage(
    void* opaque, const aim_target::Candidate& candidate,
    const aim_target::Selection& selection,
    const auto_fire::ResolvedGeometry& geometry) {
    const auto& context = *static_cast<const AutoFirePredictionContext*>(opaque);
    const auto& profile = context.profile;
    if (!candidate.armor_valid ||
        !camera_projection::finite(geometry.point) ||
        !camera_projection::finite(geometry.origin))
        return {};
    const float distance = len3(geometry.point - geometry.origin);
    const auto argument = auto_fire::damage_curve_argument(profile, distance);
    if (!argument) return {};
    damage_bridge::Multipliers multipliers{};
    if (!damage_bridge::lookup(profile.guest_pid, profile.damage_object,
            profile.distance_damage_curve, profile.distance_armor_curve,
            candidate.object, static_cast<std::uint8_t>(candidate.owner),
            static_cast<std::uint8_t>(selection.bone), *argument, multipliers))
        return {};
    const int predicted = auto_fire::estimate_clear_los_hp_damage(profile,
        selection.bone, multipliers.damage, candidate.armor,
        candidate.armor_valid, candidate.helmet_valid, candidate.has_helmet,
        geometry.damage_ratio);
    return predicted > 0 ? auto_fire::Prediction{true, predicted} :
                           auto_fire::Prediction{};
}

static std::array<aim_target::Bone, static_cast<std::size_t>(aim_target::Bone::nearest)> auto_fire_query_bones(
    int configured, const nerest::PlayerSkeleton& skeleton,
    bool hitbox_read_valid, std::uint64_t hitbox_mask,
    const float matrix[16], float width, float height,
    float fov_px, std::size_t& count) {
    std::array<aim_target::Bone,
        static_cast<std::size_t>(aim_target::Bone::nearest)> bones{};
    count = 0;
    if (!hitbox_read_valid || !matrix || width <= 0.f || height <= 0.f ||
        !std::isfinite(fov_px) || fov_px <= 0.f) return bones;
    const auto usable = [&](int index) {
        const auto bone = aim_target::kBones[index];
        const auto human_id = nerest::kHumanBodyBoneIds[
            static_cast<std::size_t>(bone)];
        return skeleton.has(bone) &&
            (hitbox_mask & (UINT64_C(1) << human_id)) != 0;
    };
    if (configured != static_cast<int>(aim_target::Bone::nearest)) {
        if (configured >= 0 && configured < static_cast<int>(aim_target::Bone::nearest) &&
            usable(configured)) bones[count++] = static_cast<aim_target::Bone>(configured);
        return bones;
    }
    struct RankedBone { double screen_squared; aim_target::Bone bone; };
    std::array<RankedBone, static_cast<std::size_t>(aim_target::Bone::nearest)> ranked{};
    std::size_t ranked_count = 0;
    const double fov_squared = static_cast<double>(fov_px) * fov_px;
    for (int index = 0; index < static_cast<int>(aim_target::Bone::nearest); ++index) {
        if (!usable(index)) continue;
        const auto point = aim_target::hitbox_point(skeleton,
            aim_target::kBones[index]);
        camera_projection::ScreenPoint screen;
        if (!camera_projection::finite(point) ||
            !camera_projection::project(matrix, point, width, height, screen) ||
            screen.x < 0.f || screen.x > width ||
            screen.y < 0.f || screen.y > height) continue;
        const double dx = static_cast<double>(screen.x) - width * .5;
        const double dy = static_cast<double>(screen.y) - height * .5;
        const double distance_squared = dx * dx + dy * dy;
        if (distance_squared > fov_squared) continue;
        ranked[ranked_count++] = {distance_squared,
            static_cast<aim_target::Bone>(index)};
    }
    std::sort(ranked.begin(), ranked.begin() + ranked_count,
        [](const RankedBone& a, const RankedBone& b) {
            return a.screen_squared < b.screen_squared ||
                (a.screen_squared == b.screen_squared && a.bone < b.bone);
        });
    count = std::min(bones.size(), ranked_count);
    for (std::size_t i = 0; i < count; ++i) bones[i] = ranked[i].bone;
    return bones;
}

static aim_target::Bone requested_geometry_bone(const nerest::Player& player,
    const float matrix[16]) {
    std::size_t count = 0;
    const int configured = g_cfg.auto_fire_enabled
        ? g_cfg.auto_fire_bone : g_cfg.silent_bone;
    const auto bones = auto_fire_query_bones(configured,
        player.skeleton, player.hitbox_read_valid,
        player.hitbox_bones.mask, matrix, g_host_w, g_host_h,
        g_cfg.silent_fov_px, count);
    if (!count) return aim_target::Bone::count;
    // The guest confirms one exact collider per actor. In nearest mode, use
    // last frame's muzzle LOS to pick an open part before requesting that
    // collider. A covered joint nearest the reticle must not hide another
    // visible hitbox from auto-fire forever.
    if (g_cfg.auto_fire_enabled &&
        configured == static_cast<int>(aim_target::Bone::nearest)) {
        for (std::size_t index = 0; index < count; ++index) {
            const auto body_bone = aim_target::kBones[
                static_cast<int>(bones[index])];
            const auto point = aim_target::hitbox_point(player.skeleton,
                                                       body_bone);
            if (visibility_bridge::lookup_muzzle(player.guest_pid,
                    player.ake_ptr, static_cast<std::uint8_t>(player.owner),
                    point) == SceneVisibility::visible)
                return bones[index];
        }
    }
    const auto bone = aim_target::kBones[static_cast<int>(bones[0])];
    const auto point = aim_target::hitbox_point(player.skeleton, bone);
    camera_projection::ScreenPoint screen;
    if (!camera_projection::finite(point) ||
        !camera_projection::project(matrix, point, g_host_w, g_host_h, screen) ||
        screen.x < 0.f || screen.x > g_host_w ||
        screen.y < 0.f || screen.y > g_host_h) return aim_target::Bone::count;
    const float dx = screen.x - g_host_w * .5f;
    const float dy = screen.y - g_host_h * .5f;
    if (dx * dx + dy * dy > g_cfg.silent_fov_px * g_cfg.silent_fov_px)
        return aim_target::Bone::count;
    return bones[0];
}

static void publish_visibility_probes(const std::vector<nerest::Player>& players,
    std::vector<aim_target::Bone>& geometry_bones) {
    const bool requested = g_cfg.esp_visibility_check || g_cfg.silent_aim ||
        (g_cfg.aim_visible_only && (g_cfg.aim_enabled || g_cfg.silent_aim)) ||
        (g_cfg.auto_fire_enabled && g_cfg.silent_aim);
    if (!requested || nerest::g_stop) {
        visibility_bridge::publish(0, 0, {}, nullptr, 0);
        return;
    }
    const auto verified_owner = nerest::g_engine.verified_local_owner();
    const nerest::Player* local = nullptr;
    const std::uint64_t now = GetTickCount64();
    for (const auto& player : players) {
        if (!player.local || player.owner != verified_owner || !player.alive ||
            !player.hp || !player.guest_pid || !player.sampled_ms ||
            player.sampled_ms > now || now - player.sampled_ms > 150) continue;
        if (local) { visibility_bridge::publish(0, 0, {}, nullptr, 0); return; }
        local = &player;
    }
    if (!local || verified_owner < 1 || verified_owner > 63) {
        visibility_bridge::publish(0, 0, {}, nullptr, 0);
        return;
    }
    float matrix[16]{};
    camera_projection::CameraFrame camera;
    const float setback = nerest::g_engine.camera_setback();
    if (!nerest::g_engine.camera_matrix(matrix) || g_host_h <= 0.f ||
        !camera_projection::inspect(matrix, camera, g_host_w / g_host_h) ||
        !camera_projection::matches_local(camera, {local->x, local->y, local->z}, setback)) {
        visibility_bridge::publish(0, 0, {}, nullptr, 0);
        return;
    }
    Vector3 origin{};
    bool origin_valid = false;
    if (local->skeleton.has(nerest::BodyBone::head)) {
        const auto head = local->skeleton.position(nerest::BodyBone::head);
        if (camera_projection::finite(head) &&
            len3(head - Vector3{local->x, local->y, local->z}) <= 3.f) {
            origin = head;
            origin_valid = true;
        }
    }
    if (!origin_valid && std::isfinite(setback) && setback >= 0.f && setback <= .5f &&
        camera_projection::finite(camera.eye)) {
        origin = camera.eye;
        origin_valid = true;
    }
    if (!origin_valid) {
        visibility_bridge::publish(0, 0, {}, nullptr, 0);
        return;
    }
    // The engine worker sampled the same HitTransform used by the gun ray
    // builder. Supplying that origin avoids a second component scan in the
    // guest and remains compatible with the already mapped helper.
    const bool host_muzzle = g_cfg.silent_aim &&
        local->shot_origin_valid && local->shot_origin_sampled_ms &&
        now >= local->shot_origin_sampled_ms &&
        now - local->shot_origin_sampled_ms <= 100 &&
        camera_projection::finite(local->shot_origin);
    if (host_muzzle) origin = local->shot_origin;
    std::optional<visibility_bridge::WallScope> wall_scope;
    if (host_muzzle && g_cfg.auto_wall_enabled && g_cfg.auto_fire_enabled &&
        now - local->shot_origin_sampled_ms <= 35) {
        const auto profile = nerest::g_engine.auto_fire_damage(*local, now);
        if (profile) wall_scope = current_wall_scope(*local, *profile);
    }
    std::array<visibility_bridge::Candidate, SO2_VISIBILITY_MAX_TARGETS> probes{};
    std::size_t count = 0;
    struct OrderedPlayer {
        const nerest::Player* player;
        float screen_distance_squared;
        bool opposing;
        aim_target::Bone geometry_bone;
    };
    std::vector<OrderedPlayer> ordered;
    ordered.reserve(players.size());
    for (const auto& player : players) {
        if (player.local || !player.alive || !player.hp || !player.ake_ptr ||
            player.owner < 1 || player.owner > 63 ||
            player.owner == local->owner || player.guest_pid != local->guest_pid ||
            !player.sampled_ms || player.sampled_ms > now ||
            now - player.sampled_ms > 150 || !player.skeleton_root_valid) continue;
        float distance_squared = std::numeric_limits<float>::infinity();
        const auto requested_bone = g_cfg.silent_aim
            ? requested_geometry_bone(player, matrix)
            : aim_target::Bone::count;
        const auto center_bone = requested_bone != aim_target::Bone::count
            ? aim_target::kBones[static_cast<int>(requested_bone)]
            : player.skeleton.has(nerest::BodyBone::chest)
                ? nerest::BodyBone::chest : nerest::BodyBone::hips;
        if (player.skeleton.has(center_bone)) {
            camera_projection::ScreenPoint screen;
            if (camera_projection::project(matrix,
                    requested_bone != aim_target::Bone::count
                        ? aim_target::hitbox_point(player.skeleton, center_bone)
                        : player.skeleton.position(center_bone),
                    g_host_w, g_host_h, screen)) {
                const float dx = screen.x - g_host_w * .5f;
                const float dy = screen.y - g_host_h * .5f;
                distance_squared = dx * dx + dy * dy;
            }
        }
        ordered.push_back({&player, distance_squared,
            local->team >= 0 && player.team >= 0 &&
            local->team != player.team, requested_bone});
    }
    const bool prioritize_opponents = g_cfg.silent_aim && local->team >= 0;
    const bool auto_fire_mode = g_cfg.auto_fire_enabled && g_cfg.silent_aim;
    std::sort(ordered.begin(), ordered.end(),
        [prioritize_opponents](const OrderedPlayer& a, const OrderedPlayer& b) {
            if (prioritize_opponents && a.opposing != b.opposing)
                return a.opposing;
            return a.screen_distance_squared < b.screen_distance_squared;
        });
    std::uint64_t seen_owners = UINT64_C(1) << local->owner;
    std::size_t full_auto_fire_queries = 0;
    for (const auto& entry : ordered) {
        if (count == probes.size()) break;
        const auto& player = *entry.player;
        if (seen_owners & (UINT64_C(1) << player.owner)) continue;
        auto& probe = probes[count];
        probe.actor_key = player.ake_ptr;
        probe.owner = player.owner;
        nerest::BodyBone query_bone = nerest::BodyBone::count;
        if (g_cfg.silent_aim && host_muzzle &&
            (entry.opposing || (!g_cfg.aim_team_check && !auto_fire_mode))) {
            const auto chosen = entry.geometry_bone;
            if (chosen != aim_target::Bone::count)
                query_bone = aim_target::kBones[static_cast<int>(chosen)];
        }
        const auto add_bone = [&](nerest::BodyBone bone, bool center = false) {
            if (probe.point_count >= SO2_VISIBILITY_MAX_POINTS ||
                !player.skeleton.has(bone)) return;
            const auto human_id = nerest::kHumanBodyBoneIds[
                static_cast<std::size_t>(bone)];
            const bool backed = player.hitbox_read_valid &&
                (player.hitbox_bones.mask & (UINT64_C(1) << human_id)) != 0;
            const auto point = center && backed
                ? aim_target::hitbox_point(player.skeleton, bone)
                : player.skeleton.position(bone);
            if (!camera_projection::finite(point) ||
                len3(point - origin) > 1000.f) return;
            unsigned index = probe.point_count;
            for (unsigned i = 0; i < probe.point_count; ++i) {
                if (len3(probe.points[i] - point) < .02f) {
                    index = i;
                    break;
                }
            }
            if (index == probe.point_count) probe.points[probe.point_count++] = point;
            if (bone == query_bone && center && backed) {
                probe.geometry_requested = true;
                probe.instance = player.inst;
                probe.hitbox_point_index = static_cast<std::uint8_t>(index);
                probe.human_bone = human_id;
            }
        };
        const auto add_configured = [&](int configured, bool center) {
            if (configured >= 0 && configured < static_cast<int>(aim_target::Bone::nearest))
                add_bone(aim_target::kBones[configured], center);
        };
        const auto add_aim_bones = [&] {
            if (g_cfg.aim_visible_only && g_cfg.aim_enabled)
                add_configured(g_cfg.aim_bone, false);
            if (g_cfg.silent_aim) add_configured(g_cfg.silent_bone, true);
        };
        const auto add_auto_fire_bones = [&] {
            if (!auto_fire_mode || !entry.opposing) return false;
            // Query every present, hitbox-backed part inside the auto-fire FOV.
            // The guest bounds total Unity raycasts and receives opponents
            // closest to the crosshair first.
            std::size_t n = 0;
            const auto bones = auto_fire_query_bones(g_cfg.auto_fire_bone,
                player.skeleton, player.hitbox_read_valid,
                player.hitbox_bones.mask, matrix, g_host_w, g_host_h,
                g_cfg.silent_fov_px, n);
            for (std::size_t i = 0; i < n; ++i)
                add_bone(aim_target::kBones[static_cast<int>(bones[i])], true);
            return n != 0;
        };
        const auto add_esp_bones = [&] {
            add_bone(nerest::BodyBone::head);
            add_bone(nerest::BodyBone::chest);
            add_bone(nerest::BodyBone::hips);
        };
        if (query_bone != nerest::BodyBone::count)
            add_bone(query_bone, true);
        if (g_cfg.auto_fire_enabled && g_cfg.silent_aim) {
            // The exact collider is requested for every opponent. In nearest
            // mode, expand all body-part LOS rays only for the two opponents
            // closest to the reticle. The guest has a fixed per-tick physics
            // budget; scanning every bone on every distant actor delayed the
            // exact reply for the player currently under the crosshair.
            if (entry.opposing &&
                (g_cfg.auto_fire_bone != static_cast<int>(aim_target::Bone::nearest) ||
                 full_auto_fire_queries < 2)) {
                const bool sampled = add_auto_fire_bones();
                if (sampled && g_cfg.auto_fire_bone ==
                        static_cast<int>(aim_target::Bone::nearest))
                    ++full_auto_fire_queries;
            }
            add_aim_bones();
            if (g_cfg.esp_enabled && g_cfg.esp_visibility_check)
                add_esp_bones();
        } else if (g_cfg.esp_enabled && g_cfg.esp_visibility_check) {
            add_esp_bones();
            add_aim_bones();
        } else {
            add_aim_bones();
        }
        if (probe.point_count) {
            if (probe.geometry_requested)
                geometry_bones[entry.player - players.data()] =
                    entry.geometry_bone;
            seen_owners |= UINT64_C(1) << player.owner;
            ++count;
        }
    }
    visibility_bridge::publish(local->guest_pid, local->owner, origin,
                               probes.data(), count, host_muzzle, host_muzzle,
                               wall_scope ? &*wall_scope : nullptr);
}

void aimbot_tick(GameData& gd) {
    (void)gd; // Use the same validated reader and real rig as the current ESP.
    AutoFireFrameTimer frame_timer;
    g_auto_fire_last = {};
    g_auto_fire_wait = !g_cfg.auto_fire_enabled ? "Выключено" :
        !g_cfg.silent_aim ? "Включи silent" : "Жду выбор цели";
    nerest::g_engine.set_auto_fire_damage(g_cfg.auto_fire_enabled &&
        g_cfg.silent_aim && !nerest::g_stop);
    nerest::g_engine.set_silent_shot_origin(g_cfg.silent_aim && !nerest::g_stop);
    // Physics, prediction and the eventual shot consume one player snapshot;
    // a newer worker frame must not change the jump origin between them.
    std::uint64_t players_published_ms = 0;
    bool players_in_match = false;
    const auto players = nerest::cached_players(&players_published_ms,
                                                &players_in_match);
    const std::uint8_t assist_flags =
        (g_cfg.remove_spread ? SO2_SILENT_NOSPREAD_FLAG : 0) |
        (g_cfg.recoil_control ? SO2_SILENT_RECOIL_CONTROL_FLAG : 0);
    const auto assist_identity_for = [&](const nerest::Player* candidate)
        -> std::optional<silent_bridge::AssistIdentity> {
        return silent_bridge::assist_identity_for(assist_flags, candidate,
            GetTickCount64(), players_published_ms, players_in_match,
            nerest::g_engine.verified_local_owner(),
            nerest::g_engine.game_pid());
    };
    const auto publish_control = [&](const nerest::Player* candidate) {
        const auto identity = assist_identity_for(candidate);
        silent_bridge::publish(false,
            static_cast<std::uint32_t>(GetTickCount64()),
            0.f, 0.f, 0.f, 0, 0.f, identity ? candidate->owner : 0,
            0.f, 0.f, 0.f, nullptr, nullptr,
            identity ? &*identity : nullptr,
            identity ? assist_flags : 0);
    };
    std::vector<aim_target::Bone> geometry_bones(players.size(),
                                                 aim_target::Bone::count);
    publish_visibility_probes(players, geometry_bones);
    using Clock = std::chrono::steady_clock;
    static auto last = Clock::now();
    const auto tick = Clock::now();
    const float dt = std::chrono::duration<float>(tick - last).count();
    last = tick;
    static smooth_aim::Motion motion;
    static uint64_t previous_target = 0;
    static std::uint32_t previous_target_owner = 0;
    static aim_target::Bone previous_bone = aim_target::Bone::head;
    static std::uint64_t previous_silent_target = 0;
    static std::uint32_t previous_silent_owner = 0;
    static std::uint32_t previous_silent_local_owner = 0;
    static std::uint32_t previous_silent_pid = 0;
    static std::uint64_t previous_silent_ms = 0;
    auto reset = [&](const nerest::Player* control_local = nullptr) {
        motion.reset();
        previous_target = 0;
        previous_target_owner = 0;
        previous_silent_target = 0;
        previous_silent_owner = 0;
        previous_silent_local_owner = 0;
        previous_silent_pid = 0;
        previous_silent_ms = 0;
        stop_auto_fire();
        damage_bridge::publish(0, 0, 0, 0, nullptr, 0);
        publish_control(control_local);
    };
    nerest::g_engine.set_aim_bones((g_cfg.aim_enabled || g_cfg.silent_aim || g_cfg.chams ||
        (g_cfg.esp_enabled && (g_cfg.esp_box || g_cfg.esp_head_dot ||
                               g_cfg.esp_visibility_check))) && !nerest::g_stop);
    const bool held = (GetAsyncKeyState(g_cfg.aim_key) & 0x8000) ||
        (g_cfg.aim_key2 && (GetAsyncKeyState(g_cfg.aim_key2) & 0x8000));
    // The Windows menu/focus state only gates synthetic mouse movement.  A
    // guest shot can still happen through Android input while the host window
    // is unfocused or the menu is open; keep its target stream alive.
    const bool mouse_active = g_cfg.aim_enabled && held && !g_menu_open &&
                              render_window_focused();
    const bool silent_active = g_cfg.silent_aim;
    if ((!mouse_active && !silent_active && !assist_flags) || nerest::g_stop) {
        reset();
        return;
    }

    const auto owner = nerest::g_engine.effective_owner();
    const nerest::Player* local = nullptr;
    for (const auto& player : players) {
        if (!(owner ? player.owner == owner : player.local) || !player.alive || !player.hp) continue;
        if (local) {
            reset();
            g_auto_fire_wait = "Неоднозначный локальный игрок";
            return;
        } // Ambiguous identity must not steer the mouse.
        local = &player;
    }
    if (!local) {
        reset();
        const auto now = GetTickCount64();
        g_auto_fire_wait = !players_in_match ? "Жду матч" :
            !players_published_ms || now < players_published_ms ||
                now - players_published_ms > 250 ?
                "Жду свежий снимок игроков" : "Жду живого локального игрока";
        return;
    }
    if (!mouse_active && !silent_active) {
        reset(local);
        return;
    }
    float matrix[16]{};
    camera_projection::CameraFrame camera;
    const float camera_setback = nerest::g_engine.camera_setback();
    if (g_host_h <= 0.f || !nerest::g_engine.camera_matrix(matrix)) {
        reset(local);
        g_auto_fire_wait = "Жду свежую матрицу камеры";
        return;
    }
    if (!camera_projection::inspect(matrix, camera, g_host_w / g_host_h)) {
        reset(local);
        g_auto_fire_wait = "Некорректная матрица камеры";
        return;
    }
    if (!camera_projection::matches_local(camera,
            {local->x, local->y, local->z}, camera_setback)) {
        reset(local);
        g_auto_fire_wait = "Камера не совпадает с локальным игроком";
        return;
    }

    std::vector<aim_target::Candidate> candidates;
    candidates.reserve(players.size());
    for (std::size_t player_index = 0; player_index < players.size();
         ++player_index) {
        const auto& player = players[player_index];
        aim_target::Candidate candidate;
        candidate.object = player.ake_ptr;
        candidate.owner = player.owner;
        candidate.team = player.team;
        candidate.valid = player.skeleton_root_valid;
        candidate.local = player.local;
        candidate.alive = player.alive;
        candidate.hp = player.hp;
        candidate.armor = player.armor;
        candidate.armor_valid = player.armor_valid;
        candidate.has_helmet = player.has_helmet;
        candidate.helmet_valid = player.helmet_valid;
        candidate.sampled_ms = player.sampled_ms;
        candidate.skeleton = player.skeleton;
        candidate.hitbox_bone_mask = player.hitbox_bones.mask;
        candidate.hitbox_read_valid = player.hitbox_read_valid;
        candidate.instance = player.inst;
        if (g_cfg.silent_aim) {
            const auto query = geometry_bones[player_index];
            if (query != aim_target::Bone::count) {
                const auto body_bone = aim_target::kBones[static_cast<int>(query)];
                candidate.geometry_requested = true;
                candidate.geometry_human_bone = nerest::kHumanBodyBoneIds[
                    static_cast<std::size_t>(body_bone)];
                candidate.geometry_hint = aim_target::hitbox_point(
                    player.skeleton, body_bone);
            }
        }
        candidate.hips_root_delta_m = player.hips_root_delta_m;
        candidates.push_back(candidate);
    }
    const aim_target::Context context{matrix, g_host_w, g_host_h, GetTickCount64(),
        local->ake_ptr, local->owner, local->team};
    if (previous_silent_local_owner != local->owner ||
        previous_silent_pid != local->guest_pid ||
        context.now_ms < previous_silent_ms ||
        context.now_ms - previous_silent_ms > 200) {
        previous_silent_target = 0;
        previous_silent_owner = 0;
    }
    const bool shot_origin_exact = local->shot_origin_valid &&
        local->shot_origin_sampled_ms &&
        context.now_ms >= local->shot_origin_sampled_ms &&
        context.now_ms - local->shot_origin_sampled_ms <= 100 &&
        camera_projection::finite(local->shot_origin);
    const Vector3 shot_origin = shot_origin_exact ? local->shot_origin : Vector3{};
    const auto profile_cache = g_cfg.auto_fire_enabled && silent_active
        ? nerest::g_engine.auto_fire_damage(*local, context.now_ms)
        : std::nullopt;
    const auto wall_scope = profile_cache && shot_origin_exact &&
        context.now_ms - local->shot_origin_sampled_ms <= 35
        ? current_wall_scope(*local, *profile_cache)
        : std::nullopt;
    aim_target::Options options;
    options.bone = static_cast<aim_target::Bone>(g_cfg.aim_bone);
    options.team_check = g_cfg.aim_team_check;
    options.max_distance = g_cfg.aim_max_dist;
    options.max_age_ms = 100;
    options.preferred_object = previous_target;
    options.preferred_owner = previous_target_owner;
    options.switch_margin_px = 8.f;
    struct VisibilityContext {
        std::uint32_t guest_pid;
        Vector3 shot_origin;
        bool exact_origin;
        const visibility_bridge::WallScope* wall;
    };
    VisibilityContext visibility_context{local->guest_pid, shot_origin,
        shot_origin_exact, wall_scope ? &*wall_scope : nullptr};
    const auto strict_visible = [](void* context,
                                   const aim_target::Candidate& candidate,
                                   Vector3 point) {
        const auto pid = static_cast<VisibilityContext*>(context)->guest_pid;
        return visibility_bridge::lookup(pid, candidate.object,
            static_cast<std::uint8_t>(candidate.owner), point) == SceneVisibility::visible;
    };
    const auto geometry_visible = [](void* context,
                                     const aim_target::Candidate& candidate,
                                     Vector3 point) {
        if (!candidate.geometry_requested ||
            len3(point - candidate.geometry_hint) > .025f) return false;
        const auto& source = *static_cast<VisibilityContext*>(context);
        if (!source.exact_origin) return false;
        return lookup_fire_hitbox(source.guest_pid, candidate.object,
            static_cast<std::uint8_t>(candidate.owner), candidate.instance,
            candidate.geometry_human_bone, point,
            source.shot_origin, source.wall).has_value();
    };
    const auto resolve_geometry = [](void* context,
        const aim_target::Candidate& candidate,
        const aim_target::Selection& selection,
        auto_fire::ResolvedGeometry& output) {
        const auto& source = *static_cast<VisibilityContext*>(context);
        if (!source.exact_origin || !candidate.geometry_requested ||
            selection.owner != candidate.owner ||
            selection.object != candidate.object) return false;
        const auto geometry = lookup_fire_hitbox(
            source.guest_pid, candidate.object,
            static_cast<std::uint8_t>(candidate.owner), candidate.instance,
            candidate.geometry_human_bone, selection.world,
            source.shot_origin, source.wall);
        if (!geometry ||
            (geometry->visibility != SceneVisibility::visible &&
             !geometry->penetrated))
            return false;
        output = {geometry->center, geometry->origin, geometry->damage_ratio};
        return true;
    };
    if (g_cfg.aim_visible_only) {
        options.visibility_context = &visibility_context;
        options.visibility_filter = strict_visible;
    }
    auto selected = aim_modes::select(candidates.data(), candidates.size(), context,
        options, mouse_active, silent_active, g_cfg.aim_fov_px, g_cfg.silent_fov_px,
        static_cast<aim_target::Bone>(g_cfg.silent_bone));
    if (silent_active) {
        auto silent_options = options;
        silent_options.bone = static_cast<aim_target::Bone>(g_cfg.silent_bone);
        silent_options.fov_px = g_cfg.silent_fov_px;
        silent_options.hitbox_center = true;
        silent_options.visibility_context = &visibility_context;
        silent_options.visibility_filter = geometry_visible;
        silent_options.preferred_object = previous_silent_target;
        silent_options.preferred_owner = previous_silent_owner;
        selected.silent = aim_target::select(candidates.data(), candidates.size(),
            context, silent_options);
        // Auto-fire asks the guest to verify its selected collider. When its
        // bone differs from the configured manual silent bone, keep manual
        // shots usable through that already verified collider. The exact LOS
        // and muzzle checks in geometry_visible still apply to this fallback.
        if (!selected.silent.found && g_cfg.auto_fire_enabled &&
            silent_options.bone != aim_target::Bone::nearest) {
            silent_options.bone = aim_target::Bone::nearest;
            selected.silent = aim_target::select(candidates.data(),
                candidates.size(), context, silent_options);
        }
    }
    const auto visible = [&](const aim_target::Selection& target) {
        if (!target.found) return false;
        if (!g_cfg.aim_visible_only) return true;
        return visibility_bridge::lookup_muzzle(local->guest_pid, target.object,
            static_cast<std::uint8_t>(target.owner), target.world) == SceneVisibility::visible;
    };
    // The guest hook receives WeaponContext.OwnerId. Publish a target only
    // when the local actor, camera and owner agree, so remote fire is never
    // interpreted as this player's shot by the owner-scoped guest hook.
    const auto verified_owner = nerest::g_engine.verified_local_owner();
    const bool local_owner_valid = verified_owner > 0 && verified_owner < 64 &&
        local->local && local->owner == verified_owner;
    auto_fire::Decision fire_decision{};
    const bool fire_ready = g_cfg.auto_fire_enabled && silent_active &&
        local_owner_valid && shot_origin_exact && local->weapon_valid &&
        local->guest_pid == nerest::g_engine.game_pid() &&
        silent_bridge::connected() && damage_bridge::connected() &&
        visibility_bridge::connected();
    if (g_cfg.auto_fire_enabled && silent_active)
        g_auto_fire_wait = !shot_origin_exact ? "Жду точку выстрела текущего оружия" :
            fire_ready ? "Жду профиль текущего оружия" :
            "Жду оружие и подключение ARM-хелпера";
    if (fire_ready) {
        // Guest reads belong to the engine worker. Rendering only copies a
        // bounded snapshot; failed reads are also backed off by that worker.
        if (profile_cache) {
            const auto& profile = *profile_cache;
            auto sample_options = options;
            sample_options.team_check = true;
            sample_options.hitbox_center = true;
            sample_options.visibility_filter = nullptr;
            sample_options.visibility_context = nullptr;
            sample_options.fov_px = g_cfg.silent_fov_px;
            struct RankedSample {
                bool selected_collider = false;
                bool exact = false;
                bool visible = false;
                float screen_distance = 0.f;
                damage_bridge::Sample value{};
            };
            std::vector<RankedSample> ranked;
            ranked.reserve(candidates.size() * SO2_VISIBILITY_MAX_POINTS);
            for (const auto& candidate : candidates) {
                std::size_t bone_count = 0;
                const auto sampled_bones = auto_fire_query_bones(
                    g_cfg.auto_fire_bone, candidate.skeleton,
                    candidate.hitbox_read_valid, candidate.hitbox_bone_mask,
                    matrix, g_host_w, g_host_h, g_cfg.silent_fov_px,
                    bone_count);
                for (std::size_t i = 0; i < bone_count; ++i) {
                    sample_options.bone = sampled_bones[i];
                    const auto point = aim_target::select(&candidate, 1, context,
                                                          sample_options);
                    if (!point.found || !point.hitbox_read_valid ||
                        !point.selected_bone_has_hitbox) continue;
                    const auto visibility = visibility_bridge::lookup_muzzle(
                        local->guest_pid, point.object,
                        static_cast<std::uint8_t>(point.owner), point.world);
                    const bool selected_collider = candidate.geometry_requested &&
                        candidate.geometry_human_bone ==
                            nerest::kHumanBodyBoneIds[static_cast<std::size_t>(
                                aim_target::kBones[static_cast<int>(point.bone)])];
                    const auto geometry = selected_collider
                        ? lookup_fire_hitbox(local->guest_pid,
                            point.object, static_cast<std::uint8_t>(point.owner),
                            candidate.instance, candidate.geometry_human_bone,
                            point.world, shot_origin, visibility_context.wall)
                        : std::nullopt;
                    const bool exact = geometry &&
                        (geometry->visibility == SceneVisibility::visible ||
                         geometry->penetrated);
                    // Queue unknown points as well so Unity evaluates damage
                    // while the independent visibility query is in flight.
                    if (!exact && visibility == SceneVisibility::invisible) continue;
                    const auto argument = auto_fire::damage_curve_argument(
                        profile, exact
                            ? len3(geometry->center - geometry->origin)
                            : len3(point.world - shot_origin));
                    if (!argument) continue;
                    // Prefetch the selected collider even before its exact
                    // visibility reply. Otherwise the 16-slot damage batch
                    // can omit it and force a second guest round trip.
                    ranked.push_back({selected_collider, exact,
                        exact || visibility == SceneVisibility::visible,
                        point.screen_distance,
                        {point.object, static_cast<std::uint8_t>(point.owner),
                         static_cast<std::uint8_t>(point.bone), *argument}});
                }
            }
            std::sort(ranked.begin(), ranked.end(),
                [](const RankedSample& a, const RankedSample& b) {
                    if (a.selected_collider != b.selected_collider)
                        return a.selected_collider;
                    if (a.exact != b.exact) return a.exact;
                    if (a.visible != b.visible) return a.visible;
                    return a.screen_distance < b.screen_distance;
                });
            std::array<damage_bridge::Sample, SO2_DAMAGE_MAX_TARGETS> samples{};
            const std::size_t sample_count = std::min(ranked.size(), samples.size());
            for (std::size_t i = 0; i < sample_count; ++i)
                samples[i] = ranked[i].value;
            damage_bridge::publish(profile.guest_pid, profile.damage_object,
                profile.distance_damage_curve, profile.distance_armor_curve,
                samples.data(), sample_count);

            AutoFirePredictionContext prediction{profile};
            auto_fire::Query fire_query{};
            fire_query.enabled = true;
            fire_query.silent_enabled = silent_active;
            fire_query.candidates = candidates.data();
            fire_query.count = candidates.size();
            fire_query.context = context;
            fire_query.aim_options = options;
            fire_query.aim_options.team_check = true;
            fire_query.aim_options.hitbox_center = true;
            fire_query.aim_options.fov_px = g_cfg.silent_fov_px;
            fire_query.aim_options.visibility_context = &visibility_context;
            fire_query.aim_options.visibility_filter = geometry_visible;
            fire_query.body_part = static_cast<aim_target::Bone>(g_cfg.auto_fire_bone);
            fire_query.exact_geometry_only = true;
            fire_query.minimum_damage = g_cfg.auto_fire_min_damage;
            fire_query.resolve_geometry = resolve_geometry;
            fire_query.resolve_context = &visibility_context;
            fire_query.predict = &predict_auto_fire_damage;
            fire_query.predict_context = &prediction;
            fire_query.preferred_object = previous_silent_target;
            fire_query.preferred_owner = previous_silent_owner;
            fire_query.switch_margin_px = 8.f;
            fire_query.damage_switch_margin = 5;
            fire_decision = auto_fire::decide(fire_query);
            g_auto_fire_last = fire_decision;
            g_auto_fire_wait = fire_decision.fire ? "Цель готова" :
                !fire_decision.candidates ? "Нет противника в свежем снимке" :
                !fire_decision.visible_hitbox_points ? "Жду видимую часть тела в FOV" :
                !fire_decision.predicted_points ? "Жду расчёт урона" :
                "Урон ниже порога";
            if (fire_decision.fire) selected.silent = fire_decision.target;
        } else {
            damage_bridge::publish(0, 0, 0, 0, nullptr, 0);
        }
    } else {
        damage_bridge::publish(0, 0, 0, 0, nullptr, 0);
    }
    bool verified_hitbox_point = false;
    bool verified_wall_target = false;
    silent_bridge::WallShotScope verified_wall_scope{};
    bool final_damage_proof_valid = !fire_decision.fire;
    Vector3 verified_shot_origin = shot_origin;
    if (selected.silent.found && shot_origin_exact &&
        selected.silent.bone < aim_target::Bone::nearest) {
        const auto candidate = std::find_if(candidates.begin(), candidates.end(),
            [&](const aim_target::Candidate& item) {
                return item.object == selected.silent.object &&
                    item.owner == selected.silent.owner;
            });
        if (candidate != candidates.end() && candidate->geometry_requested &&
            candidate->geometry_human_bone == nerest::kHumanBodyBoneIds[
                static_cast<std::size_t>(aim_target::kBones[
                    static_cast<int>(selected.silent.bone)])]) {
            const auto geometry = lookup_fire_hitbox(
                local->guest_pid, candidate->object,
                static_cast<std::uint8_t>(candidate->owner),
                candidate->instance, candidate->geometry_human_bone,
                candidate->geometry_hint, shot_origin, visibility_context.wall);
            if (geometry &&
                (geometry->visibility == SceneVisibility::visible ||
                 geometry->penetrated)) {
                camera_projection::ScreenPoint screen;
                if (camera_projection::project(matrix, geometry->center,
                        g_host_w, g_host_h, screen) &&
                    screen.x >= 0.f && screen.x <= g_host_w &&
                    screen.y >= 0.f && screen.y <= g_host_h) {
                    const float dx = screen.x - g_host_w * .5f;
                    const float dy = screen.y - g_host_h * .5f;
                    const float radius = std::sqrt(dx * dx + dy * dy);
                    const float distance = len3(geometry->center - camera.eye);
                    if (std::isfinite(radius) && radius <= g_cfg.silent_fov_px &&
                        std::isfinite(distance) && distance <= g_cfg.aim_max_dist) {
                        selected.silent.world = geometry->center;
                        selected.silent.screen = screen;
                        selected.silent.screen_distance = radius;
                        selected.silent.distance = distance;
                        verified_shot_origin = geometry->origin;
                        verified_hitbox_point = true;
                        verified_wall_target = geometry->penetrated;
                        if (verified_wall_target)
                            verified_wall_scope = {geometry->proof_epoch,
                                geometry->proof_sequence, candidate->object,
                                geometry->damage_ratio};
                        if (fire_decision.fire &&
                            selected.silent.object == fire_decision.target.object &&
                            selected.silent.owner == fire_decision.target.owner &&
                            selected.silent.bone == fire_decision.target.bone &&
                            geometry->damage_ratio + .0001f >=
                                fire_decision.geometry.damage_ratio)
                            final_damage_proof_valid = true;
                    }
                }
            }
        }
    }
    const bool silent_target_valid = silent_active && local_owner_valid &&
        shot_origin_exact && selected.silent.hitbox_read_valid &&
        selected.silent.selected_bone_has_hitbox && verified_hitbox_point;
    static std::uint64_t next_silent_geometry_log = 0;
    static std::uint32_t previous_silent_geometry_owner = 0;
    if (silent_target_valid &&
        (context.now_ms >= next_silent_geometry_log ||
         selected.silent.owner != previous_silent_geometry_owner)) {
        next_silent_geometry_log = context.now_ms + 1000;
        previous_silent_geometry_owner = selected.silent.owner;
        LOG("[silent-geometry] local_owner=%u target_owner=%u bone=%d hitbox_read=%d bone_hitbox=%d hips_root_m=%.3f target=(%.2f,%.2f,%.2f) origin=(%.2f,%.2f,%.2f) exact_origin=%d",
            local->owner, selected.silent.owner, static_cast<int>(selected.silent.bone),
            static_cast<int>(selected.silent.hitbox_read_valid),
            static_cast<int>(selected.silent.selected_bone_has_hitbox),
            selected.silent.hips_root_delta_m, selected.silent.world.x,
            selected.silent.world.y, selected.silent.world.z,
            verified_shot_origin.x, verified_shot_origin.y,
            verified_shot_origin.z, (int)shot_origin_exact);
    }
    // Select exactly one input backend per guest connection. A non-fire ACK
    // advertises paired command hooks before we arm native input. Release any
    // existing fallback pulse before the guest can consume a FIRE packet.
    const bool native_mode = silent_bridge::command_input_ready();
    const bool native_fault = silent_bridge::command_input_fault();
    if (native_mode) stop_auto_fire();
    bool native_release_confirmed = false;
    if (native_mode) {
        std::lock_guard<std::mutex> lock(g_auto_fire_mouse_mutex);
        native_release_confirmed = !native_fault && !g_auto_fire_mouse.down() &&
            !g_auto_fire_mouse_fault &&
            !g_auto_fire_os_down.load(std::memory_order_acquire);
    }
    const bool fire_armed = native_release_confirmed && fire_decision.fire && fire_ready &&
        final_damage_proof_valid && silent_target_valid &&
        !g_menu_open && render_window_focused() &&
        local->ake_ptr && local->weapon_part && local->weapon_object &&
        selected.silent.object == fire_decision.target.object &&
        selected.silent.owner == fire_decision.target.owner &&
        selected.silent.bone == fire_decision.target.bone;
    const silent_bridge::FireIdentity fire_identity{
        local->ake_ptr, local->weapon_part, local->weapon_object};
    const auto assist_identity = assist_identity_for(local);
    silent_bridge::publish(silent_target_valid,
        static_cast<std::uint32_t>(GetTickCount64()),
        silent_target_valid ? selected.silent.world.x : 0.f,
        silent_target_valid ? selected.silent.world.y : 0.f,
        silent_target_valid ? selected.silent.world.z : 0.f,
        silent_target_valid ? selected.silent.owner : 0,
        silent_target_valid ? selected.silent.screen_distance : 0.f,
        silent_target_valid ? local->owner : 0,
        silent_target_valid ? verified_shot_origin.x : 0.f,
        silent_target_valid ? verified_shot_origin.y : 0.f,
        silent_target_valid ? verified_shot_origin.z : 0.f,
        silent_target_valid && verified_wall_target ?
            &verified_wall_scope : nullptr,
        fire_armed ? &fire_identity : nullptr,
        assist_identity ? &*assist_identity : nullptr,
        assist_identity ? assist_flags : 0);
    if (silent_target_valid) {
        previous_silent_target = selected.silent.object;
        previous_silent_owner = selected.silent.owner;
        previous_silent_local_owner = local->owner;
        previous_silent_pid = local->guest_pid;
        previous_silent_ms = context.now_ms;
    }
    const bool guest_target_applied = silent_target_valid &&
        silent_bridge::applied(local->owner, selected.silent.owner,
            selected.silent.world.x, selected.silent.world.y,
            selected.silent.world.z, verified_shot_origin.x,
            verified_shot_origin.y, verified_shot_origin.z,
            verified_wall_target ? &verified_wall_scope : nullptr);
    const bool native_command_input = fire_armed && guest_target_applied;
    if (fire_decision.fire) {
        if (native_fault)
            g_auto_fire_wait = "ARM-команда отключена после ошибки хука";
        else if (native_mode && !native_release_confirmed)
            g_auto_fire_wait = "Не подтверждено отпускание кнопки мыши";
        else if (g_menu_open) g_auto_fire_wait = "Закрой меню для автострельбы";
        else if (!render_window_focused()) g_auto_fire_wait = "Верни фокус игре";
        else if (!silent_target_valid) g_auto_fire_wait = "Жду подтверждённую цель silent";
        else if (!final_damage_proof_valid) g_auto_fire_wait = "Жду свежий расчёт прострела";
        else if (!guest_target_applied) g_auto_fire_wait = "Жду приём цели ARM-хелпером";
        else g_auto_fire_wait = native_command_input ?
            "Стрельба ARM-командой" : "Стрельба кнопкой мыши";
    }
    drive_auto_fire(fire_decision.fire && final_damage_proof_valid &&
        guest_target_applied && !native_mode &&
        !g_menu_open && render_window_focused() &&
        silent_bridge::connected() && damage_bridge::connected(),
        fire_decision.fire ? fire_decision.target.owner : 0,
        fire_decision.fire ? static_cast<int>(fire_decision.target.bone) : 0,
        g_menu_open || !render_window_focused() || native_mode);
    if (!mouse_active || !visible(selected.mouse)) {
        motion.reset();
        previous_target = 0;
        previous_target_owner = 0;
        return;
    }
    const auto& target = selected.mouse;
    if (target.object != previous_target || target.bone != previous_bone) motion.reset();
    previous_target = target.object;
    previous_target_owner = target.owner;
    previous_bone = target.bone;
    const auto delta = motion.step(target.screen.x - g_host_w * .5f,
        target.screen.y - g_host_h * .5f, g_cfg.aim_smooth, g_cfg.aim_mouse_gain, dt);
    if (!delta.x && !delta.y) return;
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = MOUSEEVENTF_MOVE;
    input.mi.dx = delta.x;
    input.mi.dy = delta.y;
    if (SendInput(1, &input, sizeof(input)) != 1) reset(local);
}

// ---------------------------------------------------------------- меню
static void aim_key_combo(const char* label, int& key, bool optional) {
    static const int keys[] = {VK_XBUTTON1, VK_XBUTTON2, VK_RBUTTON, VK_LBUTTON,
        VK_SHIFT, VK_CONTROL, VK_MENU, 0};
    static const char* names[] = {"Mouse 4", "Mouse 5", "RMB", "LMB", "Shift", "Ctrl", "Alt", "Нет"};
    int selected = -1;
    for (int i = 0; i < 8; ++i) if (keys[i] == key) selected = i;
    if (plutonium::begin_combo(label, selected >= 0 ? names[selected] : "Custom VK")) {
        for (int i = 0; i < (optional ? 8 : 7); ++i)
            if (ImGui::Selectable(names[i], i == selected)) key = keys[i];
        plutonium::end_combo();
    }
}

static const char* gameplay_status(nerest::PatchState state, bool requested) {
    switch (state) {
    case nerest::PatchState::active: return "Применено";
    case nerest::PatchState::restore_pending: return "Не удалось восстановить — повторяю";
    case nerest::PatchState::unsupported: return "Версия игры не совпала — не применено";
    case nerest::PatchState::error: return "Ошибка доступа к памяти — не применено";
    default: return requested ? "Жду живого локального игрока в матче" : "Выключено";
    }
}
static void esp_preview() {
    ImGui::TextDisabled("ESP PREVIEW");
    const ImVec2 p=ImGui::GetCursorScreenPos();
    const float width=ImGui::GetContentRegionAvail().x;
    const ImVec2 a(p.x+width*.5f-28.f,p.y+25.f),b(p.x+width*.5f+28.f,p.y+165.f);
    auto* dl=ImGui::GetWindowDrawList();
    dl->AddRectFilled(p,{p.x+width,p.y+195.f},IM_COL32(12,12,12,255),4.f);
    const ImU32 color=to_u32(g_cfg.esp_color_by_visibility?g_cfg.esp_visible_color:g_cfg.esp_box_color);
    plutonium::box(dl,a,b,color,g_cfg);
    if(g_cfg.esp_skeleton_line) {
        const float x=(a.x+b.x)*.5f;
        const ImU32 bone=to_u32(g_cfg.esp_skeleton_visible);
        dl->AddCircle({x,a.y+15.f},7.f,bone,30,2.25f);
        dl->AddLine({x,a.y+22.f},{x,a.y+83.f},bone,2.25f);
        dl->AddLine({x,a.y+35.f},{x-22.f,a.y+75.f},bone,2.25f);
        dl->AddLine({x,a.y+35.f},{x+22.f,a.y+75.f},bone,2.25f);
        dl->AddLine({x,a.y+83.f},{x-16.f,b.y-4.f},bone,2.25f);
        dl->AddLine({x,a.y+83.f},{x+16.f,b.y-4.f},bone,2.25f);
    }
    Config preview=g_cfg; preview.esp_snapline=false;
    plutonium::snapline(dl, {(a.x+b.x)*.5f,a.y}, p,
        {p.x+width,p.y+195.f}, color, g_cfg);
    plutonium::labels(dl,a,b,color,"plutonium",72.f,50.f,24.f,preview,g_host_w,"AKR",100.f);
    ImGui::Dummy({width,195.f});
}

static const char* cosmetic_rarity_name(int rarity) {
    static constexpr const char* names[] = {
        "Common", "Uncommon", "Rare", "Epic", "Legendary", "Arcane"
    };
    return rarity >= 0 && rarity < IM_ARRAYSIZE(names) ? names[rarity] : "Редкость неизвестна";
}

static ImVec4 cosmetic_rarity_color(int rarity) {
    switch (rarity) {
    case 0: return {0.72f, 0.76f, 0.80f, 1.f};
    case 1: return {0.43f, 0.75f, 0.46f, 1.f};
    case 2: return {0.40f, 0.67f, 1.00f, 1.f};
    case 3: return {0.69f, 0.51f, 0.98f, 1.f};
    case 4: return {0.96f, 0.48f, 0.69f, 1.f};
    case 5: return {1.00f, 0.54f, 0.33f, 1.f};
    default: return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    }
}

static bool cosmetic_search_matches(const char* name, int id, const char* search) {
    if (!search[0]) return true;
    const std::string id_text = std::to_string(id);
    if (id_text.find(search) != std::string::npos) return true;
    if (!name) return false;
    std::string haystack(name), needle(search);
    for (char& c : haystack) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (char& c : needle) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return haystack.find(needle) != std::string::npos;
}

static void cosmetic_selection_row(int id, int& selected) {
    const char* name = skin_display::skin_display_name(id);
    const int rarity = skin_display::skin_display_rarity(id);
    char fallback[48];
    if (!name) {
        snprintf(fallback, sizeof(fallback), "Skin %d", id);
        name = fallback;
    }
    ImGui::PushID(id);
    ImGui::PushStyleColor(ImGuiCol_Text, cosmetic_rarity_color(rarity));
    if (ImGui::Selectable(name, selected == id)) selected = id;
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("ID %d · %s", id, cosmetic_rarity_name(rarity));
    ImGui::PopID();
}

static const char* knife_family_name(int legacy_id) {
    switch (legacy_id) {
    case 70: return "Обычный нож";
    case 71: return "Bayonet";
    case 72: return "Karambit";
    case 73: return "jKommando";
    case 75: return "Butterfly";
    case 77: return "Flip Knife";
    case 78: return "Kunai";
    case 79: return "Scorpion";
    case 80: return "Tanto";
    case 81: return "Dagger";
    case 82: return "Kukri";
    case 83: return "Stilet";
    case 85: return "Mantis";
    case 86: return "Fang";
    case 88: return "Sting";
    default: return "Неизвестный нож";
    }
}

static void cosmetic_catalog_list(int gameplay_weapon_id, int legacy_knife_id,
                                  int& selection, const char* search) {
    ImGui::BeginChild("##cosmetic_catalog", {0.f, 205.f}, true);
    unsigned visible = 0;
    if (gameplay_weapon_id == 0) {
        for (int glove_id = 3000; glove_id <= 3069; ++glove_id) {
            if (!skin_display::skin_display_is_glove(glove_id)) continue;
            const char* name = skin_display::skin_display_name(glove_id);
            if (!cosmetic_search_matches(name, glove_id, search)) continue;
            cosmetic_selection_row(glove_id, selection);
            ++visible;
        }
    } else {
        for (unsigned int i = 0; i < kSkinCatalogLibmainCount; ++i) {
            const auto& item = kSkinCatalogLibmain[i];
            if (item.inventory_target_weapon_id != gameplay_weapon_id) continue;
            if (legacy_knife_id &&
                skin_display::skin_display_legacy_weapon_id(item.skin_id) != legacy_knife_id)
                continue;
            const char* name = skin_display::skin_display_name(item.skin_id);
            if (!cosmetic_search_matches(name, item.skin_id, search)) continue;
            cosmetic_selection_row(item.skin_id, selection);
            ++visible;
        }
    }
    if (!visible) ImGui::TextDisabled("По этому запросу предметов нет");
    ImGui::EndChild();
}

static void cosmetic_current_selection(int id) {
    if (id <= 0) {
        ImGui::TextDisabled("Без замены");
        return;
    }
    const char* name = skin_display::skin_display_name(id);
    const int rarity = skin_display::skin_display_rarity(id);
    ImGui::TextColored(cosmetic_rarity_color(rarity), "%s", name ? name : "Неизвестный предмет");
    ImGui::TextDisabled("%s · ID %d", cosmetic_rarity_name(rarity), id);
}

void draw_menu(GameData& gd) {
    if (!g_menu_open) return;
    static int page=2;
    if (!plutonium::begin(&g_menu_open,page,g_cfg.menu_accent)) return;
    if (page == 2) {
            plutonium::toggle("ESP", &g_cfg.esp_enabled);
            plutonium::toggle("Бокс", &g_cfg.esp_box);
            static const char* box_styles[] = {"Полный", "Угловой"};
            plutonium::combo("Стиль бокса", &g_cfg.esp_box_style, box_styles, 2);
            plutonium::toggle("Точка головы", &g_cfg.esp_head_dot);
            plutonium::toggle("Линия до цели", &g_cfg.esp_snapline);
            if (g_cfg.esp_snapline) {
                static const char* origins[] = {"Сверху", "Из центра", "Снизу"};
                plutonium::combo("Начало линии", &g_cfg.esp_line_origin, origins, IM_ARRAYSIZE(origins));
                plutonium::slider_float("Толщина линии", &g_cfg.esp_line_thickness, .5f, 5.f, "%.1f px");
                plutonium::toggle("Свой цвет линии", &g_cfg.esp_line_custom_color);
                if (g_cfg.esp_line_custom_color)
                    plutonium::color_edit("Цвет линии", g_cfg.esp_line_color);
            }
            if (plutonium::toggle("Скелет", &g_cfg.esp_skeleton_line))
                nerest::g_engine.set_skeleton(g_cfg.esp_skeleton_line);
            plutonium::toggle("Ник", &g_cfg.esp_name);
            plutonium::toggle("Дистанция", &g_cfg.esp_distance);
            plutonium::toggle("HP-бар", &g_cfg.esp_hpbar);
            plutonium::toggle("Градиент бокса", &g_cfg.esp_gradient);
            plutonium::toggle("Броня", &g_cfg.esp_armor);
            plutonium::toggle("Оружие под игроком", &g_cfg.esp_weapon);
            plutonium::next_column();
            esp_preview();
            plutonium::color_edit("Box color", g_cfg.esp_box_color);
            if (plutonium::toggle("Visibility colors", &g_cfg.esp_color_by_visibility) && g_cfg.esp_color_by_visibility)
                g_cfg.esp_visibility_check = true;
            plutonium::slider_float("Толщина", &g_cfg.esp_thickness, 1.f, 10.f, "%.1f");
            plutonium::color_edit("Обводка", g_cfg.esp_outline_color);
            plutonium::color_edit("Скелет visible", g_cfg.esp_skeleton_visible);
            plutonium::color_edit("Скелет invisible", g_cfg.esp_skeleton_hidden);
            plutonium::toggle("Не рисовать союзников", &g_cfg.esp_ignore_team);
            plutonium::toggle("Не рисовать себя", &g_cfg.esp_ignore_local);
            plutonium::toggle("Ограничить дальность ESP", &g_cfg.esp_distance_limit);
            if (g_cfg.esp_distance_limit)
                plutonium::slider_float("Макс. дистанция", &g_cfg.esp_max_dist, 20.f, 1000.f, "%.0f м");
            plutonium::slider_float("Ширина бокса", &g_cfg.esp_box_width, .15f, .65f, "%.2f от высоты");
            if (plutonium::toggle("Проверка видимости", &g_cfg.esp_visibility_check) && !g_cfg.esp_visibility_check)
                g_cfg.esp_color_by_visibility = false;
            static const char* visibility_modes[] = {"Все игроки", "Только visible", "Только invisible"};
            plutonium::combo("Видимость", &g_cfg.esp_visibility_mode,
                         visibility_modes, IM_ARRAYSIZE(visibility_modes));
            if (plutonium::color_edit("Цвет visible", g_cfg.esp_visible_color))
                g_cfg.esp_color_by_visibility = g_cfg.esp_visibility_check = true;
            if (plutonium::color_edit("Цвет invisible", g_cfg.esp_invisible_color))
                g_cfg.esp_color_by_visibility = g_cfg.esp_visibility_check = true;
            ImGui::Text("Physics visibility: %s",
                visibility_bridge::connected() ? "канал подключён" : "жду ARM-хелпер");
            plutonium::color_edit("Союзник", g_cfg.col_ally);
            plutonium::color_edit("Враг", g_cfg.col_enemy);
    }
    if (page == 0) {
            static const char* bones[] = {"Голова", "Грудь", "Шея", "Живот / позвоночник", "Таз",
                "Левое плечо (рука)", "Левый локоть", "Левая кисть",
                "Правое плечо (рука)", "Правый локоть", "Правая кисть",
                "Левое бедро", "Левое колено", "Левая стопа",
                "Правое бедро", "Правое колено", "Правая стопа",
                "Верх груди", "Левая ключица", "Правая ключица", "Ближайшая к прицелу"};
            static_assert(sizeof(bones) / sizeof(bones[0]) == static_cast<int>(aim_target::Bone::count));
            plutonium::toggle("Aimbot (движение мыши)", &g_cfg.aim_enabled);
            plutonium::toggle("Silent aim", &g_cfg.silent_aim);
            plutonium::toggle("Auto fire (только с silent)", &g_cfg.auto_fire_enabled);
            plutonium::toggle("Auto wall (с проверкой прострела)", &g_cfg.auto_wall_enabled);
            plutonium::slider_float("FOV мыши (радиус, px)", &g_cfg.aim_fov_px, 10.f, 1200.f, "%.0f px");
            plutonium::slider_float("FOV silent (радиус, px)", &g_cfg.silent_fov_px, 10.f, 1200.f, "%.0f px");
            plutonium::combo("Часть тела", &g_cfg.aim_bone, bones, IM_ARRAYSIZE(bones));
            plutonium::combo("Часть тела silent", &g_cfg.silent_bone, bones, IM_ARRAYSIZE(bones));
            plutonium::toggle("Не наводиться на союзников", &g_cfg.aim_team_check);
            plutonium::next_group();
            plutonium::slider_float("Smooth", &g_cfg.aim_smooth, 1.f, 30.f, "%.1f");
            plutonium::slider_float("Чувствительность наведения", &g_cfg.aim_mouse_gain, .05f, 5.f, "%.2f");
            plutonium::toggle("Наводиться только на visible", &g_cfg.aim_visible_only);
            plutonium::slider_float("Дистанция наведения", &g_cfg.aim_max_dist, 1.f, 1000.f, "%.0f м");
            aim_key_combo("Кнопка (удерживать)", g_cfg.aim_key, false);
            aim_key_combo("Вторая кнопка", g_cfg.aim_key2, true);
            plutonium::toggle("Remove spread", &g_cfg.remove_spread);
            plutonium::toggle("Recoil control", &g_cfg.recoil_control);
            const std::uint8_t assist_ui_flags =
                (g_cfg.remove_spread ? SO2_SILENT_NOSPREAD_FLAG : 0) |
                (g_cfg.recoil_control ? SO2_SILENT_RECOIL_CONTROL_FLAG : 0);
            ImGui::Text("Коррекция луча: %s",
                !assist_ui_flags ? "выключена" :
                silent_bridge::assist_applied(assist_ui_flags) ?
                    "ARM получил настройку" :
                silent_bridge::assist_channel_connected() ?
                    "жду подтверждение ARM" : "жду ARM-хелпер v6");
            ImGui::TextUnformatted("Только одиночный луч; проверка при выстреле.");
            plutonium::next_column();
            static const char* fire_bones[] = {"Голова", "Грудь", "Шея", "Живот / позвоночник", "Таз",
                "Левое плечо (рука)", "Левый локоть", "Левая кисть",
                "Правое плечо (рука)", "Правый локоть", "Правая кисть",
                "Левое бедро", "Левое колено", "Левая стопа",
                "Правое бедро", "Правое колено", "Правая стопа",
                "Верх груди", "Левая ключица", "Правая ключица", "Любая видимая часть"};
            static_assert(IM_ARRAYSIZE(fire_bones) == static_cast<int>(aim_target::Bone::count));
            plutonium::combo("Часть тела auto fire", &g_cfg.auto_fire_bone,
                             fire_bones, IM_ARRAYSIZE(fire_bones));
            plutonium::slider_int("Минимальный урон за выстрел", &g_cfg.auto_fire_min_damage,
                                  1, 200, "%d HP");
            ImGui::TextWrapped("Auto fire ждёт подтверждённый хитбокс и оценку урона не ниже порога. Auto wall проверяет пробитие и урон через стену; неизвестная поверхность не вызывает выстрел.");
            ImGui::Text("Расчёт урона: %s",
                damage_bridge::connected() ? "ARM-хелпер подключён" : "жду ARM-хелпер");
            ImGui::TextWrapped("Auto fire: %s", g_auto_fire_wait);
            ImGui::Text("Оценка: %d HP / порог %d HP", 
                g_auto_fire_last.highest_predicted_damage, g_cfg.auto_fire_min_damage);
            ImGui::TextDisabled("Обработка кадра: %.2f мс", g_auto_fire_frame_ms);
            ImGui::Text("Нажатия: %llu / отпускания: %llu / сбои: %llu",
                static_cast<unsigned long long>(g_auto_fire_sent_down.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_auto_fire_sent_up.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_auto_fire_down_failed.load(std::memory_order_relaxed)));
            ImGui::TextDisabled("Последнее удержание: %llu мс",
                static_cast<unsigned long long>(g_auto_fire_last_hold_ms.load(std::memory_order_relaxed)));
            ImGui::Text("Physics visibility: %s",
                visibility_bridge::connected() ? "канал подключён" : "жду ARM-хелпер");
            if (ImGui::TreeNode("Пояснения")) {
                ImGui::TextWrapped("Silent выбирает свежую цель в своём FOV без кнопки; кнопка нужна только для движения мыши. Выстрел остаётся обычным.");
                ImGui::TextWrapped("Больше Smooth — медленнее. При открытом меню и Alt-Tab наведение выключено.");
                ImGui::TextWrapped("Используются реальные кости. Без свежей кости или камеры наведение ждёт данные.");
                ImGui::TreePop();
            }
    }
    if (page == 3) {
            plutonium::toggle("Материалы игроков", &g_cfg.chams);
            plutonium::toggle("Только противники", &g_cfg.chams_team_check);
            plutonium::combo("Материал", &g_cfg.chams_material, "Flat\0Satin\0Fresnel\0Metal\0Plutonium Wireframe\0");
            plutonium::slider_float("Непрозрачность", &g_cfg.chams_strength, 0.f, 1.f, "%.2f");
            if (g_cfg.chams_material == 4) {
                plutonium::slider_float("Толщина сетки", &g_cfg.chams_wire_thickness, 0.f, 800.f, "%.0f");
                plutonium::toggle("Только рёбра", &g_cfg.chams_wire_discard);
                if (!g_cfg.chams_wire_discard) plutonium::color_edit("Заливка сетки", g_cfg.chams_fill_color);
            }
            plutonium::next_column();
            plutonium::toggle("Видимые части", &g_cfg.chams_visible);
            plutonium::color_edit("Visible", g_cfg.chams_visible_color, false);
            plutonium::toggle("Части за препятствиями", &g_cfg.chams_hidden);
            plutonium::color_edit("Invisible", g_cfg.chams_color, false);
            ImGui::Separator();
            ImGui::TextWrapped("Привязка по Unity ObjectToWorld и геометрии тела. Локальные руки и объекты карты исключаются.");
            const auto chams_guest=chams_bridge::status();
            const std::uint64_t chams_now=GetTickCount64();
            const bool chams_fresh=chams_guest.response_time_ms &&
                chams_now>=chams_guest.response_time_ms &&
                chams_now-chams_guest.response_time_ms<=500;
            ImGui::Text("ARM chams: %s", !chams_guest.connected ? "нет соединения" :
                chams_fresh ? "ответ подтверждён" : "жду кадр Unity");
            if (ImGui::TreeNode("Диагностика")) {
                ImGui::Text("Кандидаты: %ld / модели: %ld / проходы: %ld",
                    InterlockedCompareExchange(&g_chams_candidates,0,0),
                    InterlockedCompareExchange(&g_chams_accepted,0,0),
                    InterlockedCompareExchange(&g_chams_passes,0,0));
                if (chams_fresh) {
                    ImGui::Text("ARM: PID %u | цели %u | тела %u | Renderer.enabled %u | offscreen применён %u",
                        chams_guest.guest_pid,chams_guest.target_count,
                        chams_guest.body_count,chams_guest.renderer_enabled,
                        chams_guest.offscreen_applied);
                    ImGui::Text("Дальше 40 м: цели %u | тела %u | Renderer.enabled %u | offscreen применён %u",
                        chams_guest.far_guest_count,chams_guest.far_body_count,
                        chams_guest.far_renderer_enabled,chams_guest.far_offscreen_applied);
                    ImGui::Text("Камера: %s | far clip %.1f м | расширение %s",
                        chams_guest.camera_valid ? "есть" : "нет",
                        chams_guest.camera_far_clip_m,
                        chams_guest.camera_far_clip_applied ? "применено" : "нет");
                    if(chams_guest.far_clip_short_count)
                        ImGui::TextWrapped("За far clip камеры: %u цель(и). Их геометрия отсекается до OpenGL chams.",
                            chams_guest.far_clip_short_count);
                }
                ImGui::TextWrapped("Неизвестный формат модели пропускается. Данные о шейдерах — в cheat.log.");
                ImGui::TreePop();
            }
            if (g_chams_broken) ImGui::TextWrapped("Материалы отключены после ошибки драйвера. Подробности в логе.");
    }
    if (page == 1) {
            plutonium::toggle("Скинченджер", &g_cfg.skinchanger_enabled);
            static int cosmetic_tab = 0;
            static int selected_weapon_id = 44;
            static int selected_knife_family = 75;
            static bool knife_family_initialized = false;
            static char weapon_search[64] = {};
            static char knife_search[64] = {};
            static char glove_search[64] = {};

            if (!knife_family_initialized) {
                const int family = skin_display::skin_display_legacy_weapon_id(g_cfg.skin_ids[70]);
                if (family >= 71 && family <= 88) selected_knife_family = family;
                knife_family_initialized = true;
            }
            const auto skin_players = nerest::cached_players();
            const nerest::Player* current_weapon = nullptr;
            for (const auto& player : skin_players)
                if (player.local && player.weapon_valid) { current_weapon = &player; break; }

            if (ImGui::BeginTabBar("##cosmetic_tabs")) {
                if (ImGui::BeginTabItem("Оружие")) {
                    cosmetic_tab = 0;
                    if (current_weapon && current_weapon->weapon_id < 70) {
                        const char* current_name = nerest::player_weapon_name(current_weapon->weapon_id);
                        if (plutonium::button("Выбрать в руках"))
                            selected_weapon_id = current_weapon->weapon_id;
                        if (current_name) {
                            ImGui::SameLine();
                            ImGui::TextDisabled("%s", current_name);
                        }
                    }
                    const char* selected_name = nerest::player_weapon_name(
                        static_cast<std::uint8_t>(selected_weapon_id));
                    ImGui::SetNextItemWidth(-1.f);
                    if (plutonium::begin_combo("Оружие##cosmetic_weapon", selected_name ? selected_name : "Оружие")) {
                        std::array<bool, 256> seen{};
                        for (unsigned i = 0; i < kSkinCatalogLibmainCount; ++i) {
                            const int id = kSkinCatalogLibmain[i].inventory_target_weapon_id;
                            if (id < 11 || id > 65 || seen[id]) continue;
                            seen[id] = true;
                            const char* name = nerest::player_weapon_name(static_cast<std::uint8_t>(id));
                            if (name && ImGui::Selectable(name, id == selected_weapon_id))
                                selected_weapon_id = id;
                        }
                        plutonium::end_combo();
                    }
                    ImGui::InputText("Поиск##weapon_skin", weapon_search, sizeof(weapon_search));
                    cosmetic_catalog_list(selected_weapon_id, 0,
                        g_cfg.skin_ids[selected_weapon_id], weapon_search);
                    if (g_cfg.skin_ids[selected_weapon_id] > 0 &&
                        plutonium::button("Убрать скин оружия"))
                        g_cfg.skin_ids[selected_weapon_id] = -1;
                    if (ImGui::TreeNode("SkinId вручную")) {
                        int id = std::max(0, g_cfg.skin_ids[selected_weapon_id]);
                        if (plutonium::input_int("ID", &id, 0,
                                std::numeric_limits<std::int32_t>::max()))
                            g_cfg.skin_ids[selected_weapon_id] = id > 0 ? id : -1;
                        ImGui::TreePop();
                    }
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Ножи")) {
                    cosmetic_tab = 1;
                    ImGui::SetNextItemWidth(-1.f);
                    if (plutonium::begin_combo("Тип ножа##knife_family", knife_family_name(selected_knife_family))) {
                        static constexpr int families[] = {
                            71, 72, 73, 75, 77, 78, 79, 80, 81, 82, 83, 85, 86, 88
                        };
                        for (int family : families) {
                            if (ImGui::Selectable(knife_family_name(family),
                                                  selected_knife_family == family)) {
                                selected_knife_family = family;
                                // The game uses gameplay WeaponId 70 for every knife. A
                                // catalog skin selects the family and its mesh together.
                                if (skin_display::skin_display_legacy_weapon_id(
                                        g_cfg.skin_ids[70]) != family) {
                                    g_cfg.skin_ids[70] = -1;
                                    for (unsigned i = 0; i < kSkinCatalogLibmainCount; ++i) {
                                        const auto& entry = kSkinCatalogLibmain[i];
                                        if (entry.inventory_target_weapon_id == 70 &&
                                            skin_display::skin_display_legacy_weapon_id(
                                                entry.skin_id) == family) {
                                            g_cfg.skin_ids[70] = entry.skin_id;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        plutonium::end_combo();
                    }
                    ImGui::InputText("Поиск##knife_skin", knife_search, sizeof(knife_search));
                    cosmetic_catalog_list(70, selected_knife_family, g_cfg.skin_ids[70], knife_search);
                    if (g_cfg.skin_ids[70] > 0 && plutonium::button("Вернуть обычный нож"))
                        g_cfg.skin_ids[70] = -1;
                    ImGui::TextWrapped("Для Butterfly Legacy используется ID 47502. Каталог содержит ID, но наличие модели и анимации подтверждает только игра при экипировке. Переключи оружие и верни нож.");
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Перчатки")) {
                    cosmetic_tab = 2;
                    ImGui::InputText("Поиск##glove", glove_search, sizeof(glove_search));
                    cosmetic_catalog_list(0, 0, g_cfg.glove_id, glove_search);
                    if (g_cfg.glove_id > 0 && plutonium::button("Вернуть обычные перчатки"))
                        g_cfg.glove_id = -1;
                    ImGui::TextWrapped("Перчатки применяются только к локальной модели рук после обновления оружия.");
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
            plutonium::next_column();
            ImGui::TextUnformatted("Выбранный предмет");
            if (cosmetic_tab == 0) {
                const char* name = nerest::player_weapon_name(
                    static_cast<std::uint8_t>(selected_weapon_id));
                ImGui::TextDisabled("%s", name ? name : "Оружие");
                cosmetic_current_selection(g_cfg.skin_ids[selected_weapon_id]);
            } else if (cosmetic_tab == 1) {
                ImGui::TextDisabled("%s / игровой Knife", knife_family_name(selected_knife_family));
                cosmetic_current_selection(g_cfg.skin_ids[70]);
            } else {
                ImGui::TextDisabled("Перчатки");
                cosmetic_current_selection(g_cfg.glove_id);
            }
            ImGui::Separator();
            ImGui::Text("Скины: %s",
                        skin_bridge::connected() ? "ARM-хелпер подключён" : "жду ARM-хелпер");
            ImGui::Text("Перчатки: %s",
                        glove_bridge::connected() ? "ARM-хелпер подключён" : "жду ARM-хелпер");
            ImGui::TextWrapped("Названия взяты из каталога предметов; неизвестная редкость показана серым.");
            if (plutonium::button("Сохранить косметику")) g_cfg.save();
    }
    if (page == 5) {
            if (plutonium::toggle("Третье лицо", &g_cfg.third_person))
                nerest::g_engine.set_third_person(g_cfg.third_person);
            if (plutonium::slider_int("Дистанция", &g_cfg.third_person_distance, 1, 5, "%d м"))
                nerest::g_engine.set_third_person_distance(g_cfg.third_person_distance);
            plutonium::next_column();
            ImGui::TextUnformatted(gameplay_status(nerest::g_engine.third_person_state(), g_cfg.third_person));
            ImGui::TextWrapped("Камера отводится назад. Коллизия со стенами и видимость своего тела не включаются.");
            ImGui::TextWrapped("При смерти и выходе из матча обычный вид возвращается автоматически.");
    }
    if (page == 11) {
            plutonium::toggle("Bunnyhop", &g_cfg.bunnyhop_enabled);
            plutonium::slider_float("Прибавка за прыжок", &g_cfg.bunnyhop_gain, 0.f, 100.f, "%.0f %%");
            plutonium::slider_float("Цель скорости / лимит прыжка", &g_cfg.bunnyhop_limit, 5.f, 40.f, "%.1f м/с");
            plutonium::next_column();
            ImGui::TextWrapped("Удерживать Mouse5. Space должен быть назначен на прыжок в BlueStacks.");
            ImGui::TextWrapped("После включения, меню и Alt-Tab отпустите Mouse5 перед новым удержанием.");
            ImGui::Text("Скорость по перемещению: %.1f м/с", bunnyhop_speed());
            ImGui::Text("Задано целей разгона: %u", bunnyhop_impulses());
            const auto bh = bunnyhop_status();
            const char* message = "Выключено";
            switch (bh) {
            case nerest::bhop::State::waiting: message = "Ожидание игрока / Mouse5"; break;
            case nerest::bhop::State::ready: message = "На земле"; break;
            case nerest::bhop::State::airborne: message = "В воздухе"; break;
            case nerest::bhop::State::boosted: message = "Цель воздушного разгона обновлена"; break;
            case nerest::bhop::State::read_error: message = "Нет согласованного состояния движения"; break;
            case nerest::bhop::State::write_error: message = "Ошибка записи / восстановления параметров"; break;
            case nerest::bhop::State::input_error: message = "Ошибка ввода"; break;
            default: break;
            }
            ImGui::TextWrapped("%s", message);
            if (bunnyhop_paused()) ImGui::TextWrapped("Пауза после Enter/Esc или ошибки ввода. Выключите и включите Bunnyhop.");
            ImGui::TextWrapped("Прибавка только при новом прыжке; высота прыжка не меняется.");
    }
    if (page == 12) {
            plutonium::toggle("Anti-aim", &g_cfg.anti_aim_enabled);
            int mode = g_cfg.anti_aim_pitch_mode - 1;
            if (plutonium::combo("Режим питча", &mode, "Фиксированный\0Джиттер A/B\0"))
                g_cfg.anti_aim_pitch_mode = mode + 1;
            plutonium::slider_float("Питч A", &g_cfg.anti_aim_pitch_a, -89.f, 89.f, "%.0f°");
            if (g_cfg.anti_aim_pitch_mode == 2)
                plutonium::slider_float("Питч B", &g_cfg.anti_aim_pitch_b, -89.f, 89.f, "%.0f°");
            if (g_cfg.anti_aim_pitch_mode == 2 || g_cfg.anti_aim_yaw_mode == 2)
                plutonium::slider_int("Интервал переключения", &g_cfg.anti_aim_interval_ms, 50, 1000, "%d мс");
            plutonium::combo("Режим yaw", &g_cfg.anti_aim_yaw_mode,
                             "Без изменения\0Смещение\0Джиттер A/B\0Вращение\0");
            if (g_cfg.anti_aim_yaw_mode == 1 || g_cfg.anti_aim_yaw_mode == 2)
                plutonium::slider_float("Yaw A", &g_cfg.anti_aim_yaw_a, -180.f, 180.f, "%.0f°");
            if (g_cfg.anti_aim_yaw_mode == 2)
                plutonium::slider_float("Yaw B", &g_cfg.anti_aim_yaw_b, -180.f, 180.f, "%.0f°");
            if (g_cfg.anti_aim_yaw_mode == 3)
                plutonium::slider_float("Скорость вращения", &g_cfg.anti_aim_spin_dps,
                                        -720.f, 720.f, "%.0f°/с");
            plutonium::next_column();
            const auto state = anti_aim_status();
            const char* message = "Выключено";
            switch (state) {
            case nerest::anti_aim::State::active: message = "Хелпер передал изменённую копию команды в сериализатор"; break;
            case nerest::anti_aim::State::configured: message = "Канал подключён; изменённых команд пока нет"; break;
            case nerest::anti_aim::State::observing: message = "Ожидание канала хелпера"; break;
            case nerest::anti_aim::State::waiting: message = "Ожидание локального игрока"; break;
            case nerest::anti_aim::State::suspended: message = "Расчёт углов приостановлен"; break;
            case nerest::anti_aim::State::read_error: message = "Нет состояния углов игрока"; break;
            case nerest::anti_aim::State::write_error: message = "Ошибка передачи настроек хелперу"; break;
            default: break;
            }
            ImGui::TextWrapped("Состояние: %s", message);
            ImGui::Text("Канал хелпера: %s", anti_aim_guest_connected()
                ? "подключён" : "нет соединения");
            const char* gate = "Команда ещё не наблюдалась";
            switch (anti_aim_guest_gate_reason()) {
            case SO2_AA_GATE_FORWARDED: gate = "Копия передана сериализатору"; break;
            case SO2_AA_GATE_READY: gate = "Копия подготовлена"; break;
            case SO2_AA_GATE_DISABLED: gate = "Настройка выключена"; break;
            case SO2_AA_GATE_STALE_SETTINGS: gate = "Настройка устарела"; break;
            case SO2_AA_GATE_INVALID_COMMAND: gate = "Некорректная команда"; break;
            case SO2_AA_GATE_ATTACK: gate = "Пауза на выстреле"; break;
            case SO2_AA_GATE_MOVEMENT: gate = "Пауза при движении"; break;
            case SO2_AA_GATE_STATIONARY_WAIT: gate = "Пауза после движения"; break;
            case SO2_AA_GATE_INVALID_ANGLES: gate = "Некорректные углы команды"; break;
            case SO2_AA_GATE_NO_MODE: gate = "Режим углов не выбран"; break;
            case SO2_AA_GATE_INVALID_SETTINGS: gate = "Некорректные настройки"; break;
            case SO2_AA_GATE_NO_CLOCK: gate = "Нет времени хелпера"; break;
            case SO2_AA_GATE_INVALID_ARGUMENT: gate = "Нет данных команды"; break;
            default: break;
            }
            const auto gate_age = anti_aim_guest_gate_age_ms();
            if (gate_age != std::numeric_limits<unsigned>::max() && gate_age <= 500)
                ImGui::TextWrapped("Команда: %s (тик %u, %u мс назад; проверок %u)",
                    gate, anti_aim_guest_gate_tick(), gate_age,
                    anti_aim_guest_gate_count());
            else
                ImGui::TextWrapped("Команда: нет свежего ответа сериализатора");
            const auto shadow_age = anti_aim_guest_shadow_age_ms();
            if (shadow_age != std::numeric_limits<unsigned>::max())
                ImGui::Text("Передач сериализатору: %u; последняя %u мс назад",
                    anti_aim_guest_shadow_count(), shadow_age);
            else
                ImGui::Text("Передач сериализатору: %u", anti_aim_guest_shadow_count());
            if (anti_aim_guest_shadow_count())
                ImGui::Text("Последние углы копии: pitch %.1f°, yaw %.1f°",
                    anti_aim_guest_shadow_pitch(), anti_aim_guest_shadow_yaw());
            if (g_cfg.anti_aim_pitch_mode == 2)
                ImGui::TextWrapped("Задано: питч A/B %.0f° / %.0f°",
                    g_cfg.anti_aim_pitch_a, g_cfg.anti_aim_pitch_b);
            else
                ImGui::TextWrapped("Задано: питч %.0f°", g_cfg.anti_aim_pitch_a);
            switch (g_cfg.anti_aim_yaw_mode) {
            case 1: ImGui::TextWrapped("Задано: yaw-смещение %.0f°", g_cfg.anti_aim_yaw_a); break;
            case 2: ImGui::TextWrapped("Задано: yaw A/B %.0f° / %.0f°",
                        g_cfg.anti_aim_yaw_a, g_cfg.anti_aim_yaw_b); break;
            case 3: ImGui::TextWrapped("Задано: yaw-вращение %.0f°/с",
                        g_cfg.anti_aim_spin_dps); break;
            default: ImGui::TextWrapped("Задано: yaw без изменения"); break;
            }
            ImGui::TextWrapped("Счётчик подтверждает локальную передачу копии сериализатору. Во время движения и выстрела подмена команды пропускается; локальная камера сохраняется.");
            ImGui::TextWrapped("Работает только стоя; после движения пауза 1 с. При выстреле, прицеливании и открытом меню — пауза.");
    }
    if (page == 6) {
            g_cfg.sky_color_enabled = false;
            ImGui::TextUnformatted("Night Mode / освещение мира");
            plutonium::toggle("Night Mode", &g_cfg.night_mode);
            plutonium::slider_float("Верхний свет", &g_cfg.night_sky, 0.f, 1.f, "%.2f");
            plutonium::slider_float("Горизонт", &g_cfg.night_equator, 0.f, 1.f, "%.2f");
            plutonium::slider_float("Нижний свет", &g_cfg.night_ground, 0.f, 1.f, "%.2f");
            plutonium::slider_float("Солнце", &g_cfg.night_sun, 0.f, 1.f, "%.2f");
            plutonium::slider_float("Отражения", &g_cfg.night_reflection, 0.f, 1.f, "%.2f");
            plutonium::color_edit("Оттенок освещения", g_cfg.night_tint, false);
            ImGui::Separator();
            plutonium::toggle("Цветной экранный свет", &g_cfg.ambient_overlay_enabled);
            if (g_cfg.ambient_overlay_enabled) {
                plutonium::color_edit("Цвет экранного света", g_cfg.ambient_overlay_color, false);
                plutonium::slider_float("Сила экранного света", &g_cfg.ambient_overlay_intensity, 0.f, .85f, "%.2f");
                plutonium::toggle("Пульсация света", &g_cfg.ambient_overlay_pulse);
                if (g_cfg.ambient_overlay_pulse)
                    plutonium::slider_float("Скорость пульсации", &g_cfg.ambient_overlay_pulse_speed, .5f, 5.f, "%.1f");
            }
            world_lighting::draw_status();
            ImGui::Separator();
            ImGui::TextUnformatted("Grenade prediction");
            plutonium::toggle("Grenade prediction", &g_cfg.grenade_prediction);
            plutonium::color_edit("Цвет траектории", g_cfg.grenade_color);
            plutonium::slider_float("Свечение линии", &g_cfg.grenade_glow, 0.f, 2.f, "%.1f");
            const auto grenade_status = grenade_prediction::snapshot();
            ImGui::Text("Коллизии карты: %s", grenade_status.connected ?
                        (grenade_status.ready ? "Unity Physics" : "ожидание Unity") :
                        "ожидание нового ARM-хелпера");
            ImGui::Text("Бросок: %s", !g_grenade_held_id ? "возьми гранату" :
                        g_grenade_throw_profile_ready ? "параметры оружия прочитаны" :
                        "ожидание параметров текущей гранаты");
            ImGui::Text("Старт броска: %s; точек: %u",
                        grenade_status.path.source == SO2_GRENADE_SOURCE_NATIVE ?
                            "баллистика игры" :
                        grenade_status.path.source == SO2_GRENADE_SOURCE_EXACT ?
                            "игровой старт" :
                        grenade_status.path.source == SO2_GRENADE_SOURCE_FALLBACK ?
                            "приближение" : "ожидание",
                        grenade_status.path.count);
            ImGui::TextWrapped("Небо загружается как материал Unity для основной камеры. Исходные настройки восстанавливаются при выключении.");
            ImGui::TextWrapped("Дождь и туман используют отдельные Unity AssetBundle.");
            plutonium::next_column();
            asset_bundles::draw_menu();
    }
    if (page == 4) {
            plutonium::toggle("Радар", &g_cfg.radar_enabled);
            static const char* radar_styles[] = {"Круг", "Квадрат", "Стрелки"};
            plutonium::combo("Стиль", &g_cfg.radar_style, radar_styles, 3);
            plutonium::slider_float("Позиция X", &g_cfg.radar_pos[0],
                0.f, std::max(0.f, g_host_w - g_cfg.radar_size), "%.0f");
            plutonium::slider_float("Позиция Y", &g_cfg.radar_pos[1],
                0.f, std::max(0.f, g_host_h - g_cfg.radar_size), "%.0f");
            plutonium::next_column();
            plutonium::slider_float("Размер", &g_cfg.radar_size, 80.f, 500.f);
            plutonium::slider_float("Радиус (м)", &g_cfg.radar_range, 20.f, 300.f);
            ImGui::TextWrapped("Показываются живые игроки из актуального снимка матча.");
    }
    if (page == 13) {
            ImGui::TextUnformatted("Эффекты попадания");
            plutonium::toggle("Число урона", &g_cfg.hits_markers);
            plutonium::toggle("Частицы при попадании", &g_cfg.hits_particles);
            plutonium::toggle("Вспышка при убийстве", &g_cfg.hits_death_effect);
            plutonium::toggle("Кольцо при убийстве", &g_cfg.hits_death_ring);
            ImGui::Separator();
            plutonium::toggle("Хитлог", &g_cfg.hits_logs);
            if (g_cfg.hits_logs) {
                plutonium::slider_float("Размер хитлога", &g_cfg.hits_log_size, 10.f, 26.f, "%.0f");
                plutonium::slider_float("Время хитлога", &g_cfg.hits_log_duration, 1.f, 8.f, "%.1f с");
                plutonium::slider_float("Смешение цвета", &g_cfg.hits_log_mix, 0.f, .5f, "%.2f");
                plutonium::color_edit("Цвет хитлога A", g_cfg.hits_log_color_a);
                plutonium::color_edit("Цвет хитлога B", g_cfg.hits_log_color_b);
            }
            ImGui::Separator();
            plutonium::toggle("Звук попадания", &g_cfg.hits_sound);
            if (g_cfg.hits_sound) {
                plutonium::slider_float("Громкость", &g_cfg.hits_sound_vol, 0.f, 1.f);
                static const char* sound_styles[] = {
                    "Hit", "Hitmarker 2", "Nyaa", "Critical", "Foto"};
                plutonium::combo("Звук попадания##style", &g_cfg.hits_sound_hit_style,
                    sound_styles, 5);
                plutonium::combo("Звук убийства##style", &g_cfg.hits_sound_kill_style,
                    sound_styles, 5);
            }
            if (plutonium::button("Тест: попадание")) hit_feedback::test_sound(false);
            ImGui::SameLine();
            if (plutonium::button("Тест: убийство")) hit_feedback::test_sound(true);
            plutonium::next_column();
            ImGui::TextUnformatted("Трассеры выстрелов");
            plutonium::toggle("Трассеры", &g_cfg.tracers_enabled);
            if (g_cfg.tracers_enabled) {
                plutonium::toggle("Только мои", &g_cfg.tracer_mine_only);
                static const char* tracer_modes[] = {"Экранная линия", "Проекция мира"};
                plutonium::combo("Вид линии", &g_cfg.tracer_mode, tracer_modes, 2);
                plutonium::slider_float("Длительность", &g_cfg.tracer_lifetime, .08f, 3.f, "%.2f с");
                plutonium::slider_float("Толщина", &g_cfg.tracer_thickness, .5f, 8.f, "%.1f");
                plutonium::toggle("Искра на конце", &g_cfg.tracer_spark);
                plutonium::toggle("Затухание", &g_cfg.tracer_fade);
                plutonium::color_edit("Цвет трассера", g_cfg.tracer_color);
            }
            ImGui::Separator();
            ImGui::TextUnformatted("Хуки попаданий (guest x64):");
            ImGui::Text("  ake::ghiz (HitRequest):  %s", so2::hits::hooked_ghiz() ? "OK" : "-");
            ImGui::Text("  hyi::actn (DamageData):  %s", so2::hits::hooked_actn() ? "OK" : "-");
            ImGui::Text("  vfp::suij (SurfaceHit):  %s", so2::hits::hooked_suij() ? "OK" : "-");
            const auto feedback = so2::feedback_bridge::status();
            ImGui::Text("ARM feedback (4446): %s", feedback.connected ? "connected" : "disconnected");
            ImGui::Text("  shot=%llu  hit=%llu  damage=%llu",
                        static_cast<unsigned long long>(feedback.shots),
                        static_cast<unsigned long long>(feedback.hits),
                        static_cast<unsigned long long>(feedback.damages));
            const auto effects = hit_feedback::status();
            ImGui::Text("Host visual: T %llu / M %llu / L %llu",
                        static_cast<unsigned long long>(effects.queued_tracers),
                        static_cast<unsigned long long>(effects.queued_markers),
                        static_cast<unsigned long long>(effects.queued_logs));
            ImGui::Text("На экране: T %u / M %u / L %u",
                        effects.active_tracers, effects.active_markers, effects.active_logs);
            ImGui::Text("Кадры: %llu  очередь переполнена: %llu",
                        static_cast<unsigned long long>(effects.rendered_frames),
                        static_cast<unsigned long long>(effects.dropped_visuals));
            ImGui::Separator();
            ImGui::TextWrapped("Маркер, частицы и хитлог срабатывают только по подтверждённому урону. Трассер выстрела не подтверждает попадание.");
    }
    if (page == 10) {
            ImGui::TextUnformatted("Локальный ник для определения своего игрока:");
            ImGui::InputText("##localnick", g_cfg.local_nick, sizeof(g_cfg.local_nick));
            if (plutonium::button("Применить ник")) {
                nerest::g_engine.set_local_nick(g_cfg.local_nick);
                g_cfg.save();
            }
            ImGui::Separator();
            plutonium::toggle("Вотермарка", &g_cfg.watermark);
            plutonium::toggle("Диагностика на экране", &g_cfg.debug_hud);
            plutonium::color_edit("Акцент меню", g_cfg.menu_accent, false);
            if (plutonium::button("Сохранить конфиг")) g_cfg.save();
            ImGui::SameLine();
            if (plutonium::button("Загрузить конфиг")) g_cfg.load();
            ImGui::Separator();
            plutonium::next_column();
            ImGui::Text("il2cpp base: 0x%llX", (unsigned long long)so2::g_il2cpp.base);
            ImGui::Text("native x64: %s", gd.native_mode() ? "да" : "НЕТ (ARM/AST!)");
            ImGui::Text("сущностей: %d", (int)gd.snap().players.size());
            ImGui::Text("guest: %.0fx%.0f  host: %.0fx%.0f",
                        gd.snap().guest_w, gd.snap().guest_h, g_host_w, g_host_h);
    }
    plutonium::end();
}

static void draw_tracked_esp() {
    static esp_visibility::Hold visibility_hold;
    if (!g_cfg.esp_enabled) {
        visibility_hold.clear();
        // конфиг выключил ESP — но статус движка всё равно показываем (диагностика)
        char sb0[160];
        snprintf(sb0, 160, "nerest(off): %s", nerest::g_engine.state());
        if(g_cfg.debug_hud) ImGui::GetBackgroundDrawList()->AddText(ImVec2(12, 30),
            IM_COL32(200, 200, 90, 220), sb0);
        return;
    }
    // Render diagnostics only when requested. Tracker::vp() refreshes memory
    // under its lock, so calling it twice on every ESP frame costs real time.
    uint64_t players_published_ms = 0;
    auto npl = nerest::cached_players(&players_published_ms);
    if (g_cfg.debug_hud) {
        char sb[160];
        static uint64_t tracker_debug_at = 0;
        static int vpok = 0;
        static std::vector<MirrorGroup> gdbg;
        const uint64_t tracker_now = GetTickCount64();
        if (!tracker_debug_at || tracker_now < tracker_debug_at ||
            tracker_now - tracker_debug_at >= 250) {
            float matrix[16];
            vpok = g_tracker.vp(matrix) ? 1 : 0;
            gdbg = g_tracker.groups();
            tracker_debug_at = tracker_now;
        }
        snprintf(sb, 160, "nerest: %s | сущн %zu | vp=%d | pid %u",
                 nerest::g_engine.state(), npl.size(), vpok,
                 nerest::g_engine.game_pid());
        ImU32 stc = nerest::g_engine.in_match()
                    ? IM_COL32(120, 255, 120, 235) : IM_COL32(255, 210, 90, 230);
        ImGui::GetBackgroundDrawList()->AddText(ImVec2(12, 30), stc, sb);
        char db[160];
        int selfn = 0;
        for (auto& g : gdbg) if (g.is_self) selfn = 1;
        int withhp = 0;
        for (auto& g : gdbg) if (g.hp > 0) withhp++;
        snprintf(db, 160, "ESP dbg: vp=%d groups=%u self=%d hp>0=%d | LOS %s",
                 vpok, (unsigned)gdbg.size(), selfn, withhp,
                 visibility_bridge::connected() ? "connected" : "-");
        ImGui::GetBackgroundDrawList()->AddText(ImVec2(12, 62), IM_COL32(255, 220, 90, 230), db);
        if (gdbg.size() >= 1) {
            const MirrorGroup* s = nullptr;
            for (auto& g : gdbg) if (g.is_self) { s = &g; break; }
            if (s) {
                snprintf(db, 160, "self=(%.1f, %.1f, %.1f) z%u", s->x, s->y, s->z, (unsigned)s->addrs.size());
                ImGui::GetBackgroundDrawList()->AddText(ImVec2(12, 78), IM_COL32(255, 220, 90, 200), db);
            }
        }
    }
    // Проверенная VP-матрица; резервная проекция только из направления камеры.
    {
        ImDrawList* ndl = ImGui::GetBackgroundDrawList();
        // The reader already publishes an atomic snapshot. A render-frame
        // timestamp would keep stale positions alive indefinitely.
        const uint64_t render_now = GetTickCount64();
        if (npl.empty() || !players_published_ms || players_published_ms > render_now ||
            render_now - players_published_ms > 250) return;
        auto& players = npl;

        const float camera_setback = nerest::g_engine.camera_setback();
        const nerest::Player* nself = nullptr;
        for (const auto& player : players)
            if (player.local && player.hp > 0) { nself = &player; break; }
        if (!nself) {
            const auto owner = nerest::g_engine.effective_owner();
            for (const auto& player : players)
                if (owner && player.owner == owner && player.hp > 0) {
                    nself = &player;
                    break;
                }
        }

        float vpm[16] = {};
        camera_projection::CameraFrame camera;
        bool have_vp = false;
        const char* vp_src = "none";
        // Never identify self by movement or W depth: everyone can move, and
        // many unrelated positions lie on the same camera plane.
        auto accept_camera = [&](const float* candidate, const char* source) {
            camera_projection::CameraFrame frame;
            if (g_host_h <= 0.f || !camera_projection::inspect(
                    candidate, frame, g_host_w / g_host_h)) return false;
            const nerest::Player* matched = nself;
            if (matched) {
                if (!camera_projection::matches_local(frame,
                        {matched->x, matched->y, matched->z}, camera_setback)) return false;
            } else {
                if (camera_setback > 0.f) return false;
                for (const auto& player : players) {
                    if (!player.owner || player.hp == 0) continue;
                    if (!camera_projection::matches_local(frame,
                            {player.x, player.y, player.z}, 0.f, 1.25f)) continue;
                    if (matched) return false; // Ambiguous nearby players.
                    matched = &player;
                }
                if (!matched) return false;
            }
            nself = matched;
            camera = frame;
            memcpy(vpm, candidate, sizeof(vpm));
            vp_src = source;
            have_vp = true;
            return true;
        };

        float candidate[16] = {}, native_matrix[16] = {};
        camera_projection::CameraFrame native_frame;
        const bool native_ok = nerest::g_engine.camera_matrix(native_matrix) &&
            camera_projection::inspect(native_matrix,native_frame,g_host_w/g_host_h);
        if (scene_camera_matrix(candidate)) {
            camera_projection::CameraFrame gpu_frame;
            if (camera_projection::inspect(candidate,gpu_frame,g_host_w/g_host_h)) {
                // Unity render textures may invert clip Y. ImGui uses top-left Y.
                if (native_ok ? dot(gpu_frame.up,native_frame.up)<0.f : gpu_frame.up.y<0.f)
                    for (const int row_y : {1,5,9,13}) candidate[row_y] = -candidate[row_y];
                accept_camera(candidate,"gpu");
                // Keep the current native pose when its lens matches the GPU;
                // otherwise use the observed shader projection (zoom/aspect).
                if (have_vp && native_ok &&
                    std::fabs(camera.focal_x/native_frame.focal_x-1.f)<.02f &&
                    std::fabs(camera.focal_y/native_frame.focal_y-1.f)<.02f)
                    accept_camera(native_matrix,"camera");
            }
        }
        if (!have_vp && native_ok) accept_camera(native_matrix,"camera");
        if (!have_vp) {
            const uint64_t timestamp = so2::g_vp_live_ms;
            if (timestamp && GetTickCount64() - timestamp < 400) {
                const long sequence = so2::g_vp_seq;
                if ((sequence & 1) == 0) {
                    memcpy(candidate, (const void*)so2::g_vp_live, sizeof(candidate));
                    if (sequence == so2::g_vp_seq) accept_camera(candidate, "host");
                }
            }
        }

        // An angle source alone has no FOV. Reuse a recently verified lens
        // for a short camera-read gap; never invent a 75-degree projection.
        static uint64_t lens_ms = 0;
        static float lens_vfov = 0.f, lens_eye_height = 1.6f;
        const uint64_t camera_now = GetTickCount64();
        if (have_vp) {
            lens_ms = camera_now;
            lens_vfov = 2.f*std::atan(1.f/camera.focal_y)*57.29578f;
            lens_eye_height = std::clamp(camera.eye.y-nself->y+camera.forward.y*camera_setback,.3f,2.2f);
        }
        const bool angle_fallback = !have_vp && nself && nerest::g_engine.cam_dir_valid() &&
            lens_ms && camera_now >= lens_ms && camera_now-lens_ms<150;
        if (!have_vp && !angle_fallback) {
            if(g_cfg.debug_hud) ndl->AddText(ImVec2(12, 108), IM_COL32(255, 210, 90, 230),
                "ESP: нет подтверждённой камеры / local player");
            return;
        }
        if (angle_fallback) vp_src = "angles";
        const float my_yaw = have_vp
            ? std::atan2(camera.forward.x, camera.forward.z) * 57.29578f
            : nerest::g_engine.cam_yaw();
        const float my_pitch = have_vp
            ? std::asin((std::max)(-1.f, (std::min)(1.f, camera.forward.y))) * 57.29578f
            : nerest::g_engine.cam_pitch();

        auto proj2d = [&](float wx, float wy, float wz, float& sx, float& sy, float& depth) {
            camera_projection::ScreenPoint point;
            const bool projected = have_vp
                ? camera_projection::project(vpm, {wx, wy, wz}, g_host_w, g_host_h, point)
                : camera_projection::project_angles({nself->x, nself->y, nself->z},
                    lens_eye_height, camera_setback, my_yaw, my_pitch, lens_vfov,
                    {wx, wy, wz}, g_host_w, g_host_h, point);
            sx = point.x;
            sy = point.y;
            depth = point.depth;
            return projected;
        };

        const auto point_visibility = [&](const nerest::Player& player, Vector3 point) {
            if (!g_cfg.esp_visibility_check || player.local ||
                !player.guest_pid || !player.ake_ptr || !player.owner)
                return SceneVisibility::unknown;
            return visibility_bridge::lookup_esp(player.guest_pid, player.ake_ptr,
                                                 player.owner, point);
        };
        auto player_visibility = [&](const nerest::Player& player) {
            if (!g_cfg.esp_visibility_check || player.local || !player.ake_ptr)
                return SceneVisibility::unknown;
            bool any_point = false;
            bool unresolved = false;
            for (const auto bone : {nerest::BodyBone::head,
                                    nerest::BodyBone::chest,
                                    nerest::BodyBone::hips}) {
                if (!player.skeleton.has(bone)) continue;
                any_point = true;
                const auto result = point_visibility(player, player.skeleton.position(bone));
                if (result == SceneVisibility::visible) return result;
                if (result == SceneVisibility::unknown) unresolved = true;
            }
            return any_point && !unresolved ? SceneVisibility::invisible
                                            : SceneVisibility::unknown;
        };

        // КАЛИБРОВОЧНЫЙ КРЕСТ: X в центре экрана — должен совпадать с прицелом
        if(g_cfg.debug_hud) {
            ImDrawList* dl = ImGui::GetBackgroundDrawList();
            float cx = g_host_w * 0.5f, cy = g_host_h * 0.5f;
            dl->AddLine(ImVec2(cx-15, cy), ImVec2(cx+15, cy), IM_COL32(0, 255, 255, 200), 2);
            dl->AddLine(ImVec2(cx, cy-15), ImVec2(cx, cy+15), IM_COL32(0, 255, 255, 200), 2);
        }
        const int lteam = nself->team;
        int boxes = 0;
        // ДЕБАГ: self и проекция первой сущности
        {
            char dbg[256];
            const nerest::Player* e0 = &players[0];
            for (auto& q : players) if (&q != nself) { e0 = &q; break; }
            float tsx, tsy, tdep;
            bool tok = proj2d(e0->x, e0->y, e0->z, tsx, tsy, tdep);
            snprintf(dbg, 256, "VP:%s yaw=%.0f pit=%.0f SELF o=%d(%.1f,%.1f,%.1f) | e0(%.1f,%.1f,%.1f)%s(%.0f,%.0f,d=%.0f)",
                     vp_src, my_yaw, my_pitch, nself->owner,
                     nself->x, nself->y, nself->z,
                     e0->x, e0->y, e0->z, tok ? "OK" : "FAIL", tsx, tsy, tdep);
            if(g_cfg.debug_hud) ImGui::GetBackgroundDrawList()->AddText(ImVec2(12, 108),
                IM_COL32(255, 255, 100, 230), dbg);
        }
        if (!g_cfg.esp_visibility_check || !visibility_bridge::connected())
            visibility_hold.clear();
        for (auto& p : players) {
            if (p.hp == 0) continue;   // мёртвый (y-фильтр снят: на части
                                       // карт базовая высота уходит ниже -30)
            if (p.owner == nself->owner && g_cfg.esp_ignore_local) continue;
            if (!p.local && p.hp == 0) continue;
            if (lteam >= 0 && p.team == lteam && g_cfg.esp_ignore_team) continue;
            float dx = p.x-nself->x, dy2 = p.y-nself->y, dz = p.z-nself->z;
            float dist = sqrtf(dx*dx + dy2*dy2 + dz*dz);
            if (!std::isfinite(dist) || (g_cfg.esp_distance_limit && dist > g_cfg.esp_max_dist)) continue;
            const SceneVisibility observed_visibility = player_visibility(p);
            const SceneVisibility visibility = g_cfg.esp_visibility_check
                ? visibility_hold.resolve(render_now, p.guest_pid, p.ake_ptr,
                    p.owner, p.inst, {p.x, p.y, p.z}, observed_visibility,
                    visibility_bridge::connected())
                : observed_visibility;
            if (!esp_visibility_allowed(visibility)) continue;
            const ImU32 c = esp_color(p, lteam, visibility);


            using B = nerest::BodyBone;
            const float yaw_radians = my_yaw * .01745329252f;
            const Vector3 camera_right = have_vp ? camera.right
                : Vector3{std::cos(yaw_radians), 0.f, -std::sin(yaw_radians)};
            camera_projection::ScreenBox box;
            auto project_point = [&](Vector3 world, camera_projection::ScreenPoint& point) {
                return proj2d(world.x, world.y, world.z, point.x, point.y, point.depth);
            };
            const bool have_box = camera_projection::player_box({p.x,p.y,p.z}, p.head_y, p.skeleton,
                    camera_right, g_host_w, g_host_h, g_cfg.esp_box_width,
                    project_point, box);
            // The connected-line ESP has its own projected joints. A rejected
            // box does not mean that every joint is outside the viewport.
            if (!have_box && (!g_cfg.esp_skeleton_line || !p.skeleton.mask)) continue;
            if (have_box)
                plutonium::box(ndl,{box.left,box.top},{box.right,box.bottom},c,g_cfg);
            if (g_cfg.esp_skeleton_line && p.skeleton.mask) {
                using B = nerest::BodyBone;
                auto segment = [&](B from, B to) {
                    if (!p.skeleton.has(from) || !p.skeleton.has(to)) return;
                    const auto a = p.skeleton.position(from), b = p.skeleton.position(to);
                    if (len3(a - b) > 2.f) return;
                    float ax, ay, az, bx, by, bz;
                    if (!proj2d(a.x, a.y, a.z, ax, ay, az) || !proj2d(b.x, b.y, b.z, bx, by, bz)) return;
                    camera_projection::ScreenPoint line_a{ax,ay,az}, line_b{bx,by,bz};
                    if (!camera_projection::clip_screen_segment(line_a,line_b,g_host_w,g_host_h)) return;
                    SceneVisibility bone_visibility = g_cfg.esp_visibility_check
                        ? point_visibility(p, b) : visibility;
                    if (bone_visibility == SceneVisibility::unknown)
                        bone_visibility = visibility;
                    const ImU32 bone_color=skeleton_color(bone_visibility);
                    ndl->AddLine(ImVec2(line_a.x,line_a.y),ImVec2(line_b.x,line_b.y),
                                 bone_color,2.25f);
                };
                if(p.skeleton.has(B::head)) {
                    const auto head=p.skeleton.position(B::head);
                    float x,y,z;
                    if(proj2d(head.x,head.y,head.z,x,y,z) &&
                       x>=0.f && x<=g_host_w && y>=0.f && y<=g_host_h) {
                        SceneVisibility hv = g_cfg.esp_visibility_check
                            ? point_visibility(p, head) : visibility;
                        if (hv == SceneVisibility::unknown) hv = visibility;
                        const float radius = have_box
                            ? std::clamp((box.right-box.left)*.15f,2.f,30.f) : 4.f;
                        ndl->AddCircle({x,y},radius,
                            skeleton_color(hv),30,2.25f);
                    }
                }
                const B torso = p.skeleton.has(B::upper_chest) ? B::upper_chest : B::chest;
                segment(B::hips, B::spine); segment(B::spine, B::chest);
                if (torso == B::upper_chest) segment(B::chest, torso);
                segment(torso, B::neck); segment(B::neck, B::head);
                for (const auto& side : {std::array<B,4>{B::left_shoulder,B::left_upper_arm,B::left_lower_arm,B::left_hand},
                                         std::array<B,4>{B::right_shoulder,B::right_upper_arm,B::right_lower_arm,B::right_hand}}) {
                    if (p.skeleton.has(side[0])) { segment(torso, side[0]); segment(side[0], side[1]); }
                    else segment(torso, side[1]);
                    segment(side[1], side[2]); segment(side[2], side[3]);
                }
                segment(B::hips,B::left_upper_leg); segment(B::left_upper_leg,B::left_lower_leg);
                segment(B::left_lower_leg,B::left_foot); segment(B::hips,B::right_upper_leg);
                segment(B::right_upper_leg,B::right_lower_leg); segment(B::right_lower_leg,B::right_foot);
            }

            if (have_box) {
                plutonium::labels(ndl,{box.left,box.top},{box.right,box.bottom},c,
                    p.nick,p.health_valid?float(p.hp):-1.f,p.armor_valid?float(p.armor):-1.f,
                    dist,g_cfg,g_host_w,p.weapon_valid?nerest::player_weapon_name(p.weapon_id):nullptr,
                    float(p.max_armor),g_host_h);
                boxes++;
            }
        }
        char sb[96];
        snprintf(sb, 96, "nerest: %zu игроков (боксов %d) камера:%s",
                 players.size(), boxes, vp_src);
        if(g_cfg.debug_hud) ndl->AddText(ImVec2(12, 44), IM_COL32(120, 255, 120, 220), sb);
        return;
    }
}

static void draw_grenade_prediction(const std::vector<nerest::Player>& players,
                                    bool in_match, uint8_t local_owner,
                                    uint32_t guest_pid) {
    grenade_prediction::Input input{};
    input.guest_pid = guest_pid;
    const auto channel = grenade_prediction::snapshot();
    static uint64_t fallback_checked_ms = 0;
    static float fallback_matrix[16]{};
    static bool fallback_valid = false;
    g_grenade_held_id = 0;
    g_grenade_throw_profile_ready = false;
    const auto now = GetTickCount64();
    float matrix[16]{};
    const nerest::Player* local = nullptr;
    if (g_cfg.grenade_prediction && in_match && local_owner) {
        for (const auto& player : players) {
            if (!player.local || !player.alive || !player.hp ||
                player.owner != local_owner || player.guest_pid != guest_pid ||
                !player.weapon_valid || player.weapon_id < 91 || player.weapon_id > 95)
                continue;
            if (local) { local = nullptr; break; }
            local = &player;
        }
    }
    if (local) {
        g_grenade_held_id = local->weapon_id;
        g_grenade_throw_profile_ready = local->grenade_throw.valid;
    }
    if (local &&
        local->grenade_throw.valid && !g_menu_open &&
        render_window_focused() && local->sampled_ms &&
        now >= local->sampled_ms && now-local->sampled_ms <= 250 &&
        g_host_h > 0.f && g_host_w > 0.f) {
        camera_projection::CameraFrame camera{};
        const Vector3 feet{local->x,local->y,local->z};
        const auto accept_camera = [&]() {
            return camera_projection::inspect(matrix,camera,g_host_w/g_host_h) &&
                camera_projection::matches_local(camera,feet,
                    nerest::g_engine.camera_setback());
        };
        bool have_camera = false;
        const long start_sequence = _InterlockedCompareExchange(&g_vp_seq,0,0);
        const uint64_t live_ms = g_vp_live_ms;
        if (!(start_sequence & 1) && live_ms && now >= live_ms && now-live_ms <= 40) {
            std::copy(g_vp_live,g_vp_live+16,matrix);
            if (_InterlockedCompareExchange(&g_vp_seq,0,0) == start_sequence &&
                camera_projection::inspect(matrix,camera,g_host_w/g_host_h)) {
                // Shader VP can carry an inverted render-texture Y axis.
                if (camera.up.y < 0.f)
                    for (const int row_y : {1,5,9,13}) matrix[row_y] = -matrix[row_y];
                have_camera = accept_camera();
            }
        }
        if (!have_camera) {
            // The swap hook normally publishes this frame's camera. A bounded
            // physical read keeps the other render paths functional.
            if (!fallback_checked_ms || now < fallback_checked_ms ||
                now-fallback_checked_ms >= 40) {
                fallback_checked_ms = now;
                fallback_valid = nerest::g_engine.camera_matrix(fallback_matrix);
            }
            if (fallback_valid && now >= fallback_checked_ms &&
                now-fallback_checked_ms <= 40) {
                std::copy(fallback_matrix,fallback_matrix+16,matrix);
                have_camera = accept_camera();
            }
        }
        if (have_camera) {
            const bool near_throw = local->grenade_throw.near_valid &&
                (GetAsyncKeyState(VK_RBUTTON)&0x8000);
            input.near_throw = near_throw;
            input.weapon_context = local->weapon_part + 0x30;
            input.weapon_object = local->weapon_object;
            input.parameters_object = local->grenade_throw.parameters_object;
            const auto& throw_data = local->grenade_throw;
            const float* offset = near_throw ? throw_data.near_offset : throw_data.offset;
            const float up = near_throw ? throw_data.near_up_length : throw_data.up_length;
            const float force = near_throw ? throw_data.near_force : throw_data.force;
            Vector3 direction = camera.forward + camera.up*up;
            const float direction_length = len3(direction);
            if (std::isfinite(direction_length) && direction_length > .1f &&
                std::isfinite(force) && force >= 1.f && force <= 40.f) {
                direction = direction*(1.f/direction_length);
                input.origin = camera.eye + camera.right*offset[0] +
                    camera.up*offset[1] + camera.forward*offset[2];
                input.velocity = direction*force;
                // Reuse only consecutive, verified local snapshots for the
                // player's movement contribution to throw velocity.
                struct Motion {
                    uint32_t pid=0;
                    uint8_t owner=0;
                    uint16_t instance=0;
                    uint64_t sample_ms=0;
                    Vector3 position{}, velocity{};
                };
                static Motion motion;
                if (motion.pid != guest_pid || motion.owner != local_owner ||
                    motion.instance != local->inst) motion = {};
                if (motion.sample_ms && motion.sample_ms != local->sampled_ms &&
                    local->sampled_ms > motion.sample_ms &&
                    local->sampled_ms-motion.sample_ms <= 250) {
                    const float interval = float(local->sampled_ms-motion.sample_ms)*.001f;
                    const Vector3 measured = (feet-motion.position)*(1.f/interval);
                    motion.velocity = len3(measured) <= 15.f ? measured : Vector3{};
                }
                if (motion.sample_ms != local->sampled_ms) {
                    motion.sample_ms = local->sampled_ms;
                    motion.position = feet;
                    motion.pid = guest_pid;
                    motion.owner = local_owner;
                    motion.instance = local->inst;
                }
                if (local->sampled_ms >= motion.sample_ms &&
                    local->sampled_ms-motion.sample_ms <= 150) {
                    const float contribution = std::clamp(throw_data.movement_gain,0.f,5.f);
                    Vector3 extra = motion.velocity*contribution;
                    const float extra_length = len3(extra);
                    if (extra_length > throw_data.movement_limit && extra_length > .001f)
                        extra = extra*(throw_data.movement_limit/extra_length);
                    input.velocity = input.velocity + extra;
                }
                input.valid = camera_projection::finite(input.origin) &&
                    camera_projection::finite(input.velocity);
                input.weapon_id = local->weapon_id;
                input.duration = throw_data.detonation_time;
                input.impact_detonates = local->weapon_id == 94 || local->weapon_id == 95;
            }
        }
    }
    grenade_prediction::publish(input);
    if (!input.valid) return;
    const auto& snapshot = channel;
    if (!grenade_prediction::path_matches(snapshot,input,now)) return;
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const float glow = std::clamp(g_cfg.grenade_glow,0.f,2.f);
    const float r = std::clamp(g_cfg.grenade_color[0],0.f,1.f);
    const float g = std::clamp(g_cfg.grenade_color[1],0.f,1.f);
    const float b = std::clamp(g_cfg.grenade_color[2],0.f,1.f);
    const float alpha = std::clamp(g_cfg.grenade_color[3],0.f,1.f);
    const auto color = [&](float opacity) {
        return ImGui::ColorConvertFloat4ToU32(ImVec4(r,g,b,alpha*opacity));
    };
    const ImU32 line_color = color(.95f);
    const ImU32 glow_color = color(.18f*glow);
    camera_projection::ScreenPoint previous{};
    bool prev_visible = false;
    const uint32_t stride=(snapshot.path.count+95)/96;
    for (uint32_t i=0;i<snapshot.path.count;++i) {
        const auto& point=snapshot.path.points[i];
        if (i && i+1<snapshot.path.count && i%stride &&
            !point.bounce && !point.detonates) continue;
        const Vector3 world{point.position[0],point.position[1],point.position[2]};
        if (!camera_projection::finite(world) || len3(world-input.origin)>150.f) break;
        camera_projection::ScreenPoint projected{};
        const bool visible = camera_projection::project(matrix,world,g_host_w,g_host_h,projected) &&
            projected.x>=-g_host_w && projected.x<=2.f*g_host_w &&
            projected.y>=-g_host_h && projected.y<=2.f*g_host_h;
        if (visible && prev_visible) {
            const ImVec2 from{previous.x,previous.y},to{projected.x,projected.y};
            if (glow>0.f) draw->AddLine(from,to,glow_color,6.f*glow);
            draw->AddLine(from,to,line_color,1.8f);
        }
        if (visible && point.bounce) {
            const ImVec2 center{projected.x,projected.y};
            if (glow>0.f) draw->AddCircleFilled(center,8.f*glow,color(.12f),20);
            draw->AddCircle(center,4.f,color(.85f),20,1.5f);
        }
        if (visible && point.detonates) {
            const ImVec2 center{projected.x,projected.y};
            if (glow>0.f) draw->AddCircleFilled(center,12.f*glow,color(.13f),24);
            draw->AddCircle(center,6.f,color(1.f),24,2.f);
        }
        previous=projected;
        prev_visible=visible;
    }
}

void draw_overlay(GameData& gd) {
    nerest::start_engine(); // Оружие и камера работают и при выключенном ESP.
    // Bind skin settings to the same verified local actor snapshot used by
    // the model bridge. Reading the engine's plain game_pid_ here races its
    // discovery thread and can briefly target the wrong Android process.
    std::uint32_t skin_guest_pid = 0;
    bool skin_in_match = false;
    const auto skin_players = nerest::cached_players(nullptr, &skin_in_match);
    const auto skin_owner = nerest::g_engine.verified_local_owner();
    if (skin_in_match && skin_owner) {
        for (const auto& player : skin_players) {
            if (!player.local || !player.alive || !player.hp || !player.guest_pid ||
                player.owner != skin_owner) continue;
            if (skin_guest_pid) { skin_guest_pid = 0; break; }
            skin_guest_pid = player.guest_pid;
        }
    }
    draw_grenade_prediction(skin_players,skin_in_match,skin_owner,skin_guest_pid);
    nerest::g_engine.set_aim_bones((g_cfg.aim_enabled || g_cfg.silent_aim || g_cfg.chams || (g_cfg.esp_enabled &&
        (g_cfg.esp_box || g_cfg.esp_head_dot || g_cfg.esp_visibility_check))) &&
                                   !nerest::g_stop);
    // Консоль и загрузка конфига используют те же запросы, что и меню.
    g_cfg.esp_skeleton_line = nerest::g_engine.skeleton_requested();
    g_cfg.third_person = nerest::g_engine.third_person_requested();
    g_cfg.third_person_distance = nerest::g_engine.third_person_distance();
    // чамс-состояние — каждый кадр (вкладка меню может быть закрыта)
    // чамс-состояние — каждый кадр
    g_chams_on = (g_cfg.chams && !g_chams_broken) ? 1 : 0;
    g_chams_lo = g_cfg.chams_lo;
    g_chams_hi = g_cfg.chams_hi;
    
    // The ambient layer is painted before player data and hit feedback.
    world_lighting::draw_ambient_overlay({g_cfg.ambient_overlay_enabled,
        {g_cfg.ambient_overlay_color[0], g_cfg.ambient_overlay_color[1],
         g_cfg.ambient_overlay_color[2]}, g_cfg.ambient_overlay_intensity,
        g_cfg.ambient_overlay_pulse, g_cfg.ambient_overlay_pulse_speed},
        g_host_w, g_host_h);
    draw_esp(gd);
    draw_tracked_esp();
    draw_radar(gd);
    hit_feedback::draw(gd);
    draw_menu(gd);
    world_lighting::publish({g_cfg.night_mode,
        std::clamp(g_cfg.night_sky,0.f,1.f),
        std::clamp(g_cfg.night_equator,0.f,1.f),
        std::clamp(g_cfg.night_ground,0.f,1.f),
        std::clamp(g_cfg.night_sun,0.f,1.f),
        std::clamp(g_cfg.night_reflection,0.f,1.f),
        {std::clamp(g_cfg.night_tint[0],0.f,2.f),
         std::clamp(g_cfg.night_tint[1],0.f,2.f),
         std::clamp(g_cfg.night_tint[2],0.f,2.f)}});
    publish_bunnyhop(g_cfg.bunnyhop_enabled, !g_menu_open && render_window_focused(),
                    g_cfg.bunnyhop_gain, g_cfg.bunnyhop_limit);
    publish_anti_aim(false, true,
        {g_cfg.anti_aim_pitch_mode, g_cfg.anti_aim_pitch_a, g_cfg.anti_aim_pitch_b,
         static_cast<unsigned>(std::clamp(g_cfg.anti_aim_interval_ms, 50, 1000)),
         g_cfg.anti_aim_yaw_mode, g_cfg.anti_aim_yaw_a, g_cfg.anti_aim_yaw_b,
         g_cfg.anti_aim_spin_dps});
}

} // namespace so2
