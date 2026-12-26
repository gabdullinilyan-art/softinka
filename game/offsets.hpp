// ============================================================================
// offsets.hpp — сгенерировано из Il2CppDumper-дампа Standoff 2 v1.0.0
// (github.com/Ponda12/so2-dump, "dump 1.0.0")
// Классы игроков лежат в образе: Axlebolt.Standoff.Gameplay.Player.dll
// Все RVA — смещения от базы libil2cpp.so (dump Image 0 = global-metadata).
// ============================================================================
#pragma once
#include <cstdint>

namespace so2 {

// ---- UnityEngine.CoreModule: статические _Injected-методи (только указатели,
//      безопасно звать через SysV-шим из Win64 кода) ----
namespace unity {
constexpr uintptr_t Camera_get_main                      = 0x6D28F70;
constexpr uintptr_t Camera_get_worldToCameraMatrix_Inj   = 0x6D11938;
constexpr uintptr_t Camera_get_projectionMatrix_Inj      = 0x6D1E880;
constexpr uintptr_t Camera_WorldToScreenPoint_Inj        = 0x6D122F0;
constexpr uintptr_t Camera_get_pixelWidth_Inj            = 0x6D18AD8;
constexpr uintptr_t Camera_get_pixelHeight_Inj           = 0x6D1AAF4;
constexpr uintptr_t Camera_get_fieldOfView_Inj           = 0x6D26484;
constexpr uintptr_t Transform_get_position_Inj           = 0x67EF4E8;
constexpr uintptr_t Transform_get_localToWorldMatrix_Inj = 0x67F7934;
constexpr uintptr_t Transform_get_root                   = 0x6809A48;
constexpr uintptr_t Transform_GetChild                   = 0x67F4FE4;
constexpr uintptr_t Transform_get_childCount             = 0x68005CC;
constexpr uintptr_t Component_get_transform              = 0x67E3358;
constexpr uintptr_t Component_get_gameObject             = 0x67D4FBC;
constexpr uintptr_t GameObject_get_transform             = 0x67E85A4;
constexpr uintptr_t GameObject_get_activeInHierarchy     = 0x67D9994;
constexpr uintptr_t GameObject_get_activeSelf            = 0x67E8858;
constexpr uintptr_t Object_get_name                      = 0x6805E28;
constexpr uintptr_t Object_GetInstanceID                 = 0x6801A2C;
constexpr uintptr_t Screen_get_width                     = 0x760E048;
constexpr uintptr_t Screen_get_height                    = 0x7605164;
constexpr uintptr_t CapsuleCollider_get_center_Inj       = 0x904F450;
constexpr uintptr_t CapsuleCollider_get_height           = 0x9057C74;
constexpr uintptr_t CapsuleCollider_get_radius           = 0x904F304;
constexpr uintptr_t Resources_FindObjectsOfTypeAll       = 0x67E27C4;
constexpr uintptr_t Time_get_deltaTime                   = 0x67F2214;
}

// ---- game: сетевой актор 'ake' (обфусцированное имя, ns "") ----
namespace ake {
constexpr uintptr_t m_get_pos   = 0x9489018; // Vector3 xdzx()
constexpr uintptr_t m_get_rot   = 0x948B514; // Quaternion ioiu()
constexpr uintptr_t m_is_alive  = 0x94A7420; // bool vudc()
constexpr uintptr_t m_apply_hit = 0x948E7F4; // void ghiz(in HitRequest)
// поля экземпляра ake
constexpr size_t f_netid     = 0x10;  // NetObjectId lpmx {u32 owner, u32 instance} (наследовано из mfc)
constexpr size_t f_world     = 0x18;  // ccg kvvq (мир)
constexpr size_t f_cfg       = 0x58;  // ihe oycf
constexpr size_t f_points    = 0x60;  // float3[] oeky (точки хитбоксов/костей)
constexpr size_t f_stats     = 0x70;  // ylw mrck (ushort-статистика)
constexpr size_t f_viewstate = 0x78;  // yyl lxld
constexpr size_t f_state2    = 0x80;  // aad ldtw
constexpr size_t f_weapon    = 0x88;  // qdp kkcp
constexpr size_t f_flags     = 0x90;  // byte jqli
}

// ---- game: вью-обёртка 'dwc' — по одной на персонажа, держит Unity-объекты ----
namespace dwc {
constexpr size_t f_gameObject = 0x10;
constexpr size_t f_config     = 0x18;  // ihe
constexpr size_t f_netref     = 0x20;  // NetObjectRef* (MonoBehaviour)
constexpr size_t f_transform  = 0x28;  // Transform* (корень движения)
constexpr size_t f_transform2 = 0x30;  // Transform* (вью)
constexpr size_t f_bindings   = 0x38;  // PlayerBindings*
constexpr size_t f_charCtrl   = 0x40;  // CharacterController*
constexpr size_t f_capsule    = 0x48;  // CapsuleCollider*
constexpr size_t f_trigger    = 0x50;  // Trigger*
}

// NetObjectRef (MonoBehaviour)
constexpr size_t NetObjectRef_f_id       = 0x20; // NetObjectId fjac
constexpr size_t NetObjectRef_f_owner    = 0x28; // int Owner
constexpr size_t NetObjectRef_f_instance = 0x2C; // int InstanceId

// ---- game: статистика 'ylw' (ake->mrck) ----
namespace ylw {
constexpr size_t f_u16_0 = 0x10; constexpr size_t f_u16_1 = 0x12;
constexpr size_t f_u16_2 = 0x14; constexpr size_t f_u16_3 = 0x16;
constexpr size_t f_u16_4 = 0x18; constexpr size_t f_u16_5 = 0x1A;
constexpr size_t f_bool  = 0x1C; constexpr size_t f_float = 0x20;
}

// ---- game: синк-стейт 'ksb' ----
namespace ksb {
constexpr size_t f_float = 0x10;
constexpr size_t f_u16_0 = 0x14; constexpr size_t f_u16_1 = 0x16;
constexpr size_t f_u16_2 = 0x18; constexpr size_t f_u16_3 = 0x1A;
constexpr size_t f_bool  = 0x1C;
}

// ---- обход сущностей через VContainer PlayerLoop (аналог eonware-пути) ----
// PlayerLoopHelper.Runners (static) -> PlayerLoopRunner[] :
//   PlayerLoopRunner+0x10 FreeList<IPlayerLoopItem> {values@0x10, gate@0x18, last@0x20}
//   -> TickableLoopItem+0x10 entries (массив/лист ITickable)
//   -> ITickable класс 'npo' (Game.dll) = игровой менеджер
//   -> npo+0x10 клиентский мир (njh : hzb, ccg)
//   -> njh+0x40 gat (реестр сетевых объектов)
//   -> gat+0x30 gzx (хранилище сущностей)
//   -> gzx+0x18 yjk<krm> (IReadOnlyList с компарером)
//   -> yjk+0x10 krm[] qpsy — ВСЕ сущности: игроки(ake), гранаты, бомбы, оружие
namespace walk {
constexpr size_t PlayerLoopRunner_f_freelist = 0x10;  // FreeList<IPlayerLoopItem>
constexpr size_t FreeList_f_values           = 0x10;  // a[] values
constexpr size_t TickableLoopItem_f_entries  = 0x10;  // IReadOnlyList<ITickable>
constexpr size_t GameMgr_f_world             = 0x10;  // npo -> hzb (njh)
constexpr size_t World_f_registry            = 0x40;  // njh -> gat
constexpr size_t Registry_f_entities         = 0x30;  // gat -> gzx
constexpr size_t Entities_f_list             = 0x18;  // gzx -> yjk<krm>
constexpr size_t ComparerList_f_array        = 0x10;  // yjk -> krm[] qpsy
}
constexpr const char* IMG_VCONTAINER = "VContainer.dll";
constexpr const char* NS_VCONTAINER  = "VContainer.Unity";
constexpr const char* CLS_LOOPHELPER = "PlayerLoopHelper";
constexpr const char* CLS_TICKITEM   = "TickableLoopItem";
constexpr const char* CLS_GAMEMGR    = "npo";   // ITickable, держит мир на 0x10

// ключи поиска классов
constexpr const char* IMG_PLAYER    = "Axlebolt.Standoff.Gameplay.Player.dll";
constexpr const char* IMG_GAME      = "Axlebolt.Standoff.Game.dll";
constexpr const char* IMG_CORE      = "UnityEngine.CoreModule";
constexpr const char* NS_NONE       = "";
constexpr const char* NS_UNITY      = "UnityEngine";
constexpr const char* CLS_ACTOR     = "ake";
constexpr const char* CLS_VIEW      = "dwc";
constexpr const char* CLS_STATS     = "ylw";
constexpr const char* CLS_STATE     = "ksb";
constexpr const char* CLS_CAMERA    = "Camera";
constexpr const char* CLS_RESOURCES = "Resources";

} // namespace so2
