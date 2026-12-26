#pragma once
// nerest_engine.hpp — точная копия движка Nerest: BstkVMM → CR3 → ядро →
// task walk → процесс игры → libunity → typeinfo → игроки → ESP-данные
#include "core/memory/bstk_vmm.hpp"
#include "features/norec/recoil_patch.hpp"
#include "game/player_equipment.hpp"
#include "features/norec/recoil_data.hpp"
#include "visuals/camera/native_camera_view.hpp"
#include "game/player_skeleton.hpp"
#include "visuals/camera/third_person_camera.hpp"
#include "visuals/camera/third_person_view.hpp"
#include "features/norec/recoil_sensor.hpp"
#include "mics/movement/bunnyhop_motion.hpp"
#include "features/anti_aim/pitch_control.hpp"
#include "features/aim/auto_fire.hpp"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>
#include <mutex>

namespace so2 {
namespace nerest {

// сетится при загрузке НОВОЙ копии DLL (поколение в Local\\SO2CheatGen) —
// все потоки старой копии останавливаются, рендер уходит в passthrough
extern volatile long g_stop;
bool gen_publish_and_wait();   // до установки хуков: поколение + ack
void start_generation_watch(); // после установки хуков, даже без кадров

// ---- офсеты ядра 4.19.195 (kallsyms, профиль ef919584) ----
constexpr uint64_t INIT_TASK      = 0xFFFFFFFF822147C0;
constexpr uint64_t INIT_TOP_PGT   = 0xFFFFFFFF8220E000;
constexpr uint64_t LINUX_BANNER   = 0xFFFFFFFF81E00140;
constexpr uint64_t ENTRY_SYSCALL  = 0xFFFFFFFF81A00020;
// task_struct offsets — ВЕРИФИЦИРОВАНО по snap.bin (якорная схема, 2026-10-11):
//   comm=0x720: init_task="swapper/0", pid1="init", kthreadd="kthreadd"
//   tasks=0x470: init_task.next=pid1+0x470, pid1.prev=init_task+0x470,
//                pid1.next=kthreadd+0x470, kthreadd.prev=pid1+0x470 (цепь сходится)
//   pid/tgid=0x570/0x574: pid1→1/1, kthreadd→2/2
//   mm=0x4C0: pid1→0xFFFF88821A3E1400, kthreadd→0 (kernel thread)
constexpr uint64_t TASK_COMM   = 0x720;
constexpr uint64_t TASK_MM     = 0x4C0;
constexpr uint64_t TASK_TASKS  = 0x470;
constexpr uint64_t TASK_PID    = 0x570;
constexpr uint64_t TASK_TGID   = 0x574;
// mm_struct: pgd=0x30 (валидировано: pgd→живой PML4, low=115 записей);
// mmap=0x00 (цепочка VMA init'а: ELF 0x400000 + anon 0x7F8A…, next@0x10 живой)
constexpr uint64_t MM_PGD      = 0x30;
constexpr uint64_t MM_MMAP     = 0x00;
// vma (валидировано по цепочке pid1: start/end/next/flags сходятся)
constexpr uint64_t VMA_START   = 0x00;
constexpr uint64_t VMA_END     = 0x08;
constexpr uint64_t VMA_NEXT    = 0x10;
constexpr uint64_t VMA_FLAGS   = 0x50;

// ---- офсеты libunity 1.0.0 (build 69a652effabe2f13) ----
// Верифицировано по кэш-профилю Nerest (nerest_dump.bin @0x1AD000):
//   ake=0xC202058 (поля 0x98,0x68,0x70,0x90), gat=0xC203D50 (поля 0x30,0x18,…),
//   njh=0xC2062E0, jgi=0xC204D68, hp-класс=0xC2094C0 (поле 0x10)
//   0xC204210 (старый TI_GZX) в профиле ОТСУТСТВУЕТ — гипотеза убита, не использовать
constexpr uint64_t TI_AKE     = 0xC202058;
constexpr uint64_t TI_GAT     = 0xC203D50;
constexpr uint64_t TI_NJH     = 0xC2062E0;
constexpr uint64_t TI_YLW     = 0xC2094C0;   // hp/max_hp: единственное поле 0x10
constexpr uint64_t TI_JGI     = 0xC204D68;
// локальная identity (ida_research/05): слот 0xBE51020 → Il2CppClass →
// class+0x40 static_fields → statics+0x10 → объект {owner u32@0x10, instance@0x14}
constexpr uint64_t TI_LOCALID = 0xBE51020;
constexpr uint64_t LOCALID_OBJ  = 0x10;   // statics+0x10 → identity-объект
constexpr uint64_t LOCALID_OWNER = 0x10;  // identity+0x10 u32 owner (мой slot id)

// ---- il2cpp runtime-доступ к классам БЕЗ хардкода слотов ----
// IDA (sub_633EE24 = GetTypeInfoFromTypeDefinitionIndex):
//   static 0xC56E940 → heap-таблица Il2CppClass**[typeCount];
//   класс = *(u64*)( table + 8*index ).
// Индексы unpacked из слотов .data (формат лоадера: kind<<29 | idx<<1 | 1,
// подтверждено декомпиляцией sub_633EC98): ake/gat/njh — kind=1 (TypeInfo).
constexpr uint64_t IL2CPP_KLASS_TABLE = 0xC56E940;
constexpr uint64_t IL2CPP_META_BLOB   = 0xC56E910;   // static → global-metadata blob
constexpr uint32_t IDX_AKE = 0x1C844;   // слот 0xC202058 → (v>>1)&0xFFFFFFF
constexpr uint32_t IDX_GAT = 0x1D0F1;   // слот 0xC203D50
constexpr uint32_t IDX_NJH = 0x1E05C;   // слот 0xC2062E0
constexpr uint64_t TYPE_DEF_TABLE = 0xC572948;
// Il2CppClass
constexpr uint64_t CLASS_NAME      = 0x198;
constexpr uint64_t CLASS_STATIC    = 0x40;
constexpr uint64_t CLASS_INST_SIZE = 0xF8;
// объекты
constexpr uint64_t OBJ_KLASS    = 0x00;
constexpr uint64_t ARRAY_LEN    = 0x18;
constexpr uint64_t ARRAY_DATA   = 0x20;
constexpr uint64_t LIST_ITEMS   = 0x10;
constexpr uint64_t LIST_COUNT   = 0x18;

// ---- цепочка мира (FINDINGS.md, сверено с world_finder + профилем Nerest) ----
constexpr uint64_t NJH_FACTORY  = 0x40;   // njh → gat
constexpr uint64_t GAT_STORE    = 0x30;   // gat → gzx
constexpr uint64_t GZX_LIST     = 0x18;   // gzx → yjk<krm>
// ake (ida_research/01: netid@0x10 — ЧЕТЫРЕ поля; размер объекта 0x98):
//   u32 _id@0x10, u8 owner@0x14, u8 type@0x15, u16 instance@0x16 (калибровка akescan)
constexpr uint64_t AKE_NETID    = 0x10;   // = _id u32 (серверный id, НЕ owner!)
constexpr uint64_t AKE_OWNER    = 0x14;   // u8 owner — slot id игрока (<64)
constexpr uint64_t AKE_ETYPE    = 0x15;   // u8 type — вид сущности
constexpr uint64_t AKE_INST     = 0x16;   // u16 instance — счётчик спавнов
constexpr uint64_t AKE_PARTS    = 0x28;   // → rct (контейнер частей, fallback-путь)
constexpr uint64_t AKE_POSARR   = 0x60;   // → float3[] oeky (len@+0x18, data@+0x20) — основной путь позиции
constexpr uint64_t AKE_VIEW     = 0x68;   // → view (валидатор)
constexpr uint64_t AKE_STATS    = 0x70;   // → ylw
constexpr uint64_t AKE_TEAM     = 0x90;   // u8 флаги jqli: team = val & 3
constexpr uint64_t RCT_EURARR   = 0x20;   // rct → массив частей
constexpr uint64_t TOF_VEC0     = 0x10;   // часть+0x10 = float3 позиция
constexpr uint64_t YLW_U16      = 0x10;   // HP u16 (слот 0); maxHP@0x14, Armor@0x16
constexpr uint64_t YLW_FLOAT    = 0x20;   // float (кандидат HP от аудита — логируем)

struct Player {
    float x, y, z;
    float yaw = 0.f;         // ylw+0x20: направление взгляда (градусы)
    float head_y = 0.f;      // макушка из posarr (max-y) — точная высота бокса
    uint16_t hp;
    bool health_valid = false; // A failed HP read is distinct from confirmed zero HP.
    uint16_t armor = 0;      // ylw+0x16
    uint16_t max_armor = 0;
    bool armor_valid = false;
    bool has_helmet = false;
    bool helmet_valid = false;
    uint8_t weapon_id = 0;
    bool weapon_valid = false;
    uint64_t weapon_part = 0;
    uint64_t weapon_object = 0;
    PlayerEquipment::GrenadeThrow grenade_throw{};
    Vector3 shot_origin{};
    bool shot_origin_valid = false;
    uint64_t shot_origin_sampled_ms = 0;
    PlayerSkeleton skeleton{};
    SkeletonReadDiagnostics skeleton_diagnostics{};
    bool skeleton_root_valid = false;
    HitBoxBoneSnapshot hitbox_bones{};
    bool hitbox_read_valid = false;
    float hips_root_delta_m = 0.f;
    uint64_t sampled_ms = 0;
    int team;
    uint8_t owner = 0;   // slot id (ake+0x14): identity от камеры это owner self-сущности
    uint16_t inst = 0;   // instance (ake+0x16): счётчик спавнов — при смерти растёт
    uint32_t guest_pid = 0; // published with this snapshot; model bridge never races Engine::game_pid_
    char nick[24] = {};  // ник из ентити-листа (пока пусто = не резолвится)
    bool local;
    bool alive;
    uint64_t ake_ptr;
    uint64_t jsx_ptr;
};

// Read-only snapshot of the current local input command near a guest shot.
// This is not a capture of the command actually serialized on the wire.
struct ShotInputSnapshot {
    uint64_t host_ms = 0;
    uint64_t source_age_ms = 0;
    uint64_t input = 0;
    uint32_t tick = 0;
    float pitch = 0.f, yaw = 0.f;
    float secondary_pitch = 0.f, secondary_yaw = 0.f;
    bool secondary_valid = false;
    bool attack = false;
};

class Engine {
public:
    bool init();   // BstkVMM → PVM → CR3 → ядро → задача игры
    bool find_game_process();
    bool apply_proc(size_t idx);      // применить процесс #idx (сброс кэшей)
    bool switch_next_proc();         // следующий процесс игры (сабпроцесс unity)
    bool find_libunity();
    std::vector<Player> read_players();

    bool ready() const { return vmm_ok_ && game_pid_ > 0 && libunity_base_ > 0; }
    uint32_t game_pid() const { return game_pid_; }
    uint64_t libunity_base() const { return libunity_base_; }
    uint64_t game_cr3() const { return game_cr3_; }
    // фаза конвейера для статус-строки («жду процесс» / «не в матче» / «В МАТЧЕ: N»)
    const char* state() const { return state_str_; }
    bool in_match() const { return in_match_; }
    void set_state(const char* s);
    // identity-подсказка от трекера: VP-лока сидит на self-сущности → её
    // ake_ptr и owner (объектный уровень — stale-дубликаты слота не метятся)
    void set_identity_hint(uint32_t owner, uint64_t ake_ptr) {
        if (owner) { identity_hint_ = owner; identity_ptr_ = ake_ptr; }
    }
    // identity по НИКУ (главный источник — юзер сам говорит свой ник):
    // движок ищет owner с этим ником в карте ентити-листа
    void set_local_nick(const char* n);
    void force_nick_scan();              // форс пересбор карты ников
    uint32_t known_owner() const { return known_owner_; }
    // эффективный owner для STRICT-валидации камеры:
    // CWO (канонический ClientWorldOptions) > камера > ник
    uint32_t effective_owner() const {
        return cwo_owner_ ? cwo_owner_ : (identity_hint_ ? identity_hint_ : known_owner_);
    }
    // Only Chain A from the current world is authoritative enough to scope
    // an in-process shot hook. Camera/nickname hints can lag a match change.
    uint32_t verified_local_owner() const {
        const auto snapshot = verified_owner_stamp_.load(std::memory_order_acquire);
        const auto verified_ms = snapshot >> 8;
        const auto owner = static_cast<uint32_t>(snapshot & 0xFF);
        const auto now = GetTickCount64();
        return owner && verified_ms && now >= verified_ms &&
            now - verified_ms <= 120 ? owner : 0;
    }
    uint32_t my_team() const { return my_team_; }   // своя команда из CWO
    // НАПРАВЛЕНИЕ КАМЕРЫ из owv (команда ввода) — живое, меняется при движении мыши
    float cam_yaw() const { return cam_yaw_; }
    float cam_pitch() const { return cam_pitch_; }
    bool cam_dir_valid() const { return cam_dir_valid_; }
    // UI/консоль публикуют запрос; память меняет поток движка.
    void set_third_person(bool enabled) { tp_requested_.store(enabled); }
    bool third_person_requested() const { return tp_requested_.load(); }
    PatchState third_person_state() const { return tp_state_.load(); }
    void set_third_person_distance(int meters) {
        tp_distance_.store(meters < 1 ? 1 : meters > 5 ? 5 : meters);
    }
    int third_person_distance() const { return tp_distance_.load(); }
    float camera_setback() const { return tp_applied_distance_.load(); }
    uint64_t main_camera_object() const { return main_camera_object_.load(); }
    float camera_depth_error(float depth, float forward_length) const {
        const float current = std::fabs(depth - camera_setback() * forward_length);
        if (GetTickCount64() - tp_changed_ms_.load() >= 250) return current;
        const float previous = std::fabs(depth - tp_previous_distance_.load() * forward_length);
        return current < previous ? current : previous;
    }
    void set_skeleton(bool enabled) { skeleton_requested_.store(enabled); }
    bool skeleton_requested() const { return skeleton_requested_.load(); }
    void set_aim_bones(bool enabled) { aim_bones_requested_.store(enabled); }
    void update_skeletons(std::vector<Player>& players);
    void set_auto_fire_damage(bool enabled) { auto_fire_damage_requested_.store(enabled); }
    bool auto_fire_sampling_requested() const {
        return auto_fire_damage_requested_.load();
    }
    void set_silent_shot_origin(bool enabled) { silent_origin_requested_.store(enabled); }
    void update_auto_fire_damage(std::vector<Player>& players);
    std::optional<auto_fire::WeaponDamageProfile> auto_fire_damage(
        const Player& local, uint64_t now_ms) const;
    void tick_gameplay(bool local_alive);
    // Fresh native view/projection read on the calling render thread.
    bool camera_matrix(float out[16]) const;
    bool recoil_sample(RecoilSample& out) const;
    bool restore_gameplay();
    void set_bunnyhop(bool enabled) { bh_requested_.store(enabled); }
    bhop::Result bunnyhop_tick(bool active, float gain, float limit);
    std::string bunnyhop_diagnostics();
    void set_anti_aim(bool enabled) { aa_requested_.store(enabled); }
    anti_aim::Result anti_aim_tick(bool active, const anti_aim::Settings& settings);
    std::string anti_aim_diagnostics();
    bool shot_input_snapshot(ShotInputSnapshot& out);
    int nick_slots();                    // сколько слотов карты ников заполнено

    // чтение гостевой памяти процесса игры (через его CR3)
    bool read_game(uint64_t va, void* out, uint32_t len);
    uint64_t read_game_u64(uint64_t va);
    uint32_t read_game_u32(uint64_t va);
    uint16_t read_game_u16(uint64_t va);
    uint8_t read_game_u8(uint64_t va);

    // ---- живая отладка через пайп \\.\pipe\so2dbg ----
    bool dbg_read(uint64_t va, void* out, uint32_t len);   // impl в cpp (нужен ucr3+read_game_va)
    // Проверяет host-side attach к уже запущенному guest-процессу: CR3, VMA
    // и безопасный no-op PhysWrite/readback на существующем RW-адресе.
    std::string attach_diagnostics();
    uint64_t dbg_alt() const { return libunity_alt_; }
    uint64_t dbg_mm() const { return game_mm_; }
    uint64_t dbg_cr3() const { return game_cr3_; }
    uint64_t dbg_ucr3() const { return ucr3(); }
    void dbg_set_base(uint64_t b);

private:
    void discard_exited_process_gameplay();
    std::atomic<bool> skeleton_requested_{false};
    std::atomic<bool> aim_bones_requested_{false};
    std::atomic<bool> auto_fire_damage_requested_{false};
    std::atomic<bool> silent_origin_requested_{false};
    auto_fire::WeaponDamageCache auto_fire_damage_cache_;
    mutable std::mutex auto_fire_damage_mutex_;
    auto_fire::WeaponDamageSnapshot auto_fire_damage_snapshot_{};
    void clear_auto_fire_damage();
    vmm::VMMCtx* vmm_ = &vmm::g_vmm;
    bool vmm_ok_ = false;
    uint32_t game_pid_ = 0;
    uint64_t game_cr3_ = 0;
    uint64_t game_mm_ = 0;
    uint64_t libunity_base_ = 0;
    uint64_t libunity_alt_ = 0;   // вторая копия образа (античит маплит 2 шт)
    uint64_t ake_class_ = 0;
    char state_str_[112] = "init";
    bool in_match_ = false;
    uint64_t user_cr3_ = 0;   // рабочий CR3 user-памяти (pgd или vCPU-fallback)
    uint64_t ucr3() const { return user_cr3_ ? user_cr3_ : game_cr3_; }
    uint32_t identity_hint_ = 0;   // owner локального игрока от VP-локи трекера
    uint64_t identity_ptr_ = 0;    // ake-объект self (камера стоит на нём)
    uint32_t cwo_owner_ = 0;       // local owner from live LocalPlayer chain
    std::atomic<uint64_t> verified_owner_stamp_{0}; // tick<<8 | owner
    RecoilDataPatch nr_patch_;
    ThirdPersonCamera tp_patch_;
    ThirdPersonView tp_view_;
    std::atomic<bool> tp_requested_{false};
    std::atomic<int> tp_distance_{3};
    std::atomic<float> tp_applied_distance_{0.f}, tp_previous_distance_{0.f};
    std::atomic<uint64_t> tp_changed_ms_{0};
    std::atomic<uint64_t> main_camera_object_{0};
    std::atomic<PatchState> tp_state_{PatchState::off};
    uint32_t my_team_ = 0;         // своя команда (CWO+0x18)
    float cam_yaw_ = 0.f;          // камера из owv (живое направление)
    float cam_pitch_ = 0.f;
    bool cam_dir_valid_ = false;
    char local_nick_[24] = {};     // ник юзера (identity по нику)
    uint32_t known_owner_ = 0;     // owner, чей ник == local_nick_ (карта ников)

    void publish_camera_state();
    void publish_camera_matrix(const PatchContext& context, const RecoilSource& recoil);
    mutable std::mutex camera_matrix_mutex_;
    PatchContext camera_source_context_{};
    uint64_t camera_source_object_ = 0, camera_source_ms_ = 0, camera_source_generation_ = 0;
    vmm::FN_PGMR3PhysReadExternal camera_source_read_ = nullptr;
    RecoilSource recoil_source_{};
    std::atomic<bool> bh_requested_{false};
    bhop::Source bh_source_{};
    bhop::Motion bh_motion_{};
    bhop::AirParameters bh_air_{};
    float bh_target_ = 0, bh_baseline_ = 0, bh_actual_ = 0, bh_peak_ = 0;
    unsigned bh_targets_ = 0, bh_confirmed_ = 0;
    bool bh_verify_ = false;
    PatchContext bh_context_{};
    std::uint64_t bh_source_ms_ = 0;
    std::atomic<bool> aa_requested_{false};
    anti_aim::Source aa_source_{};
    anti_aim::PitchLimits aa_patch_{};
    anti_aim::Jitter aa_jitter_{};
    PatchContext aa_context_{};
    std::uint64_t aa_source_ms_ = 0;
    unsigned aa_writes_ = 0;
    unsigned aa_confirmed_ = 0;
    bool aa_phase_seen_ = false;
    anti_aim::Result aa_result_{};

    // walk по task list от init_task
    bool walk_tasks();
    // скан VMA на libunity
    bool scan_vma_for_libunity();
    void collect_rw_vmas();
    // чтение через PGMR3PhysReadExternal с трансляцией через game CR3
    uint64_t game_va_to_pa(uint64_t va);
};

extern Engine g_engine;

// фон: init с ретраями + опрос read_players ~8 Гц; рендер читает снапшот
void start_engine();
std::vector<Player> cached_players(uint64_t* published_ms = nullptr,
                                   bool* published_in_match = nullptr);
const char* owner_nick(uint8_t owner);   // ник из карты (без привязки к слоту)

} // namespace nerest
} // namespace so2
