// game_data.hpp — снапшот игрового состояния (сущности, камера, матрицы)
#pragma once
#include "game/unity_types.hpp"
#include "game/offsets.hpp"
#include <string>
#include <vector>
#include <unordered_map>

namespace so2 {

struct PlayerEnt {
    uintptr_t view = 0;      // dwc*
    uintptr_t actor = 0;     // ake* (если нашли)
    Vector3   pos{ 0,0,0 };       // позиция корня (Transform dwc.f_transform)
    Vector3   head{ 0,0,0 };      // pos + (0, height*0.93, 0)
    float     height = 1.8f, radius = 0.35f;
    int       owner = -1, instance = -1;
    uint16_t  u16[6] = {};
    uint8_t   sbool = 0;
    float     sfloat = 0.f;
    std::string name;
    // экранные координаты (guest-пиксели) — заполняются в render-потоке
    Vector2   scr_head{ 0,0 }, scr_feet{ 0,0 };
    bool      on_screen = false;
    bool      is_local = false;
    float     dist = 0.f;
};

struct GameSnap {
    bool       valid = false;
    uintptr_t  camera = 0;
    Matrix4x4  view, proj;
    float      guest_w = 0, guest_h = 0;   // Screen.width/height гостя
    Vector3    cam_pos{ 0,0,0 };
    std::vector<PlayerEnt> players;
    int        local_index = -1;
};

class GameData {
public:
    // резолв классов/методов (после загрузки игры). true когда всё готово.
    bool init();
    // обновление: лёгкий тик каждый кадр (матрицы/позиции), полный ре-скан раз в N мс
    void tick();
    const GameSnap& snap() const { return s_; }

    bool ready() const { return ready_; }
    bool native_mode() const { return native_; } // x86_64 гость, вызовы доступны

    // к каким полям привязаны семантики (настраивается в инспекторе меню)
    int team_field_index = 0;    // индекс ushort в ylw (0..5)
    int hp_is_float = 1;         // 1 = ylw.f_float, 0 = ylw.u16[?]

    uintptr_t rva_transform_pos = unity::Transform_get_position_Inj;
    uintptr_t rva_capsule_height = unity::CapsuleCollider_get_height;
    uintptr_t rva_capsule_radius = unity::CapsuleCollider_get_radius;
    uintptr_t rva_capsule_center = unity::CapsuleCollider_get_center_Inj;

private:
    GameSnap s_;
    bool  ready_ = false;
    bool  native_ = false;
    uint64_t last_full_scan_ms = 0;
    std::unordered_map<uintptr_t, std::string> name_cache_;

    // il2cpp резолвы
    uintptr_t cls_view_ = 0;      // Il2CppClass* dwc
    uintptr_t cls_actor_ = 0;     // Il2CppClass* ake
    const void* m_find_all_ = nullptr; // Resources::FindObjectsOfTypeAll MethodInfo
    uintptr_t type_view_ = 0;     // System.Type для dwc
    uintptr_t type_actor_ = 0;
    uintptr_t cls_gamemgr_ = 0;   // Il2CppClass* npo (ITickable game manager)
    uintptr_t cls_tickitem_ = 0;  // Il2CppClass* VContainer TickableLoopItem
    uintptr_t fld_loop_runners_ = 0; // FieldInfo* PlayerLoopHelper::Runners

    // прочие сущности листа (гранаты/бомбы/оружие) для инспектора
    struct OtherEnt { uintptr_t ptr; std::string klass; };
    std::vector<OtherEnt> others_;
    std::unordered_map<uintptr_t, std::string> klass_name_cache_;

    uintptr_t array_find(uintptr_t il2cpp_type_obj);
    bool walk_entities_vcontainer();  // статик-поля PlayerLoopHelper -> мир -> лист krm
    void full_scan();
    void light_refresh();
    bool fetch_camera();

public:
    const std::vector<OtherEnt>& others() const { return others_; }
};

extern GameData g_game;

} // namespace so2
