#include "game/game_data.hpp"
#include "core/il2cpp_api.hpp"
#include "core/common.hpp"

namespace so2 {

GameData g_game;

// ake::/dwc::/ylw::/unity:: — суб-namespace so2 из offsets.hpp

bool GameData::init() {
    if (!g_il2cpp.ready()) return false;
    native_ = g_il2cpp.is_x64_native();
    if (!native_) {
        // ARM-трансляция: вызовы недоступны, чит может только сканировать данные.
        LOG("[game] ARM-режим: full-функционал требует x86_64 инстанс BlueStacks.");
        ready_ = false;
        return false;
    }

    Il2CppDomain* dom = g_il2cpp.domain_get();
    if (!dom) { LOG("[game] domain_get == null"); return false; }
    g_il2cpp.thread_attach(dom);

    Il2CppImage* img_player = g_il2cpp.find_image(IMG_PLAYER);
    Il2CppImage* img_core   = g_il2cpp.find_image(IMG_CORE);
    if (!img_player) { LOG("[game] образ %s ещё не загружен", IMG_PLAYER); return false; }

    cls_view_  = (uintptr_t)g_il2cpp.class_from_name(img_player, NS_NONE, CLS_VIEW);
    cls_actor_ = (uintptr_t)g_il2cpp.class_from_name(img_player, NS_NONE, CLS_ACTOR);
    if (!cls_view_ || !cls_actor_) {
        LOG("[game] классы %s/%s не найдены (версия игры != 1.0.0?)", CLS_VIEW, CLS_ACTOR);
        return false;
    }
    LOG("[game] dwc=%llx ake=%llx", (unsigned long long)cls_view_, (unsigned long long)cls_actor_);

    if (img_core) {
        uintptr_t cls_res = (uintptr_t)g_il2cpp.class_from_name(img_core, NS_UNITY, CLS_RESOURCES);
        if (cls_res) {
            m_find_all_ = g_il2cpp.class_get_method_from_name((Il2CppClass*)cls_res,
                                                              "FindObjectsOfTypeAll", 1);
            LOG("[game] FindObjectsOfTypeAll MethodInfo=%p", m_find_all_);
        }
    }
    if (!m_find_all_) { LOG("[game] FindObjectsOfTypeAll не резолвится"); return false; }

    const Il2CppType* tv = g_il2cpp.class_get_type((Il2CppClass*)cls_view_);
    const Il2CppType* ta = g_il2cpp.class_get_type((Il2CppClass*)cls_actor_);
    type_view_  = (uintptr_t)g_il2cpp.type_get_object(tv);
    type_actor_ = (uintptr_t)g_il2cpp.type_get_object(ta);
    if (!type_view_ || !type_actor_) { LOG("[game] System.Type не получен"); return false; }

    // walk-цепочка: VContainer PlayerLoopHelper + npo (game manager)
    if (Il2CppImage* img_vc = g_il2cpp.find_image(IMG_VCONTAINER)) {
        uintptr_t cls_loop = (uintptr_t)g_il2cpp.class_from_name(img_vc, NS_VCONTAINER, CLS_LOOPHELPER);
        cls_tickitem_ = (uintptr_t)g_il2cpp.class_from_name(img_vc, NS_VCONTAINER, CLS_TICKITEM);
        if (cls_loop)
            fld_loop_runners_ = (uintptr_t)g_il2cpp.class_get_field((Il2CppClass*)cls_loop, "Runners");
        LOG("[game] PlayerLoopHelper=%llx TickableLoopItem=%llx RunnersField=%p",
            (unsigned long long)cls_loop, (unsigned long long)cls_tickitem_, (void*)fld_loop_runners_);
    }
    if (Il2CppImage* img_game = g_il2cpp.find_image(IMG_GAME)) {
        cls_gamemgr_ = (uintptr_t)g_il2cpp.class_from_name(img_game, NS_NONE, CLS_GAMEMGR);
        LOG("[game] game manager '%s' = %llx", CLS_GAMEMGR, (unsigned long long)cls_gamemgr_);
    }

    ready_ = true;
    LOG("[game] init OK");
    return true;
}

uintptr_t GameData::array_find(uintptr_t type_obj) {
    void* params[1] = { (void*)type_obj };
    void* exc = nullptr;
    void* arr = g_il2cpp.runtime_invoke((const MethodInfo*)m_find_all_, nullptr, params,
                                        (Il2CppException**)&exc);
    if (exc) { LOG("[game] FindObjectsOfTypeAll кинул исключение %p", exc); return 0; }
    return (uintptr_t)arr;
}

bool GameData::fetch_camera() {
    s_.camera = (uintptr_t)guest_static0(unity::Camera_get_main);
    if (!ptr_readable((void*)s_.camera, 0x20)) { s_.valid = false; return false; }
    guest_static2(unity::Camera_get_worldToCameraMatrix_Inj, (void*)s_.camera, &s_.view);
    guest_static2(unity::Camera_get_projectionMatrix_Inj, (void*)s_.camera, &s_.proj);
    s_.guest_w = (float)guest_static0_i32(unity::Screen_get_width);
    s_.guest_h = (float)guest_static0_i32(unity::Screen_get_height);
    // позиция камеры: inverse(view) translation: p = -R^T * t
    const Matrix4x4& v = s_.view;
    Vector3 t{ v.get(0,3), v.get(1,3), v.get(2,3) };
    s_.cam_pos = {
        -(v.get(0,0) * t.x + v.get(1,0) * t.y + v.get(2,0) * t.z),
        -(v.get(0,1) * t.x + v.get(1,1) * t.y + v.get(2,1) * t.z),
        -(v.get(0,2) * t.x + v.get(1,2) * t.y + v.get(2,2) * t.z),
    };
    return s_.guest_w > 0 && s_.guest_h > 0;
}

void GameData::tick() {
    if (!ready_) return;
    uint64_t now = GetTickCount64();
    bool have_cam = fetch_camera();
    if (now - last_full_scan_ms > 250 || s_.players.empty()) {
        last_full_scan_ms = now;
        full_scan();
    } else {
        light_refresh();
    }
    s_.valid = have_cam && !s_.players.empty();
}

// static PlayerLoopHelper.Runners -> ... -> gzx+0x18 yjk<krm> -> krm[] сущности
bool GameData::walk_entities_vcontainer() {
    if (!fld_loop_runners_ || !cls_gamemgr_ || !cls_tickitem_) return false;

    uintptr_t runners_arr = 0;
    g_il2cpp.field_static_get_value((FieldInfo*)fld_loop_runners_, &runners_arr);
    if (!ptr_readable((void*)runners_arr, sizeof(Il2CppArray))) return false;

    others_.clear();
    std::vector<PlayerEnt> next;
    bool saw_mgr = false;

    Il2CppArray* ra = (Il2CppArray*)runners_arr;
    uint64_t rn = ra->max_length > 16 ? 16 : ra->max_length;
    for (uint64_t i = 0; i < rn; i++) {
        uintptr_t runner = (uintptr_t)ra->vector[i];
        if (!ptr_readable((void*)runner, 0x18)) continue;
        // PlayerLoopRunner+0x10 = FreeList<IPlayerLoopItem>, values@0x10
        uintptr_t freelist = read_or<uintptr_t>(runner + walk::PlayerLoopRunner_f_freelist, 0);
        if (!freelist || !ptr_readable((void*)freelist, 0x28)) continue;
        uintptr_t items = read_or<uintptr_t>(freelist + walk::FreeList_f_values, 0);
        if (!ptr_readable((void*)items, sizeof(Il2CppArray))) continue;
        Il2CppArray* ia = (Il2CppArray*)items;
        uint64_t in = ia->max_length > 256 ? 256 : ia->max_length;
        for (uint64_t k = 0; k < in; k++) {
            uintptr_t item = (uintptr_t)ia->vector[k];
            if (!ptr_readable((void*)item, 0x18)) continue;
            if (*(uintptr_t*)item != cls_tickitem_) continue;   // klass == TickableLoopItem
            // TickableLoopItem+0x10 = entries (IReadOnlyList<ITickable>)
            uintptr_t entries = read_or<uintptr_t>(item + walk::TickableLoopItem_f_entries, 0);
            if (!ptr_readable((void*)entries, 0x18)) continue;
            // entries может быть как mono-массивом, так и yjk-обёрткой:
            // у массива по +0x10 лежит bounds/null, у yjk по +0x10 — массив
            uintptr_t arr = 0;
            uint64_t len = read_or<uint64_t>(entries + 0x18, (uint64_t)-1);
            if (len != (uint64_t)-1 && len < 4096) arr = entries;          // это сам массив
            else {
                arr = read_or<uintptr_t>(entries + walk::ComparerList_f_array, 0); // yjk
                if (!ptr_readable((void*)arr, sizeof(Il2CppArray))) continue;
            }
            Il2CppArray* ea = (Il2CppArray*)arr;
            uint64_t en = ea->max_length > 4096 ? 4096 : ea->max_length;
            for (uint64_t h = 0; h < en; h++) {
                uintptr_t tickable = (uintptr_t)ea->vector[h];
                if (!ptr_readable((void*)tickable, 0x18)) continue;
                if (*(uintptr_t*)tickable != cls_gamemgr_) continue;       // klass == npo

                uintptr_t world    = read_or<uintptr_t>(tickable + walk::GameMgr_f_world, 0);
                if (!world || !ptr_readable((void*)world, 0x48)) continue;
                uintptr_t registry = read_or<uintptr_t>(world + walk::World_f_registry, 0);
                if (!registry || !ptr_readable((void*)registry, 0x38)) continue;
                uintptr_t store    = read_or<uintptr_t>(registry + walk::Registry_f_entities, 0);
                if (!store || !ptr_readable((void*)store, 0x20)) continue;
                uintptr_t list     = read_or<uintptr_t>(store + walk::Entities_f_list, 0);
                if (!list || !ptr_readable((void*)list, 0x18)) continue;
                uintptr_t ents     = read_or<uintptr_t>(list + walk::ComparerList_f_array, 0);
                if (!ptr_readable((void*)ents, sizeof(Il2CppArray))) continue;

                saw_mgr = true;
                Il2CppArray* ka = (Il2CppArray*)ents;
                uint64_t kn = ka->max_length > 2048 ? 2048 : ka->max_length;
                for (uint64_t j = 0; j < kn; j++) {
                    uintptr_t ent = (uintptr_t)ka->vector[j];
                    if (!ptr_readable((void*)ent, 0x18)) continue;
                    uintptr_t klass = *(uintptr_t*)ent;
                    if (klass == cls_actor_) {
                        PlayerEnt e;
                        e.actor = ent;
                        // позиция: ake.xdzx() — Vector3 by value (xmm0/xmm1)
                        uint64_t v3[2] = {};
                        guest_instance_v3(ake::m_get_pos, (void*)ent, v3);
                        Vector3 pos; memcpy(&pos, v3, 12);
                        e.pos = pos;
                        // статистика ylw@0x70
                        uintptr_t stats = read_or<uintptr_t>(ent + ake::f_stats, 0);
                        if (stats && ptr_readable((void*)stats, 0x28)) {
                            for (int q = 0; q < 6; q++)
                                e.u16[q] = *(uint16_t*)(stats + ylw::f_u16_0 + q * 2);
                            e.sbool  = *(uint8_t*)(stats + ylw::f_bool);
                            e.sfloat = *(float*)(stats + ylw::f_float);
                        }
                        e.height = 1.8f; // дефолт;capsule недоступен без dwc
                        next.push_back(std::move(e));
                    } else if (others_.size() < 96) {
                        // прочие сущности: гранаты, бомбы, рэгдоллы...
                        auto it = klass_name_cache_.find(klass);
                        if (it == klass_name_cache_.end()) {
                            const char* n = g_il2cpp.class_get_name((Il2CppClass*)klass);
                            std::string nm = (n && ptr_readable(n, 2)) ? std::string(n, strnlen(n, 64)) : "?";
                            if (klass_name_cache_.size() > 8192) klass_name_cache_.clear();
                            it = klass_name_cache_.emplace(klass, nm).first;
                        }
                        others_.push_back({ ent, it->second });
                    }
                }
            }
        }
    }

    if (saw_mgr) {
        s_.players = std::move(next);
        s_.local_index = -1;
        return true;
    }
    return false;
}

void GameData::full_scan() {
    // основной путь: статик-поля VContainer -> мир -> лист сущностей (без аллокаций)
    if (walk_entities_vcontainer()) {
        // локальный = ближайший к камере
        float best = 1e9;
        for (size_t i = 0; i < s_.players.size(); i++) {
            if (s_.players[i].dist < best && s_.players[i].dist < 4.f) {
                best = s_.players[i].dist;
                s_.local_index = (int)i;
            }
        }
        if (s_.local_index >= 0) s_.players[s_.local_index].is_local = true;
        return;
    }

    std::vector<PlayerEnt> next;

    // ---- вью-обёртки (dwc) ----
    uintptr_t arr = array_find(type_view_);
    if (ptr_readable((void*)arr, sizeof(Il2CppArray))) {
        Il2CppArray* a = (Il2CppArray*)arr;
        uint64_t n = a->max_length;
        if (n > 64) n = 64;
        for (uint64_t i = 0; i < n; i++) {
            uintptr_t view = (uintptr_t)a->vector[i];
            if (!ptr_readable((void*)view, dwc::f_trigger + 8)) continue;
            PlayerEnt e;
            e.view = view;
            uintptr_t netref = read_or<uintptr_t>(view + dwc::f_netref, 0);
            if (netref && ptr_readable((void*)(netref + 0x30), 8)) {
                e.owner    = *(int32_t*)(netref + NetObjectRef_f_owner);
                e.instance = *(int32_t*)(netref + NetObjectRef_f_instance);
            }
            // имя объекта кэшируем по указателю
            auto it = name_cache_.find(view);
            if (it != name_cache_.end()) e.name = it->second;
            else {
                uintptr_t go = read_or<uintptr_t>(view + dwc::f_gameObject, 0);
                if (go && ptr_readable((void*)go, 0x18)) {
                    uintptr_t s = (uintptr_t)g_il2cpp.object_get_name((void*)go);
                    std::string nm = il2cpp_string_to_utf8(s);
                    if (name_cache_.size() > 4096) name_cache_.clear();
                    name_cache_[view] = nm;
                    e.name = nm;
                } else name_cache_[view] = "";
            }
            next.push_back(std::move(e));
        }
    }

    // ---- акторы (ake) со статистикой ----
    uintptr_t arr2 = array_find(type_actor_);
    struct ActorInfo { uint32_t ida, idb; uintptr_t stats; };
    std::vector<ActorInfo> actors;
    if (ptr_readable((void*)arr2, sizeof(Il2CppArray))) {
        Il2CppArray* a = (Il2CppArray*)arr2;
        uint64_t n = a->max_length;
        if (n > 64) n = 64;
        for (uint64_t i = 0; i < n; i++) {
            uintptr_t ak = (uintptr_t)a->vector[i];
            if (!ptr_readable((void*)ak, ake::f_flags + 8)) continue;
            ActorInfo ai{};
            ai.ida = *(uint32_t*)(ak + ake::f_netid);
            ai.idb = *(uint32_t*)(ak + ake::f_netid + 4);
            ai.stats = read_or<uintptr_t>(ak + ake::f_stats, 0);
            actors.push_back(ai);
        }
    }
    // корреляция: dwc.netref (owner, instance) <-> ake.netid
    for (auto& p : next) {
        for (auto& ai : actors) {
            if ((uint32_t)p.owner == ai.ida && (uint32_t)p.instance == ai.idb) {
                // ake и netref кодируют id парой; берём статистику
                if (ai.stats && ptr_readable((void*)ai.stats, 0x28)) {
                    for (int k = 0; k < 6; k++)
                        p.u16[k] = *(uint16_t*)((uintptr_t)ai.stats + ylw::f_u16_0 + k * 2);
                    p.sbool  = *(uint8_t*)((uintptr_t)ai.stats + ylw::f_bool);
                    p.sfloat = *(float*)((uintptr_t)ai.stats + ylw::f_float);
                }
                break;
            }
        }
    }

    s_.players = std::move(next);
    s_.local_index = -1;
}

void GameData::light_refresh() {
    float gw = s_.guest_w, gh = s_.guest_h;
    for (auto& p : s_.players) {
        Vector3 pos{};
        if (p.view) {
            // путь FindObjectsOfTypeAll: позиция из Transform вью-обёртки dwc
            uintptr_t tr = read_or<uintptr_t>(p.view + dwc::f_transform, 0);
            if (!tr || !ptr_readable((void*)tr, 8)) continue;
            guest_static2(unity::Transform_get_position_Inj, (void*)tr, &pos);
        } else if (p.actor) {
            // путь vcontainer-walk: позиция из сетевого актора ake.xdzx()
            uint64_t v3[2] = {};
            guest_instance_v3(ake::m_get_pos, (void*)p.actor, v3);
            memcpy(&pos, v3, 12);
        } else continue;
        p.pos = pos;
        uintptr_t cap = p.view ? read_or<uintptr_t>(p.view + dwc::f_capsule, 0) : 0;
        if (cap && ptr_readable((void*)cap, 8)) {
            float h = guest_instance1_f(unity::CapsuleCollider_get_height, (void*)cap);
            float r = guest_instance1_f(unity::CapsuleCollider_get_radius, (void*)cap);
            if (h > 0.5f && h < 4.f) p.height = h;
            if (r > 0.05f && r < 2.f) p.radius = r;
        }
        p.head = { pos.x, pos.y + p.height * 0.92f, pos.z };
        p.dist = len3(p.pos - s_.cam_pos);
        p.on_screen = world_to_screen(p.head, s_.view, s_.proj, gw, gh, p.scr_head);
        bool feet_ok = world_to_screen(p.pos, s_.view, s_.proj, gw, gh, p.scr_feet);
        p.on_screen = p.on_screen && feet_ok;
    }
    // локальный игрок = ближайший к камере
    float best = 1e9;
    for (size_t i = 0; i < s_.players.size(); i++) {
        s_.players[i].is_local = false;
        if (s_.players[i].dist < best && s_.players[i].dist < 3.f) {
            best = s_.players[i].dist;
            s_.local_index = (int)i;
        }
    }
    if (s_.local_index >= 0) s_.players[s_.local_index].is_local = true;
}

} // namespace so2
