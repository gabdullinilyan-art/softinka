// features.hpp — конфиг, ESP, aimbot, радар
#pragma once
#include "game/unity_types.hpp"
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>

namespace so2 {

struct Config {
    // горячие клавиши
    int menu_key = VK_INSERT;
    int aim_key  = VK_XBUTTON1;      // боковая кнопка мыши
    int aim_key2 = VK_SHIFT;

    // ESP
    bool esp_enabled   = true;
    bool esp_box       = true;
    bool esp_skeleton_line = false;  // настоящие суставы модели
    bool esp_distance  = true;
    bool esp_name      = true;
    bool esp_hpbar     = true;
    bool esp_snapline  = true;
    int esp_line_origin = 0; // 0=top, 1=center, 2=bottom
    float esp_line_thickness = 1.2f;
    bool esp_line_custom_color = false;
    float esp_line_color[4] = {1.f, 1.f, 1.f, 1.f};
    bool esp_ignore_team = true;
    bool esp_ignore_local = true;
    float esp_max_dist = 1000.f;
    bool esp_distance_limit = false;
    float esp_box_width = .34f;    // width as a fraction of box height
    float esp_thickness = 1.f;     // Plutonium: 1..10, mapped to thin box strokes
    int esp_box_style = 0;         // 0=полный бокс, 1=угловой
    bool esp_head_dot = false;
    bool esp_gradient = true;
    bool esp_armor = true;
    bool esp_weapon = true;
    bool esp_color_by_visibility = false;
    float esp_box_color[4] = {1.f, 1.f, 1.f, 1.f};
    float esp_outline_color[4] = {0.f, 0.f, 0.f, 1.f};
    float esp_skeleton_visible[4] = {0.f, 1.f, 0.f, 1.f};
    float esp_skeleton_hidden[4] = {1.f, 0.f, 0.f, 1.f};
    bool esp_visibility_check = false;
    int esp_visibility_mode = 0;  // 0=all, 1=visible, 2=invisible
    float esp_visible_color[4] = { 0.20f, 1.00f, 0.45f, 1.0f };
    float esp_invisible_color[4] = { 1.00f, 0.28f, 0.20f, 1.0f };

    // семантика полей (инспектор)
    int team_field = 0;   // какой ushort в ylw = команда
    int hp_field   = -1;  // -1 = ylw.f_float, 0..5 = ushort

    // Aimbot
    bool aim_enabled = false;
    bool silent_aim = false;
    bool auto_fire_enabled = false;
    bool auto_wall_enabled = false;
    int auto_fire_bone = 0;        // aim_target::Bone; nearest means any visible hitbox.
    int auto_fire_min_damage = 30; // predicted HP removed by one shot.
    bool remove_spread = false;
    bool recoil_control = false;
    bool skinchanger_enabled = false;
    // Gloves use their own first-person content pack; they are not WeaponId 71.
    std::int32_t glove_id = -1;
    // Indexed by gameplay WeaponId (not a cosmetic enum). -1 means no override;
    // the guest applies positive SkinIds only.
    std::array<std::int32_t, 256> skin_ids = [] {
        std::array<std::int32_t, 256> ids{};
        ids.fill(-1);
        return ids;
    }();
    bool third_person = false;     // камера за персонажем
    bool bunnyhop_enabled = false;
    float bunnyhop_gain = 35.f;    // Horizontal speed gain per witnessed jump, percent.
    float bunnyhop_limit = 18.f;   // Horizontal speed cap, world units / second.
    bool anti_aim_enabled = false;
    int anti_aim_pitch_mode = 2;   // 1=fixed, 2=two-point jitter.
    float anti_aim_pitch_a = -80.f, anti_aim_pitch_b = 80.f;
    int anti_aim_interval_ms = 100;
    int anti_aim_yaw_mode = 2; // 0=keep, 1=offset, 2=two-point jitter, 3=spin.
    float anti_aim_yaw_a = -120.f, anti_aim_yaw_b = 120.f;
    float anti_aim_spin_dps = 360.f;
    int third_person_distance = 3; // метры, 1..5
    bool sky_color_enabled = false;
    float sky_color[3] = { 0.35f, 0.60f, 1.0f };
    bool night_mode = true;
    float night_sky = .30f, night_equator = .32f, night_ground = .24f;
    float night_sun = .22f, night_reflection = .30f;
    float night_tint[3] = { .62f, .76f, 1.f };
    bool ambient_overlay_enabled = false;
    float ambient_overlay_color[3] = { .42f, .58f, 1.f };
    float ambient_overlay_intensity = .12f;
    bool ambient_overlay_pulse = false;
    float ambient_overlay_pulse_speed = 1.5f;
    bool grenade_prediction = true;
    float grenade_color[4] = { .20f, .86f, 1.f, 1.f };
    float grenade_glow = 1.f;
    bool chams_team_check = true;
    bool chams = false;            // модели сквозь стены (GLDispatch)
    int chams_lo = 4000;           // нижняя граница размера меша (тела игроков)
    int chams_hi = 4800;           // верхняя граница
    int chams_material = 4;        // 0=flat 1=satin 2=rim 3=metal 4=Plutonium wireframe
    float chams_wire_thickness = 100.f; // Original _WireThickness, 0..800
    bool chams_wire_discard = true;
    float chams_fill_color[4] = {0.f, 0.f, 0.f, 0.f};
    float chams_color[3] = { 1.f, 0.15f, 0.15f };
    float chams_strength = 0.85f;
    bool chams_visible = true, chams_hidden = true;
    float chams_visible_color[3] = {0.2f, 1.f, 0.55f};
    float aim_fov_px = 120.f;      // радиус в пикселях окна, как нарисованный круг
    float silent_fov_px = 1200.f;  // покрывает весь экран 1920x1080; настраивается в меню
    float aim_smooth = 6.f;        // 1 = мгновенно
    float aim_height = 0.92f;      // точка прицеливания по высоте
    bool  aim_visible_only = false;
    int   aim_bone = 0;            // aim_target::Bone
    int   silent_bone = 0;         // head by default; separate from mouse aim
    bool  aim_draw_fov = true;
    bool  aim_team_check = true;
    float aim_max_dist = 200.f;
    float aim_mouse_gain = 1.f;    // коэффициент под чувствительность эмулятора

    // Hit feedback (v68): маркеры урона, хит-лог, трейсеры, звук попадания
    bool hits_markers = true;       // 3D-марка с числом урона в точке попадания
    bool hits_logs = true;          // лог попаданий слева вверху
    bool hits_particles = true;
    bool hits_death_effect = true;
    bool hits_death_ring = true;
    float hits_log_size = 13.f;
    float hits_log_duration = 4.f;
    float hits_log_mix = 0.f;
    float hits_log_color_a[4] = { .78f, .58f, 1.f, 1.f };
    float hits_log_color_b[4] = { 1.f, 1.f, 1.f, 1.f };
    bool hits_sound = true;         // звук при попадании (kill — другой)
    float hits_sound_vol = 0.5f;    // 0..1
    int hits_sound_hit_style = 1;   // Hitmarker 2 from the supplied sound pack
    int hits_sound_kill_style = 4;  // Foto: short kill cue from the supplied sound pack
    bool tracers_enabled = true;    // линии полёта пуль
    bool tracer_mine_only = true;   // только мои выстрелы (иначе все видимые)
    float tracer_color[4] = { 0.55f, 0.85f, 1.0f, 1.0f };
    int tracer_mode = 1;           // 0=screen line, 1=projected world segments
    float tracer_lifetime = .34f;
    float tracer_thickness = 2.f;
    bool tracer_spark = true;
    bool tracer_fade = true;

    // Дождь (GL-шейдер поверх кадра, фолбэк — ImGui-капли)

    // Радар
    bool radar_enabled = true;
    float radar_pos[2] = { 40.f, 40.f };
    float radar_size = 180.f;
    float radar_range = 80.f;      // метры
    int radar_style = 0;           // круг, квадрат, стрелки

    // Разное
    bool watermark = true;
    bool debug_hud = false;
    float menu_accent[3] = {141.f/255.f, 188.f/255.f, 0.f};
    uint64_t hp_addr = 0;   // адрес float HP из Cheat Engine (гостевая память)
    float col_ally[4]  = { 0.20f, 0.85f, 1.00f, 1.0f };
    float col_enemy[4] = { 1.00f, 0.30f, 0.30f, 1.0f };
    float col_local[4] = { 0.40f, 1.00f, 0.40f, 1.0f };
    // identity: ник локального игрока (движок найдёт его owner по ентити-листу)
    char local_nick[24] = "ZealousWeapon90";

    void save();
    void load();
};

extern Config g_cfg;

// состояние оверлея
extern bool g_menu_open;

struct PlayerEnt; // game_data.hpp

// отрисовка (вызывается из render-потока с готовым ImGui frame)
void draw_overlay(class GameData& gd);
void draw_esp(class GameData& gd);
void draw_radar(class GameData& gd);
void draw_menu(class GameData& gd);
void aimbot_tick(class GameData& gd);
void stop_auto_fire();
bool start_auto_fire_watchdog();
bool shutdown_auto_fire_watchdog();
void release_auto_fire_on_process_exit();

// масштаб guest->host (заполняется рендером)
extern float g_scale_x, g_scale_y, g_host_w, g_host_h;

} // namespace so2
