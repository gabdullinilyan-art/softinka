// nerest_engine.cpp — полная копия движка Nerest/standoff2external
// BstkVMM → CR3 → ядро → задача игры → libunity → typeinfo → registry →
// скан кучи → игроки (позиция/HP/команда/локал)
#include "game/nerest_engine.hpp"
#include "game/player_bounds.hpp"
#include "game/player_position.hpp"
#include "game/process_selection.hpp"
#include "game/health_transition_probe.hpp"
#include "core/common.hpp"
#include "visuals/render/renderer.hpp"   // unhook_gl_overlay
#include "mics/movement/bunnyhop.hpp"
#include "features/anti_aim/anti_aim.hpp"
#include "features/features.hpp"
#include "mics/assets/asset_bundles.hpp"
#include "mics/cosmetics/local_model.hpp"
#include "mics/cosmetics/knife_bundle.hpp"
#include "mics/feedback/hit_feedback.hpp"
#include "mics/feedback/feedback_bridge.hpp"
#include "features/aim/silent_bridge.hpp"
#include "visuals/visibility/visibility_bridge.hpp"
#include "mics/cosmetics/skin_bridge.hpp"
#include "mics/cosmetics/glove_bridge.hpp"
#include "mics/feedback/damage_bridge.hpp"
#include "features/aim/shot_origin.hpp"
#include <cstring>
#include <cmath>
#include <chrono>
#include <thread>
#include <algorithm>

// живая VP-матрица рендера (renderer.cpp) — для консольной команды "vp"
namespace so2 {
extern float g_vp_live[16];
extern volatile unsigned long long g_vp_live_ms;
}

namespace so2 {
namespace nerest {

Engine g_engine;
// Shared guest caches and patch lifetimes have one serialized owner.
static std::recursive_mutex s_engine_mu;
static health_transition_probe::Probe s_hp_transitions;

volatile long g_stop = 0;
volatile uint64_t g_dbg_ticks = 0;     // read_players вызвана
volatile uint64_t g_dbg_scan_mb = 0;   // последний прогресс скана кучи
volatile uint64_t g_dbg_scan_epoch = 0;
volatile uint64_t g_dbg_njh1 = 0, g_dbg_gat = 0, g_dbg_ake1 = 0;
volatile uint64_t g_dbg_stage = 0;
volatile uint64_t g_dbg_s_njh = 0, g_dbg_s_gat = 0, g_dbg_arr = 0, g_dbg_len = 0;

// ---- процессы игры: основной и возможные вспомогательные. Кандидат без
//      libunity не может стать активным, даже если его task comm совпадает. ----
using ProcInfo = process_selection::Candidate;
static std::vector<ProcInfo> g_procs;
static size_t g_cur_proc = 0;
uint64_t g_scan_epoch = 1;   // инкремент = сброс static-кэшей read_players
volatile long g_auto_switch = 1;   // авто-перебор процессов (консоль: auto 0/1)

// ---- поколение копий DLL: Local\SO2CheatGen {u64 gen; u64 ack}.
//      Новая копия ПАБЛИШИТ gen и ЖДЁТ ack от предыдущей (та снимает хуки),
//      только потом ставит свои — иначе двойной hook/ImGui в одном GL = краш. ----
struct GenShm { uint64_t gen, ack; };
static uint64_t s_my_gen = 0;
static HANDLE s_gen_map = nullptr;
static GenShm* s_gen = nullptr;
static bool s_gen_claimed = false;

bool gen_publish_and_wait() {
    s_gen_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                   0, sizeof(GenShm), "LocalSO2CheatGen"); // Legacy name: old builds dropped the backslash.
    if (!s_gen_map) return false;
    s_gen = (GenShm*)MapViewOfFile(s_gen_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GenShm));
    if (!s_gen) { CloseHandle(s_gen_map); s_gen_map = nullptr; return false; }
    uint64_t prev = s_gen->gen;
    s_my_gen = prev + 1;
    s_gen->gen = s_my_gen;
    LOG("[gen] копия DLL поколение %llu (пред. %llu)",
        (unsigned long long)s_my_gen, (unsigned long long)prev);
    if (prev == 0) { s_gen_claimed = true; return true; }
    for (int i = 0; i < 40; i++) {   // до 8с
        if (s_gen->ack >= prev) {
            LOG("[gen] предыдущая копия отключилась (ack=%llu)",
                (unsigned long long)s_gen->ack);
            s_gen_claimed = true;
            return true;
        }
        Sleep(200);
    }
    LOG("[gen] ПОДТВЕРЖДЕНИЯ НЕТ (ack=%llu) — предыдущая копия legacy или зависла",
        (unsigned long long)s_gen->ack);
    InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(&s_gen->gen),
                                 static_cast<LONG64>(prev), static_cast<LONG64>(s_my_gen));
    return false;
}

static void gen_watch_thread() {
    if (!s_gen) return;
    while (!g_stop) {
        if (s_gen->gen > s_my_gen) {
            InterlockedExchange(&g_stop, 1);
            stop_bunnyhop(); // Release synthetic input before the next DLL owns it.
            stop_auto_fire();
            const bool auto_fire_joined = shutdown_auto_fire_watchdog();
            stop_anti_aim();
            silent_bridge::stop();
            visibility_bridge::stop();
            skin_bridge::stop();
            glove_bridge::stop();
            damage_bridge::stop();
            asset_bundles::stop();
            local_model::stop();
            knife_bundle::stop();
            feedback_bridge::stop();
            hit_feedback::stop();
            // Never hand a new DLL patched bytes as its originals.
            while (!g_engine.restore_gameplay()) {
                // The game may have exited during handoff. A complete task
                // walk retires its unreachable patch state before we ack.
                g_engine.find_game_process();
                Sleep(200);
            }
            unhook_gl_overlay();          // рендер этой копии больше не в цепочке
            if (!auto_fire_joined) {
                LOG("[gen] auto fire watchdog did not join; withholding handoff acknowledgement");
                break;
            }
            s_gen->ack = s_my_gen;        // подтверждаем выключение
            LOG("[gen] загрузилась новая копия (%llu) — хуки сняты, отключаюсь",
                (unsigned long long)s_gen->gen);
            break;
        }
        for (int i = 0; i < 20 && !g_stop; i++) Sleep(10);   // poll 200мс
    }
}

void start_generation_watch() {
    if (!s_gen_claimed) return;
    static std::once_flag once;
    std::call_once(once, [] { std::thread(gen_watch_thread).detach(); });
}

// ---- кэш игроков для рендера: поток движка → draw_esp ----
static std::mutex g_pl_mu;
static std::vector<Player> g_pl_cache;
static uint64_t g_pl_cache_ms = 0;
static bool g_pl_cache_in_match = false;
static bool g_eng_thread_started = false;

static void stop_sleep(int ms) {
    for (int elapsed = 0; elapsed < ms && !g_stop;) {
        const int slice = (std::min)(25, ms - elapsed); Sleep(slice); elapsed += slice;
    }
}

static void engine_thread() {
    int no_proc = 0;
    while (!g_stop) {
        // авто-переключение процесса: работаем ВСЕГДА (и пока не ready тоже)
        {
            static int stuck = 0;
            static uint64_t last_discovery_ms = 0;
            const char* st = g_engine.state();
            if (strstr(st, "не готовы") || strstr(st, "il2cpp") ||
                strstr(st, "libunity не найдена")) {
                // A live PID may exit while ready() still has its old image
                // address. Rewalk the task list occasionally without resetting
                // caches when the same pid/mm/pgd remains active.
                const uint64_t now = GetTickCount64();
                if (g_engine.ready() &&
                    (!last_discovery_ms || now < last_discovery_ms ||
                     now - last_discovery_ms >= 15000)) {
                    last_discovery_ms = now;
                    const uint32_t previous_pid = g_engine.game_pid();
                    if (g_engine.find_game_process() &&
                        (g_engine.game_pid() != previous_pid || !g_engine.ready())) {
                        if (g_engine.find_libunity()) {
                            g_engine.set_state("готов, жду мир");
                            stuck = 0;
                        } else {
                            g_engine.set_state("libunity не найдена");
                        }
                    }
                }
                if (g_auto_switch && g_procs.size() > 1 && ++stuck >= 16) {
                    stuck = 0;
                    // switch_next_proc verifies the image and restores the
                    // previous process when this candidate has no libunity.
                    g_engine.switch_next_proc();
                }
            } else {
                stuck = 0;
            }
        }
        if (!g_engine.ready()) {
            std::vector<Player> empty;
            g_engine.update_auto_fire_damage(empty);
            g_engine.tick_gameplay(false);
            // игра может быть не запущена в момент инжекта — ретраи
            if (g_engine.init()) {
                LOG("[nerest] поток движка: готов, pid=%u", g_engine.game_pid());
            } else if (++no_proc % 15 == 1) {
                LOG("[nerest] поток движка: жду процесс игры (%d попыток)", no_proc);
            }
            { std::lock_guard<std::mutex> lk(g_pl_mu); g_pl_cache.clear();
              g_pl_cache_ms = 0; g_pl_cache_in_match = false; }
            stop_sleep(2000);
            continue;
        }
        const auto sample_started = std::chrono::steady_clock::now();
        auto v = g_engine.read_players();
        g_engine.update_skeletons(v);
        g_engine.update_auto_fire_damage(v);
        const bool local_alive = std::any_of(v.begin(), v.end(), [](const Player& p) {
            return p.local && p.alive && p.hp > 0;
        });
        g_engine.tick_gameplay(local_alive);
        { std::lock_guard<std::mutex> lk(g_pl_mu); g_pl_cache = std::move(v);
          g_pl_cache_ms = GetTickCount64(); g_pl_cache_in_match = g_engine.in_match(); }
        // Sample faster for auto-fire only when the VMM scan leaves time to
        // sleep.  A heavy scan keeps the original 33 ms budget instead of
        // saturating the worker while Unity is busy with physics.
        const auto sample_elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - sample_started).count();
        const int sample_period_ms = !g_engine.auto_fire_sampling_requested() ? 33 :
            sample_elapsed_ms <= 10 ? 16 : sample_elapsed_ms <= 16 ? 25 : 33;
        if (sample_elapsed_ms < sample_period_ms)
            stop_sleep(static_cast<int>(sample_period_ms - sample_elapsed_ms));
    }
    std::vector<Player> empty;
    g_engine.update_auto_fire_damage(empty);
    g_engine.restore_gameplay();   // вернуть код игры до оригинала
    LOG("[gen] движок остановлен (новая копия DLL)");
}

static void dbg_console_thread();   // определена ниже (после walk_vmas)

void start_engine() {
    if (g_eng_thread_started) return;
    g_eng_thread_started = true;
    std::thread(engine_thread).detach();
    std::thread(dbg_console_thread).detach();
}

std::vector<Player> cached_players(uint64_t* published_ms, bool* published_in_match) {
    std::lock_guard<std::mutex> lk(g_pl_mu);
    if (published_ms) *published_ms = g_pl_cache_ms;
    if (published_in_match) *published_in_match = g_pl_cache_in_match;
    if (!g_pl_cache_ms || GetTickCount64() - g_pl_cache_ms > 250) return {};
    return g_pl_cache;
}



// ---- чтение гостевой физической памяти ----
static bool read_phys(uint64_t pa, void* out, uint32_t len) {
    if (!vmm::g_vmm.PhysRead || !vmm::g_vmm.pVM) return false;
    __try {
        return vmm::g_vmm.PhysRead(vmm::g_vmm.pVM, pa, out, len, 0) == 0;
    } __except (1) { return false; }
}

// ---- TLB трансляций: без него каждый 8-байтовый read = 4 физических чтения,
//      и тысячи таких подряд душат PGM-lock эмулятора (краш BlueStacks).
//      Два пула: kernel (init_top_pgt) и game (pgd) — чередуемся без сбросов.
struct TlbE { uint64_t vpn, ppn; };
struct TlbPool { uint64_t cr3; TlbE e[1024]; };
static TlbPool g_tlb_k = {}, g_tlb_g = {};
static uint64_t kernel_cr3 = 0;   // PA init_top_pgt (заполняет init_kernel_cr3)

// ---- 4-уровневый walk через указанный CR3 (+TLB) ----
static uint64_t va_to_pa(uint64_t cr3, uint64_t va) {
    TlbPool* pool;
    if (cr3 == kernel_cr3) {
        if (g_tlb_k.cr3 != cr3) { memset(&g_tlb_k, 0, sizeof(g_tlb_k)); g_tlb_k.cr3 = cr3; }
        pool = &g_tlb_k;
    } else {
        if (g_tlb_g.cr3 != cr3) { memset(&g_tlb_g, 0, sizeof(g_tlb_g)); g_tlb_g.cr3 = cr3; }
        pool = &g_tlb_g;
    }
    uint64_t vpn = va >> 12;
    TlbE& e = pool->e[vpn & 1023];
    if (e.vpn == vpn) return (e.ppn << 12) | (va & 0xFFF);
    uint64_t table = cr3 & ~0xFFFull;
    for (int level = 3; level >= 0; level--) {
        uint32_t idx = (uint32_t)((va >> (12 + 9 * level)) & 0x1FF);
        uint64_t entry;
        if (!read_phys(table + idx * 8, &entry, 8)) return 0;
        if (!(entry & 1)) return 0;
        if (level > 0 && (entry & 0x80)) {
            uint32_t shift = 12 + 9 * level;
            uint64_t base = (entry & 0x000FFFFFFFFFF000ULL) & ~((1ULL << shift) - 1);
            uint64_t pa = base | (va & ((1ULL << shift) - 1));
            e.vpn = vpn; e.ppn = pa >> 12;   // 4K-страница внутри huge
            return pa;
        }
        table = entry & 0x000FFFFFFFFFF000;
    }
    e.vpn = vpn; e.ppn = table >> 12;
    return table | (va & 0xFFF);
}

// ---- чтение kernel VA через init_top_pgt (PA 0x220E000) ----
// vCPU CR3 — это CR3 user-процесса (KPTI), ядро замаплено только частично.
// init_top_pgt мапит ВСЁ ядро + direct map (всю физическую память).
static bool init_kernel_cr3() {
    if (kernel_cr3) return true;
    // init_top_pgt VA = 0xFFFFFFFF8220E000
    // kernel phys base = 0x1000000, virtual base = 0xFFFFFFFF81000000
    // PA = VA - 0xFFFFFFFF80000000
    // Проверка: init_top_pgt[511] должен содержать указатель на PDPT (present)
    uint64_t candidate_pa = 0x220E000;   // PA of init_top_pgt
    uint64_t pml4e;
    if (!read_phys(candidate_pa + 511 * 8, &pml4e, 8)) {
        LOG("[nerest] init_top_pgt PA 0x%llX не читается", (unsigned long long)candidate_pa);
        return false;
    }
    if (!(pml4e & 1)) {
        LOG("[nerest] init_top_pgt[511] not present (0x%llX)", (unsigned long long)pml4e);
        return false;
    }
    kernel_cr3 = candidate_pa;
    LOG("[nerest] kernel CR3 (init_top_pgt PA) = 0x%llX, PML4[511]=0x%llX",
        (unsigned long long)kernel_cr3, (unsigned long long)pml4e);
    return true;
}

static bool read_kernel(uint64_t va, void* out, uint32_t len) {
    // используем init_top_pgt для полного доступа к ядру
    uint64_t cr3 = kernel_cr3;
    if (!cr3) {
        // fallback: vCPU CR3 (может не мапить все kernel страницы)
        cr3 = vmm::g_vmm.cr3;
    }
    uint8_t* dst = (uint8_t*)out;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pa = va_to_pa(cr3, va + done);
        if (!pa) return false;
        uint32_t chunk = 0x1000 - (uint32_t)(pa & 0xFFF);
        if (chunk > len - done) chunk = len - done;
        if (!read_phys(pa, dst + done, chunk)) return false;
        done += chunk;
    }
    return true;
}

// ---- ЧТЕНИЕ VA процесса игры (через game CR3) со СТРАНИЧНЫМ КЭШЕМ ----
// Цепочка ake→njh→gat→gzx→list трогает одни страницы по 10-20 раз за тик
// (каждое поле = отдельный read). Кэш: страница 4KB читается ОДНИМ
// PhysRead, повторные чтения из буфера (memcpy). Живёт один тик —
// сбрасывается поколением в начале read_players. После write страница
// инвалидируется.
static uint8_t s_pc_data[256][0x1000];       // 1 MB кэша страниц
static uint64_t s_pc_pa[256];
static uint64_t s_pc_gen_slot[256];
static uint64_t s_pc_gen = 0;
static uint32_t s_pc_hits = 0, s_pc_miss = 0;

static void page_cache_new_epoch() { s_pc_gen++; s_pc_hits = s_pc_miss = 0; }
static void page_cache_inval_pa(uint64_t pa) {
    uint64_t page = pa & ~0xFFFull;
    uint32_t slot = (uint32_t)((page >> 12) & 255);
    if (s_pc_pa[slot] == page) s_pc_pa[slot] = 0;
}

static bool read_game_va(uint64_t cr3, uint64_t va, void* out, uint32_t len) {
    uint8_t* dst = (uint8_t*)out;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pa = va_to_pa(cr3, va + done);
        if (!pa) return false;
        uint32_t chunk = 0x1000 - (uint32_t)(pa & 0xFFF);
        if (chunk > len - done) chunk = len - done;
        uint64_t page_pa = pa & ~0xFFFull;
        uint32_t slot = (uint32_t)((page_pa >> 12) & 255);
        if (s_pc_pa[slot] == page_pa && s_pc_gen_slot[slot] == s_pc_gen) {
            s_pc_hits++;
        } else {
            s_pc_miss++;
            // страница целиком за один PhysRead
            __try {
                if (vmm::g_vmm.PhysRead(vmm::g_vmm.pVM, page_pa,
                                        s_pc_data[slot], 0x1000, 0) != 0)
                    return false;
            } __except (1) { return false; }
            s_pc_pa[slot] = page_pa;
            s_pc_gen_slot[slot] = s_pc_gen;
        }
        uint32_t off = (uint32_t)(pa & 0xFFF);
        uint32_t n = chunk < (0x1000 - off) ? chunk : (0x1000 - off);
        memcpy(dst + done, s_pc_data[slot] + off, n);
        done += n;
    }
    return true;
}

// Guest data writes for reversible camera/view transactions and owned cleanup.
static bool write_phys(uint64_t pa, const void* src, uint32_t len) {
    if (!vmm::g_vmm.PhysWrite || !vmm::g_vmm.pVM) return false;
    __try {
        return vmm::g_vmm.PhysWrite(vmm::g_vmm.pVM, pa, src, len, 0) == 0;
    } __except (1) { return false; }
}
static bool write_game_va(uint64_t cr3, uint64_t va, const void* src, uint32_t len) {
    const uint8_t* s = (const uint8_t*)src;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pa = va_to_pa(cr3, va + done);
        if (!pa) return false;
        uint32_t chunk = 0x1000 - (uint32_t)(pa & 0xFFF);
        if (chunk > len - done) chunk = len - done;
        if (!write_phys(pa, s + done, chunk)) return false;
        page_cache_inval_pa(pa);   // записали — кэш страницы устарел
        done += chunk;
    }
    return true;
}

// Patch callbacks bypass both TLB and page cache: verification must observe RAM.
// A context retains the exact VM, page table and image used on first application.
static bool patch_context_valid(const PatchContext& ctx) {
    return ctx.identity == reinterpret_cast<uint64_t>(vmm::g_vmm.pVM) &&
        ctx.cr3 && ctx.base && vmm::g_vmm.PhysRead && vmm::g_vmm.pVM;
}
static bool patch_read(const PatchContext& ctx, uint64_t va, void* out, size_t len) {
    if (!patch_context_valid(ctx)) return false;
    auto* dst = static_cast<uint8_t*>(out);
    for (size_t done = 0; done < len;) {
        memset(&g_tlb_g, 0, sizeof(g_tlb_g));
        const uint64_t pa = va_to_pa(ctx.cr3, va + done);
        if (!pa) return false;
        const uint32_t size = static_cast<uint32_t>(std::min<size_t>(len - done, 0x1000 - (pa & 0xFFF)));
        if (!read_phys(pa, dst + done, size)) return false;
        done += size;
    }
    return true;
}
static bool patch_write(const PatchContext& ctx, uint64_t va, const void* src, size_t len) {
    static const bool safe = [] {
        char value[8] = {};
        return GetEnvironmentVariableA("SO2_SAFE", value, sizeof(value)) > 0 &&
               value[0] == '1';
    }();
    /* Safe profile allows host-side chams and SendInput recoil; every guest
     * byte write goes through here, so this is the single choke point. */
    if (safe && !getenv("SO2_GUEST_WRITES")) return false;
    if (!patch_context_valid(ctx) || !vmm::g_vmm.PhysWrite ||
        (len != 1 && (len != 4 || (va & 3)))) return false;
    memset(&g_tlb_g, 0, sizeof(g_tlb_g));
    return write_game_va(ctx.cr3, va, src, static_cast<uint32_t>(len));
}

void Engine::update_skeletons(std::vector<Player>& players) {
    if ((!skeleton_requested_.load() && !aim_bones_requested_.load()) || g_stop) return;
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    struct HitBoxCacheEntry {
        uint32_t pid = 0;
        uint64_t epoch = 0, actor = 0, model = 0, sampled_ms = 0;
        uint16_t instance = 0;
        HitBoxBoneSnapshot bones{};
        bool valid = false;
    };
    // Hitbox components belong to the model prefab and seldom change while
    // its actor/instance survives. Keep the read-only diagnostic bounded at
    // two samples per second per model rather than traversing every collider
    // on each 30 Hz skeleton update.
    static std::array<HitBoxCacheEntry, 64> hitbox_cache{};
    static std::size_t hitbox_cache_next = 0;
    const PatchContext context{ucr3(), libunity_base_, reinterpret_cast<uint64_t>(vmm::g_vmm.pVM)};
    if (!ready() || !in_match_) return;
    auto read = [](const PatchContext& source, uint64_t address, void* output, size_t size) {
        return size <= 0x10000 && read_game_va(source.cr3, address, output, static_cast<uint32_t>(size));
    };
    for (auto& player : players) {
        player.skeleton = {};
        player.skeleton_diagnostics = {};
        player.skeleton_root_valid = false;
        player.hitbox_bones = {};
        player.hitbox_read_valid = false;
        player.hips_root_delta_m = 0.f;
        player.sampled_ms = 0;
        if (!player.alive || !player.hp) continue;
        const auto sampled_ms = GetTickCount64();
        PlayerSkeleton skeleton;
        if (read_player_skeleton(context, player.ake_ptr, skeleton, read, &player.skeleton_diagnostics)) {
            // Reject a stale model from a previous spawn or an unrelated rig.
            const auto hips = skeleton.position(BodyBone::hips);
            const auto delta = hips - Vector3{player.x, player.y, player.z};
            const float distance = len3(delta);
            if (skeleton_detail::position_valid(delta) && std::isfinite(distance) &&
                distance < 4.f) {
                player.skeleton = skeleton;
                player.skeleton_root_valid = true;
                player.hips_root_delta_m = distance;
                player.sampled_ms = sampled_ms;
                const auto model = player.skeleton_diagnostics.model;
                HitBoxCacheEntry* hitbox_entry = nullptr;
                for (auto& entry : hitbox_cache) {
                    if (entry.pid == game_pid_ && entry.epoch == g_scan_epoch &&
                        entry.actor == player.ake_ptr && entry.model == model &&
                        entry.instance == player.inst) {
                        hitbox_entry = &entry;
                        break;
                    }
                }
                // A failed collider read can be transient during a respawn.
                // Retry failures promptly; a successful prefab snapshot is
                // stable enough to retain for half a second.
                const uint64_t retry_ms = hitbox_entry && hitbox_entry->valid ? 500 : 50;
                if (!hitbox_entry || sampled_ms < hitbox_entry->sampled_ms ||
                    sampled_ms - hitbox_entry->sampled_ms >= retry_ms) {
                    if (!hitbox_entry)
                        hitbox_entry = &hitbox_cache[hitbox_cache_next++ % hitbox_cache.size()];
                    *hitbox_entry = {game_pid_, g_scan_epoch, player.ake_ptr, model,
                                     sampled_ms, player.inst};
                    hitbox_entry->valid = read_model_hitbox_bones(context, model,
                        hitbox_entry->bones, read);
                }
                player.hitbox_read_valid = hitbox_entry->valid;
                player.hitbox_bones = hitbox_entry->bones;
            }
        }
    }
}

static uint64_t find_main_camera(const PatchContext& ctx);

void Engine::tick_gameplay(bool local_alive) {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    const PatchContext ctx{ucr3(), libunity_base_, reinterpret_cast<uint64_t>(vmm::g_vmm.pVM)};
    const bool can_apply = !g_stop && ready() && in_match_ && local_alive;
    const uint64_t camera_controller = can_apply ? find_main_camera(ctx) : 0;
    MainCameraSample camera_sample{};
    main_camera_object_.store(camera_controller && read_camera_controller(ctx, camera_controller, camera_sample, patch_read)
        ? camera_sample.camera : 0);
    uint64_t local_actor = 0;
    if (can_apply) {
        std::lock_guard<std::mutex> players_lock(g_pl_mu);
        for (const auto& player : g_pl_cache)
            if (player.local && player.alive && player.hp) { local_actor = player.ake_ptr; break; }
    }
    bhop::Source next_motion{};
    if (can_apply && bh_requested_.load()) bhop::resolve(ctx, local_actor, next_motion, patch_read);
    if (!(next_motion == bh_source_) || !(ctx == bh_context_)) {
        bh_air_.restore(patch_read, patch_write);
        bh_motion_.reset(); bh_target_ = 0; bh_verify_ = false;
    }
    bh_source_ = next_motion;
    bh_context_ = ctx;
    bh_source_ms_ = next_motion.motion ? GetTickCount64() : 0;

    anti_aim::Source next_angles{};
    // Cache a read-only input/serializer sample for aadiag even with the
    // anti-aim feature disabled; no guest writes occur on this path.
    if (can_apply) anti_aim::resolve(ctx, local_actor, next_angles, patch_read);
    if (!(next_angles == aa_source_) || !(ctx == aa_context_)) {
        aa_patch_.restore(patch_read, patch_write); aa_jitter_.reset(); aa_phase_seen_ = false;
    }
    aa_source_ = next_angles; aa_context_ = ctx;
    aa_source_ms_ = next_angles.system ? GetTickCount64() : 0;

    // Retain restoration for a transaction owned by an older host build.
    nr_patch_.restore(patch_read, patch_write);
    RecoilSource recoil{};
    if (can_apply) resolve_recoil_source(ctx, local_actor, recoil, patch_read, libunity_alt_);
    if (can_apply && tp_requested_.load()) {
        if (!camera_controller) {
            tp_patch_.restore(patch_read, patch_write);
            tp_view_.restore(patch_read, patch_write);
        } else if (tp_view_.apply(ctx, local_actor, patch_read, patch_write)) {
            if (!tp_patch_.apply(ctx, camera_controller, tp_distance_.load(), patch_read, patch_write))
                tp_view_.restore(patch_read, patch_write);
        } else tp_patch_.restore(patch_read, patch_write);
    } else {
        tp_patch_.restore(patch_read, patch_write);
        tp_view_.restore(patch_read, patch_write);
    }
    const auto tp = tp_patch_.state() == PatchState::restore_pending || tp_view_.state() == PatchState::restore_pending
        ? PatchState::restore_pending : tp_patch_.state() == PatchState::active && tp_view_.state() == PatchState::active
        ? PatchState::active : tp_view_.state() == PatchState::unsupported ? PatchState::unsupported :
        tp_view_.state() == PatchState::error ? PatchState::error : tp_patch_.state();
    if (tp_state_.exchange(tp) != tp)
        LOG("[third-person] state=%d distance=%d controller=0x%llX (camera + body/animation view)",
            static_cast<int>(tp), tp_distance_.load(), (unsigned long long)tp_patch_.object());
    publish_camera_state();
    publish_camera_matrix(ctx, recoil);
}

void Engine::publish_camera_state() {
    const float next = tp_patch_.pending() ? static_cast<float>(tp_patch_.distance()) : 0.f;
    const float previous = tp_applied_distance_.load();
    if (next == previous) return;
    tp_previous_distance_.store(previous);
    tp_changed_ms_.store(GetTickCount64());
    tp_applied_distance_.store(next);
}

bhop::Result Engine::bunnyhop_tick(bool active, float gain, float limit) {
    // Input owns a message pump: never block its keyboard hook behind a heap scan.
    std::unique_lock<std::recursive_mutex> lock(s_engine_mu, std::try_to_lock);
    if (!lock.owns_lock()) return {bhop::State::waiting};
    const auto now = GetTickCount64();
    if (!active || !bh_requested_.load() || g_stop) {
        bh_motion_.reset(); bh_target_ = 0; bh_verify_ = false;
        return {bh_air_.restore(patch_read, patch_write) ? bhop::State::off : bhop::State::write_error};
    }
    if (!bh_source_ms_ || now < bh_source_ms_ || now - bh_source_ms_ > 200) {
        bh_air_.restore(patch_read, patch_write);
        bh_motion_.reset(); bh_target_ = 0; bh_verify_ = false;
        return {bhop::State::waiting};
    }
    bhop::Sample sample{};
    if (!bhop::sample(bh_context_, bh_source_, sample, patch_read)) {
        // A single torn read is not a new activation; Motion handles >100 ms gaps.
        bh_air_.restore(patch_read, patch_write);
        return {bhop::State::read_error};
    }
    bh_actual_ = std::hypot(sample.actual_velocity.x, sample.actual_velocity.z);
    bh_peak_ = std::max(bh_peak_, bh_actual_);
    if (bh_verify_ && sample.jumping && bh_actual_ > bh_baseline_ * 1.1f + .1f) {
        ++bh_confirmed_; bh_verify_ = false;
        LOG("[bhop] movement confirmed baseline=%.2f actual=%.2f target=%.2f", bh_baseline_, bh_actual_, bh_target_);
    }
    bhop::Result result{sample.grounded ? bhop::State::ready : bhop::State::airborne,
                        true, sample.grounded, bh_actual_};
    if (sample.grounded && !sample.jumping) { bh_target_ = 0; bh_verify_ = false; }
    const auto impulse = bh_motion_.step(sample, now, gain, limit);
    if (impulse.apply) {
        bh_target_ = std::hypot(impulse.x, impulse.z);
        bh_baseline_ = bh_actual_; bh_verify_ = true; ++bh_targets_;
        result.state = bhop::State::boosted;
        LOG("[bhop] native air target=%.2f baseline=%.2f model=%.2f", bh_target_, bh_actual_, bhop::speed(sample));
    }
    const bool ok = gain > 0 ? bh_air_.update(bh_context_, bh_source_, bh_target_, limit, patch_read, patch_write)
                             : bh_air_.restore(patch_read, patch_write);
    if (!ok) {
        result.state = bhop::State::write_error; result.valid = false; bh_verify_ = false;
    }
    return result;
}

std::string Engine::bunnyhop_diagnostics() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    char text[768];
    snprintf(text, sizeof(text),
        "requested=%d state=%d paused=%d actor=0x%llX motion=0x%llX parameters=0x%llX lease=%d\n"
        "actual=%.3f peak=%.3f target=%.3f baseline=%.3f targets=%u confirmed=%u\n",
        int(bh_requested_.load()), int(bunnyhop_status()), int(bunnyhop_paused()),
        (unsigned long long)bh_source_.actor, (unsigned long long)bh_source_.motion,
        (unsigned long long)bh_air_.object(), int(bh_air_.pending()),
        bh_actual_, bh_peak_, bh_target_, bh_baseline_, bh_targets_, bh_confirmed_);
    return text;
}

anti_aim::Result Engine::anti_aim_tick(bool active, const anti_aim::Settings& settings) {
    std::unique_lock<std::recursive_mutex> lock(s_engine_mu, std::try_to_lock);
    if (!lock.owns_lock()) return {anti_aim::State::waiting};
    const auto now = GetTickCount64();
    if (!active || !aa_requested_.load() || g_stop ||
        !anti_aim::has_valid_mode(settings)) {
        aa_jitter_.reset(); aa_phase_seen_ = false;
        aa_result_ = {aa_patch_.restore(patch_read, patch_write) ? anti_aim::State::off : anti_aim::State::write_error};
        return aa_result_;
    }
    if (!aa_source_ms_ || now < aa_source_ms_ || now - aa_source_ms_ > 200) {
        aa_patch_.restore(patch_read, patch_write); aa_jitter_.reset();
        aa_result_ = {anti_aim::State::waiting}; return aa_result_;
    }
    anti_aim::Sample sample{};
    if (!anti_aim::sample(aa_context_, aa_source_, sample, patch_read)) {
        aa_patch_.restore(patch_read, patch_write);
        aa_result_ = {anti_aim::State::read_error}; return aa_result_;
    }
    const float pitch = settings.mode ? aa_jitter_.step(settings, now) : sample.pitch;
    if (pitch != aa_result_.pitch) aa_phase_seen_ = false;
    // The dump proves two Vector2 fields but does not identify which one the
    // remote simulation consumes. Keep this path observational until a paired
    // client capture confirms the actual serialized field and receiver use.
    aa_patch_.restore(patch_read, patch_write);
    aa_result_ = {anti_aim::State::observing, pitch, 0};
    return aa_result_;
}

std::string Engine::anti_aim_diagnostics() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    anti_aim::Sample sample{};
    const bool valid = anti_aim::sample(aa_context_, aa_source_, sample, patch_read);
    float model_pitch = 0;
    const bool model_ok = anti_aim::model_pitch(aa_context_, aa_source_, model_pitch, patch_read);
    float wire_pitch = 0, wire_yaw = 0;
    const bool wire_ok = valid && anti_aim::wire_angles(aa_context_, aa_source_, sample,
                                                        wire_pitch, wire_yaw, patch_read);
    char text[768];
    snprintf(text, sizeof(text),
        "requested=%d state=%d source=0x%llX provider=0x%llX input=0x%llX valid=%d pending=%d\n"
        "tick=%u local_pitch=%.2f local_yaw=%.2f movement_valid=%d movement_x=%.2f movement_y=%.2f target=%.2f model_valid=%d model_pitch=%.2f writes=%u confirmed_phases=%u configuration=0x%llX packet_capture=0 network_verified=0\n",
        int(aa_requested_.load()), int(aa_result_.state), (unsigned long long)aa_source_.system,
        (unsigned long long)aa_source_.provider, (unsigned long long)sample.input, int(valid), int(aa_patch_.pending()),
        sample.tick, sample.pitch, sample.yaw, int(wire_ok), wire_pitch, wire_yaw, aa_result_.pitch,
        int(model_ok), model_pitch, aa_writes_, aa_confirmed_,
        (unsigned long long)aa_source_.configuration);
    return text;
}

bool Engine::shot_input_snapshot(ShotInputSnapshot& out) {
    out = {};
    std::unique_lock<std::recursive_mutex> lock(s_engine_mu, std::try_to_lock);
    if (!lock.owns_lock() || g_stop) return false;
    const auto now = GetTickCount64();
    if (!aa_source_ms_ || now < aa_source_ms_ || now - aa_source_ms_ > 200)
        return false;

    anti_aim::Sample before{}, after{};
    if (!anti_aim::sample(aa_context_, aa_source_, before, patch_read))
        return false;
    uint8_t attack_before = 0, attack_after = 0;
    if (!patch_read(aa_context_, before.input + 0x32, &attack_before, 1))
        return false;
    float secondary_pitch = 0.f, secondary_yaw = 0.f;
    const bool secondary_valid = anti_aim::wire_angles(
        aa_context_, aa_source_, before, secondary_pitch, secondary_yaw, patch_read);
    if (!patch_read(aa_context_, before.input + 0x32, &attack_after, 1) ||
        !anti_aim::sample(aa_context_, aa_source_, after, patch_read) ||
        before.input != after.input || before.tick != after.tick ||
        attack_before != attack_after || attack_after > 1)
        return false;

    out.host_ms = now;
    out.source_age_ms = now - aa_source_ms_;
    out.input = before.input;
    out.tick = before.tick;
    out.pitch = before.pitch;
    out.yaw = before.yaw;
    out.secondary_pitch = secondary_pitch;
    out.secondary_yaw = secondary_yaw;
    out.secondary_valid = secondary_valid;
    out.attack = attack_after != 0;
    return true;
}

// Capture both VM and function with the source. No mutable engine cache or
// global VM field is consulted while the renderer performs physical reads.
static bool camera_physical_read(vmm::FN_PGMR3PhysReadExternal function, void* vm,
                                 uint64_t address, void* output, size_t size) {
    if (!function || !vm) return false;
    __try { return function(vm, address, output, size, 0) == 0; }
    __except (1) { return false; }
}

bool Engine::camera_matrix(float out[16]) const {
    if (!out) return false;
    memset(out, 0, sizeof(float) * 16);
    PatchContext context{};
    uint64_t object = 0, generation = 0;
    vmm::FN_PGMR3PhysReadExternal physical_read = nullptr;
    {
        std::lock_guard<std::mutex> lock(camera_matrix_mutex_);
        if (g_stop || !camera_source_ms_ || GetTickCount64() - camera_source_ms_ > 200)
            return false;
        context = camera_source_context_;
        object = camera_source_object_;
        generation = camera_source_generation_;
        physical_read = camera_source_read_;
    }
    if (!object || object != main_camera_object()) return false;
    auto physical = [&](uint64_t address, void* output, size_t size) {
        return camera_physical_read(physical_read, reinterpret_cast<void*>(context.identity),
                                    address, output, size);
    };
    auto read = [&](const PatchContext& source, uint64_t address, void* output, size_t size) {
        return read_camera_guest(source, address, output, size, physical);
    };
    float matrix[16]{};
    if (!read_native_camera_vp(context, object, matrix, read)) return false;
    {
        std::lock_guard<std::mutex> lock(camera_matrix_mutex_);
        if (g_stop || generation != camera_source_generation_ || object != main_camera_object() ||
            !camera_source_ms_ || GetTickCount64() - camera_source_ms_ > 200) return false;
        memcpy(out, matrix, sizeof(matrix));
    }
    return true;
}

bool Engine::recoil_sample(RecoilSample& out) const {
    out = {};
    PatchContext context{};
    RecoilSource source{};
    uint64_t generation = 0;
    vmm::FN_PGMR3PhysReadExternal physical_read = nullptr;
    {
        std::lock_guard<std::mutex> lock(camera_matrix_mutex_);
        if (g_stop || !camera_source_ms_ || GetTickCount64() - camera_source_ms_ > 200) return false;
        context = camera_source_context_;
        source = recoil_source_;
        generation = camera_source_generation_;
        physical_read = camera_source_read_;
    }
    auto physical = [&](uint64_t address, void* output, size_t size) {
        return camera_physical_read(physical_read, reinterpret_cast<void*>(context.identity), address, output, size);
    };
    auto read = [&](const PatchContext& captured, uint64_t address, void* output, size_t size) {
        return read_camera_guest(captured, address, output, size, physical);
    };
    RecoilSample sample{};
    if (!read_recoil_sample(context, source, sample, read)) return false;
    {
        std::lock_guard<std::mutex> lock(camera_matrix_mutex_);
        if (g_stop || generation != camera_source_generation_ || !(source == recoil_source_) ||
            !camera_source_ms_ || GetTickCount64() - camera_source_ms_ > 200) return false;
        sample.sampled_ms = GetTickCount64();
        out = sample;
    }
    return true;
}

void Engine::publish_camera_matrix(const PatchContext& context, const RecoilSource& recoil) {
    const auto object = main_camera_object();
    const auto function = vmm::g_vmm.PhysRead;
    const bool valid = object && patch_context_valid(context);
    std::lock_guard<std::mutex> lock(camera_matrix_mutex_);
    if (!(context == camera_source_context_) || object != camera_source_object_ || function != camera_source_read_)
        ++camera_source_generation_;
    camera_source_context_ = context;
    camera_source_object_ = object;
    camera_source_read_ = function;
    camera_source_ms_ = valid ? GetTickCount64() : 0;
    recoil_source_ = recoil;
}

bool Engine::restore_gameplay() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    const bool bh_ok = bh_air_.restore(patch_read, patch_write);
    const bool aa_ok = aa_patch_.restore(patch_read, patch_write);
    aa_source_ = {}; aa_source_ms_ = 0; aa_jitter_.reset();
    bh_source_ = {}; bh_source_ms_ = 0; bh_motion_.reset();
    bh_target_ = 0; bh_verify_ = false;
    main_camera_object_.store(0);
    const bool nr_ok = nr_patch_.restore(patch_read, patch_write);
    const bool tp_ok = tp_patch_.restore(patch_read, patch_write);
    const bool view_ok = tp_view_.restore(patch_read, patch_write);
    tp_state_.store(!view_ok ? PatchState::restore_pending : tp_patch_.state());
    { std::lock_guard<std::mutex> source_lock(camera_matrix_mutex_); recoil_source_ = {}; }
    publish_camera_state();
    return aa_ok && bh_ok && nr_ok && tp_ok && view_ok;
}

void Engine::discard_exited_process_gameplay() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    // The previous task has left the kernel task list. Its address space can
    // no longer be restored, and its page table may already belong to a new
    // task. Forget only transactions owned by that exited process.
    LOG("[nerest] exited pid=%u mm=0x%llX: discard pending patches bh=%d aa=%d nr=%d tp=%d view=%d",
        game_pid_, (unsigned long long)game_mm_, bh_air_.pending(), aa_patch_.pending(),
        nr_patch_.pending(), tp_patch_.pending(), tp_view_.pending());
    bh_air_ = {};
    aa_patch_ = {};
    nr_patch_ = {};
    tp_patch_ = {};
    tp_view_ = {};
    bh_source_ = {};
    bh_motion_.reset();
    bh_context_ = {};
    bh_source_ms_ = 0;
    bh_target_ = 0;
    bh_verify_ = false;
    aa_source_ = {};
    aa_jitter_.reset();
    aa_context_ = {};
    aa_source_ms_ = 0;
    aa_phase_seen_ = false;
    main_camera_object_.store(0);
    tp_state_.store(PatchState::off);
    publish_camera_state();
    publish_camera_matrix({}, {});
    clear_auto_fire_damage();
}

void Engine::dbg_set_base(uint64_t base) {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    if (restore_gameplay()) libunity_base_ = base;
}

uint64_t Engine::read_game_u64(uint64_t va) {
    uint64_t v = 0;
    read_game_va(ucr3(), va, &v, 8);
    return v;
}
uint32_t Engine::read_game_u32(uint64_t va) {
    uint32_t v = 0;
    read_game_va(ucr3(), va, &v, 4);
    return v;
}
uint16_t Engine::read_game_u16(uint64_t va) {
    uint16_t v = 0;
    read_game_va(ucr3(), va, &v, 2);
    return v;
}
uint8_t Engine::read_game_u8(uint64_t va) {
    uint8_t v = 0;
    read_game_va(ucr3(), va, &v, 1);
    return v;
}
bool Engine::read_game(uint64_t va, void* out, uint32_t len) {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    return read_game_va(ucr3(), va, out, len);
}

void Engine::clear_auto_fire_damage() {
    auto_fire_damage_cache_.clear();
    std::lock_guard<std::mutex> lock(auto_fire_damage_mutex_);
    auto_fire_damage_snapshot_ = {};
}

void Engine::update_auto_fire_damage(std::vector<Player>& players) {
    // The existing reader owns VMM translation/data caches. Never perform
    // these reads from Present, or hold the publication mutex during a read.
    std::lock_guard<std::recursive_mutex> engine_lock(s_engine_mu);
    for (auto& player : players) {
        player.shot_origin = {};
        player.shot_origin_valid = false;
        player.shot_origin_sampled_ms = 0;
    }
    Player* local = nullptr;
    const auto owner = verified_local_owner();
    const bool damage_requested = auto_fire_damage_requested_.load();
    if (!g_stop && (damage_requested || silent_origin_requested_.load()) &&
        ready() && in_match_ && owner) {
        for (auto& player : players) {
            if (!player.local || player.owner != owner || !player.alive ||
                !player.hp || !player.weapon_valid || !player.weapon_id ||
                player.guest_pid != game_pid_) continue;
            if (local) { clear_auto_fire_damage(); return; }
            local = &player;
        }
    }
    if (!local) { clear_auto_fire_damage(); return; }
    const auto sampled_ms = GetTickCount64();
    const PatchContext context{ucr3(), libunity_base_, game_pid_};
    const ShotOriginSource origin_source{local->ake_ptr, local->weapon_part,
        local->weapon_object, local->inst, local->owner, local->weapon_id};
    const auto reference = local->skeleton.has(BodyBone::head)
        ? local->skeleton.position(BodyBone::head)
        : Vector3{local->x, local->y, local->z};
    const auto read = [](const PatchContext& source, uint64_t address,
                         void* output, size_t size) {
        return size <= 0x10000 &&
            read_game_va(source.cr3, address, output, static_cast<uint32_t>(size));
    };
    local->shot_origin_valid = read_shot_origin(context, origin_source, reference,
        local->shot_origin, read, libunity_alt_);
    if (local->shot_origin_valid) local->shot_origin_sampled_ms = sampled_ms;
    if (!damage_requested) { clear_auto_fire_damage(); return; }
    const auto_fire::WeaponIdentity identity{local->guest_pid, local->ake_ptr,
        local->weapon_part, local->weapon_object, local->inst, local->weapon_id};
    const auto_fire::MemoryView memory{this,
        [](void* context, uint64_t address, void* output, uint32_t size) {
            return static_cast<Engine*>(context)->read_game(address, output, size);
        }, libunity_base_, libunity_alt_, game_pid_};
    auto_fire_damage_cache_.refresh(memory, identity, GetTickCount64());
    std::lock_guard<std::mutex> publication_lock(auto_fire_damage_mutex_);
    auto_fire_damage_snapshot_ = auto_fire_damage_cache_.snapshot();
}

std::optional<auto_fire::WeaponDamageProfile> Engine::auto_fire_damage(
    const Player& local, uint64_t now_ms) const {
    if (g_stop || !auto_fire_damage_requested_.load() || !local.local ||
        !local.alive || !local.hp || !local.weapon_valid) return std::nullopt;
    const auto_fire::WeaponIdentity identity{local.guest_pid, local.ake_ptr,
        local.weapon_part, local.weapon_object, local.inst, local.weapon_id};
    std::lock_guard<std::mutex> lock(auto_fire_damage_mutex_);
    return auto_fire::WeaponDamageCache::lookup(auto_fire_damage_snapshot_, identity, now_ms);
}

// ---- VMA: один проход по списку mm (start@0/end@8/next@0x10/flags@0x50 —
//      всё в первых 0x58 байтах, читаем ОДНИМ read_kernel на ноду) ----
struct GameMap { uint64_t begin, end; };
static std::vector<GameMap> g_game_rw_maps;

struct CameraSearchDiagnostic {
    uint64_t actor = 0, root = 0, active = 0, last_tick_ms = 0;
    uint32_t field = 0, tick = 0;
    size_t systems = 0, parts = 0, candidates = 0;
};
static CameraSearchDiagnostic s_camera_search;

// Follow only the local actor's dependency graph. The injected camera in
// gvl/urd remains available even when the old xmt metadata usage is uninitialized.
static uint64_t find_main_camera(const PatchContext& ctx) {
    static PatchContext session{};
    static uint64_t epoch = 0, next_discovery = 0, next_log = 0;
    const uint64_t now = GetTickCount64();
    uint64_t actor = 0;
    { std::lock_guard<std::mutex> lock(g_pl_mu);
      for (const auto& player : g_pl_cache)
          if (player.local && player.alive && player.hp) { actor = player.ake_ptr; break; } }
    if (!(session == ctx) || epoch != g_scan_epoch || s_camera_search.actor != actor) {
        session = ctx; epoch = g_scan_epoch;
        s_camera_search = {}; s_camera_search.actor = actor;
        next_discovery = next_log = 0;
    }
    if (!camera_heap_pointer(actor)) return 0;
    auto live = [&](uint64_t root, uint32_t field, uint64_t controller, MainCameraSample& sample) {
        uint64_t owner = 0, linked = 0;
        return camera_heap_pointer(root) && patch_read(ctx, root + 0x18, &owner, 8) && owner == actor &&
            patch_read(ctx, root + field, &linked, 8) && linked == controller &&
            read_camera_controller(ctx, controller, sample, patch_read);
    };
    MainCameraSample sample{};
    if (s_camera_search.active && live(s_camera_search.root, s_camera_search.field, s_camera_search.active, sample)) {
        if (sample.tick != s_camera_search.tick) {
            s_camera_search.tick = sample.tick; s_camera_search.last_tick_ms = now;
        }
        if (now - s_camera_search.last_tick_ms < 1500) return s_camera_search.active;
    }
    if (now < next_discovery) return 0;
    next_discovery = now + 500;
    uint64_t controller = 0, root = 0;
    uint32_t field = 0;
    bool ambiguous = false;
    s_camera_search.systems = s_camera_search.parts = s_camera_search.candidates = 0;
    visit_camera_graph(ctx, actor, patch_read, [&](const CameraGraphEntry& entry) {
        if (entry.system) ++s_camera_search.systems; else ++s_camera_search.parts;
        if (!entry.field || !camera_heap_pointer(entry.controller)) return;
        MainCameraSample candidate{};
        if (!read_camera_controller(ctx, entry.controller, candidate, patch_read)) return;
        ++s_camera_search.candidates;
        if (controller && controller != entry.controller) { ambiguous = true; return; }
        controller = entry.controller; root = entry.object; field = entry.field; sample = candidate;
    });
    if (!ambiguous && controller) {
        if (controller != s_camera_search.active) {
            s_camera_search.active = controller;
            s_camera_search.tick = sample.tick; s_camera_search.last_tick_ms = now;
            LOG("[camera] actor=0x%llX system=0x%llX+%X controller=0x%llX camera=0x%llX LateTick=%u",
                (unsigned long long)actor, (unsigned long long)root, field,
                (unsigned long long)controller, (unsigned long long)sample.camera, sample.tick);
        } else if (sample.tick != s_camera_search.tick) {
            s_camera_search.tick = sample.tick; s_camera_search.last_tick_ms = now;
        }
        s_camera_search.root = root; s_camera_search.field = field;
        if (now - s_camera_search.last_tick_ms < 1500) return controller;
    } else {
        s_camera_search.active = s_camera_search.root = 0; s_camera_search.field = 0;
    }
    if (now >= next_log) {
        next_log = now + 5000;
        LOG("[camera] graph unresolved actor=0x%llX systems=%zu parts=%zu candidates=%zu ambiguous=%d",
            (unsigned long long)actor, s_camera_search.systems, s_camera_search.parts,
            s_camera_search.candidates, ambiguous);
    }
    return 0;
}

static std::string main_camera_diagnostic() {
    auto& engine = g_engine;
    const PatchContext ctx{engine.dbg_ucr3(), engine.libunity_base(), reinterpret_cast<uint64_t>(vmm::g_vmm.pVM)};
    const auto players = cached_players();
    uint64_t actor = 0;
    bool local_alive = false;
    for (const auto& player : players) if (player.local) {
        actor = player.ake_ptr; local_alive = player.alive && player.hp > 0;
        if (local_alive) break;
    }
    uint64_t systems = 0, parts = 0;
    patch_read(ctx, actor + 0x20, &systems, 8); patch_read(ctx, actor + 0x28, &parts, 8);
    char text[1024];
    snprintf(text, sizeof(text),
        "requested=%d ready=%d in_match=%d local_alive=%d stop=%ld state=%d distance=%d\n"
        "actor=0x%llX systems=0x%llX parts=0x%llX active=0x%llX camera=0x%llX root=0x%llX+%X tick=%u age_ms=%llu candidates=%zu\n",
        engine.third_person_requested(), engine.ready(), engine.in_match(), local_alive,
        g_stop, static_cast<int>(engine.third_person_state()), engine.third_person_distance(),
        (unsigned long long)actor, (unsigned long long)systems, (unsigned long long)parts,
        (unsigned long long)s_camera_search.active, (unsigned long long)engine.main_camera_object(),
        (unsigned long long)s_camera_search.root, s_camera_search.field, s_camera_search.tick,
        (unsigned long long)(GetTickCount64() - s_camera_search.last_tick_ms), s_camera_search.candidates);
    std::string output = text;
    std::array<ThirdPersonViewTarget, 2> view_targets{};
    const bool view_valid = resolve_third_person_view(ctx, actor, view_targets, patch_read);
    uint64_t body = 0, animation = 0;
    uint8_t body_mode = 0xFF, body_visible = 0xFF, animation_first = 0xFF;
    if (view_valid) {
        patch_read(ctx, view_targets[0].model + 0x38, &body, 8);
        patch_read(ctx, view_targets[1].object + 0xA0, &animation, 8);
        if (camera_heap_pointer(body)) {
            patch_read(ctx, body + 0x10, &body_mode, 1);
            patch_read(ctx, body + 0x64, &body_visible, 1);
        }
        if (camera_heap_pointer(animation)) patch_read(ctx, animation + 0x9C, &animation_first, 1);
    }
    snprintf(text, sizeof(text),
        "body_view_valid=%d render_mode=%u animation_mode=%u body_mode=%u body_visible=%u animation_first_person=%u\n",
        view_valid, view_targets[0].mode, view_targets[1].mode, body_mode, body_visible, animation_first);
    output += text;
    visit_camera_graph(ctx, actor, patch_read, [&](const CameraGraphEntry& entry) {
        snprintf(text, sizeof(text), "%s object=0x%llX klass=0x%llX name=%s owner=0x%llX field=%X controller=0x%llX\n",
            entry.system ? "system" : "part", (unsigned long long)entry.object,
            (unsigned long long)entry.klass, entry.name, (unsigned long long)entry.owner,
            entry.field, (unsigned long long)entry.controller);
        output += text;
        if (!entry.field || !camera_heap_pointer(entry.controller)) return;
        MainCameraSample sample{};
        const bool valid = read_camera_controller(ctx, entry.controller, sample, patch_read, false);
        const bool offset_valid = read_main_camera(ctx, entry.controller, sample, patch_read, false);
        uint64_t method = 0, setter = 0, source = 0, name = 0, native = 0;
        char class_name[40]{};
        if (camera_heap_pointer(sample.klass)) {
            patch_read(ctx, sample.klass + 0x260, &method, 8); patch_read(ctx, sample.klass + 0x290, &setter, 8);
            if (patch_read(ctx, sample.klass + CLASS_NAME, &name, 8) && name >= 0x100000000ULL)
                patch_read(ctx, name, class_name, sizeof(class_name) - 1);
        }
        patch_read(ctx, entry.controller + 0x10, &source, 8);
        if (camera_heap_pointer(sample.camera)) patch_read(ctx, sample.camera + 0x10, &native, 8);
        snprintf(text, sizeof(text),
            "  valid=%d offset_valid=%d class=%s klass=0x%llX syzn=0x%llX setter=0x%llX source=0x%llX transform=0x%llX camera=0x%llX native=0x%llX tick=%u z=%.6f\n",
            valid, offset_valid, class_name, (unsigned long long)sample.klass, (unsigned long long)method,
            (unsigned long long)setter, (unsigned long long)source, (unsigned long long)sample.transform,
            (unsigned long long)sample.camera, (unsigned long long)native, sample.tick, sample.z);
        output += text;
        std::array<float, 32> matrices{};
        if (camera_heap_pointer(native) && patch_read(ctx, native + 0x70, matrices.data(), sizeof(matrices))) {
            for (size_t i = 0; i < 8; ++i) {
                snprintf(text, sizeof(text), "  %s[%zu] %.6f %.6f %.6f %.6f\n", i < 4 ? "view" : "proj", i % 4,
                    matrices[i * 4], matrices[i * 4 + 1], matrices[i * 4 + 2], matrices[i * 4 + 3]);
                output += text;
            }
        }
    });
    return output;
}

// ---- ентити-лист: owner → ник (скорборд-записи вида {String ник, owner@+0x1B}) ----
static uint64_t ucr3_of() { return g_engine.dbg_ucr3(); }
// Формат записи (живой разбор nickpair): поле ника P: [P]=String-объект,
// статы u16@P+0x10..+0x16, owner u8@P+0x1B (слот 1..63), тип u8@P+0x1C=01.
// Копий записи десятки (UI/скорборд/килл-фид) — строим карту ГОЛОСОВАНИЕМ.
static char s_owner_nick[64][24] = {};
static uint64_t s_nickscan_tick = 0;

static bool nick_str_ok(uint64_t sobj, uint32_t len_out[1]) {
    // String-объект: length u32@+0x10, символы UTF-16@+0x14; печатаемые
    uint32_t len = 0;
    if (!read_game_va(ucr3_of(), sobj + 0x10, &len, 4)) return false;
    if (len < 2 || len > 22) return false;
    uint16_t ch[22];
    if (!read_game_va(ucr3_of(), sobj + 0x14, ch, (uint32_t)(len * 2))) return false;
    for (uint32_t i = 0; i < len; i++) {
        uint16_t c = ch[i];
        bool ok = (c >= 0x20 && c <= 0x7E) || (c >= 0x400 && c <= 0x4FF);
        if (!ok) return false;
    }
    len_out[0] = len;
    return true;
}

static void nick_to_utf8(uint64_t sobj, uint32_t len, char out[24]) {
    uint16_t ch[22];
    if (!read_game_va(ucr3_of(), sobj + 0x14, ch, (uint32_t)(len * 2))) { out[0] = 0; return; }
    int o = 0;
    for (uint32_t i = 0; i < len && o < 21; i++) {
        uint16_t c = ch[i];
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) {                       // кириллица → 2 байта UTF-8
            if (o > 19) break;
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else { if (o > 18) break;
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = 0;
}

static bool s_owner_nick_any() {
    for (int i = 0; i < 64; i++) if (s_owner_nick[i][0]) return true;
    return false;
}
static uintptr_t s_nick_refs[768];   // ref-адреса записей (ник-поля) прошлого скана
static int s_nick_nrefs = 0;
// CHAIN B: kgqz@yfq+0x5C свежего снапшота = наш OwnerId (серверная истина,
// штампуется в каждый снапшот; доказано yfq::iihx → TrimmingContext)
static uint8_t s_kgqz_owner = 0;

// ---- АКТЁРЫ v2 (автопоиск): dump-смещения njh в live не совпадают
// (+0x30 пуст). Перебираем ВСЕ поля-указатели njh+0x10..0xF8 и для
// каждого пробуем тракт «ring»: ptr → +0x18 массив снапшотов → снапшот
// → +0x28 массив актёров → {слот byte@+0x13, ник String@+0x18,
// наш owner byte@снапшот+0x5C}. Кто дал ≥2 валидных актёров — тот ring.
static int build_actor_map(uint64_t seed_ake) {
    auto hp64 = [](uint64_t v) { return v >= 0x100000000ULL && v < 0x7FFFFFFFFFFFULL; };
    auto rq64 = [](uint64_t a) { uint64_t v = 0; read_game_va(ucr3_of(), a, &v, 8); return v; };
    auto rq8  = [](uint64_t a) { uint8_t v = 0; read_game_va(ucr3_of(), a, &v, 1); return v; };

    uint64_t njh_i = rq64(seed_ake + 0x18);
    if (!hp64(njh_i)) return 0;

    static uint64_t s_ring_field = 0;   // найденное поле (кэш между тиками)
    uint64_t fields[32];
    int nf = 0;
    if (s_ring_field) fields[nf++] = s_ring_field;
    for (uint64_t off = 0x10; off <= 0xF8 && nf < 32; off += 8) {
        if (off == s_ring_field) continue;
        uint64_t v = rq64(njh_i + off);
        if (hp64(v)) fields[nf++] = v;
    }

    for (int fi = 0; fi < nf; fi++) {
        // ptr → массив снапшотов (обёртка obn: +0x18 → il2cpp array)
        uint64_t wrap = fields[fi];
        uint64_t yarr = rq64(wrap + 0x18);
        if (!hp64(yarr)) continue;
        uint64_t ylen = rq64(yarr + ARRAY_LEN);
        if (ylen < 4 || ylen > 400) continue;
        static uint64_t ys[256];
        int ny = 0;
        for (uint64_t i = 0; i < ylen && ny < 256; i++) {
            uint64_t y = rq64(yarr + ARRAY_DATA + i * 8);
            if (hp64(y)) ys[ny++] = y;
        }
        // с конца (свежие) ищем снапшот с непустым массивом актёров
        for (int k = ny - 1; k >= 0 && k >= ny - 40; k--) {
            uint64_t pohw = rq64(ys[k] + 0x28);
            if (!hp64(pohw)) continue;
            uint64_t ap = rq64(pohw + 0x10);
            if (!hp64(ap)) continue;
            uint64_t aln = rq64(ap + ARRAY_LEN);
            if (aln < 1 || aln > 40) continue;
            int got = 0;
            for (uint64_t i = 0; i < aln; i++) {
                uint64_t e = rq64(ap + ARRAY_DATA + i * 8);
                if (!hp64(e)) continue;
                uint8_t slot = rq8(e + 0x13);
                if (slot < 1 || slot > 63) continue;
                uint64_t np = rq64(e + 0x18);
                if (!hp64(np)) continue;
                uint32_t len = 0;
                if (!nick_str_ok(np, &len)) continue;
                nick_to_utf8(np, len, s_owner_nick[slot]);
                got++;
            }
            if (got >= 2) {
                s_ring_field = fields[fi] ? 0 : 0;   // поле не сохранить (адрес
                // может смениться) — но сам факт: обёртка найдена, запомним офсет
                // CHAIN B: байт владельца в этом же снапшоте
                uint8_t kg = rq8(ys[k] + 0x5C);
                if (kg >= 1 && kg <= 63) {
                    if (kg != s_kgqz_owner)
                        LOG("[nerest] my_owner=%u (CHAIN B: kgqz снапшота)", kg);
                    s_kgqz_owner = kg;
                }
                LOG("[nerest] АКТЁРЫ-v2: слотов %d (снапшот %d/%d)", got, k, ny);
                return got;
            }
        }
    }
    return 0;
}

// ---- RADAR-HACK: Dictionary<int, ifw.LastSeenInfo> — источник данных
// игрового радара. Entry .NET (stride 32): [0 hcode==key][4 next]
// [8 key=actorId][12 float ClientTime][16..27 Vector3][28 byte Team].
// Идея: обновлять записи ВРАГОВ (time = время из живой записи тиммейта,
// pos = текущая позиция врага) — радар считает врага «только что
// засвеченным» и рисует его всегда, актуальной позицией.
static uint64_t s_ls_entries = 0;      // адрес entries-массива
static uint32_t s_ls_len = 0;          // длина массива
static uint64_t s_ls_found_tick = 0;

struct LsEntry { int32_t hcode, next, key; float time; float x, y, z; uint8_t team, p1, p2, p3; };

static bool ls_entry_valid(const LsEntry* e, float* tmax) {
    if (e->hcode != e->key) return false;
    if (e->key < 1 || e->key > 63) return false;
    if (!(e->time > 10.f && e->time < 1e7f)) return false;
    if (fabsf(e->x) > 500.f || fabsf(e->y) > 500.f || fabsf(e->z) > 500.f) return false;
    if (e->team != 1 && e->team != 2) return false;
    if (e->time > *tmax) *tmax = e->time;
    return true;
}

// скан: ≥3 валидных entry подряд с шагом 32 = нашли массив
static void lastseen_scan() {
    if (s_ls_entries && g_dbg_ticks - s_ls_found_tick < 300) return;   // жив ~10с
    static uint64_t s_buf[0x8000];   // 256KB на блок
    for (auto& map : g_game_rw_maps) {
        for (uint64_t a = map.begin; a + 0x40000 <= map.end; a += 0x40000) {
            uint64_t n = 0x40000;
            if (!read_game_va(ucr3_of(), a, s_buf, (uint32_t)n)) continue;
            const uint8_t* b = (const uint8_t*)s_buf;
            for (uint64_t o = 0; o + 96 <= n; o += 8) {   // 8-байт шаг: entry может быть с любым выравниванием 4
                const LsEntry* e0 = (const LsEntry*)(b + o);
                float tmax = 0.f;
                if (!ls_entry_valid(e0, &tmax)) continue;
                const LsEntry* e1 = (const LsEntry*)(b + o + 32);
                if (!ls_entry_valid(e1, &tmax)) continue;
                const LsEntry* e2 = (const LsEntry*)(b + o + 64);
                if (!ls_entry_valid(e2, &tmax)) continue;
                // длина массива: il2cpp array len@-8 от data; data==a+o
                uint32_t alen = 0;
                read_game_va(ucr3_of(), a + o - 8, &alen, 4);
                s_ls_entries = a + o;
                s_ls_len = alen > 0 && alen < 512 ? alen : 64;
                s_ls_found_tick = g_dbg_ticks;
                LOG("[radar] LastSeen-словарь: entries@0x%llX len=%u [k%d t=%.1f | k%d t=%.1f | k%d t=%.1f]",
                    (unsigned long long)s_ls_entries, s_ls_len,
                    e0->key, e0->time, e1->key, e1->time, e2->key, e2->time);
                return;
            }
        }
    }
}

// writer: обновить записи врагов. Время — из САМОЙ СВЕЖЕЙ записи (тиммейты
// обновляются игрой каждый кадр, их time и есть «сейчас»)
static void lastseen_update(const std::vector<Player>& players, uint32_t my_team) {
    if (!s_ls_entries) return;
    static LsEntry ents[64];
    uint32_t n = s_ls_len < 64 ? s_ls_len : 64;
    if (!read_game_va(ucr3_of(), s_ls_entries, ents, n * 32)) return;
    float now = 0.f;
    for (uint32_t i = 0; i < n; i++)
        if (ents[i].hcode == ents[i].key && ents[i].time > now) now = ents[i].time;
    if (now < 10.f) return;
    int upd = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (ents[i].hcode != ents[i].key) continue;
        const Player* pl = nullptr;
        for (auto& p : players)
            if (p.owner == (uint32_t)ents[i].key && p.hp > 0) { pl = &p; break; }
        if (!pl) continue;
        if (pl->team == my_team) continue;              // своих не трогаем
        LsEntry ne = ents[i];
        ne.time = now;                                   // «только что видел»
        ne.x = pl->x; ne.y = pl->y; ne.z = pl->z;        // актуальная позиция
        if (ne.x == ents[i].x && ne.y == ents[i].y && ne.z == ents[i].z &&
            now - ents[i].time < 0.25f) continue;        // игра сама обновила
        if (write_game_va(ucr3_of(), s_ls_entries + (uint64_t)i * 32, &ne, 32)) upd++;
    }
    static uint64_t s_log = 0;
    if (upd && GetTickCount64() > s_log) {
        s_log = GetTickCount64() + 5000;
        LOG("[radar] обновлено врагов: %d (now=%.1f)", upd, now);
    }
}

static void rebuild_nick_map() {
    s_nick_nrefs = 0;   // заполнится заново при полном проходе
    struct Cand { uint8_t owner; char nick[24]; };
    static Cand cands[4096];
    int nc = 0;
    static uint64_t w[0x20000];
    uint64_t self_str_klass = 0;
    for (auto& map : g_game_rw_maps) {
        if (nc >= 4096) break;
        for (uint64_t a = map.begin; a + 8 <= map.end && nc < 4096; a += 0x100000) {
            uint64_t n = std::min<uint64_t>(0x100000, map.end - a) & ~7ULL;
            if (n > sizeof(w) * 8) n = sizeof(w) * 8;
            if (n < 16) break;
            if (!read_game_va(ucr3_of(), a, w, (uint32_t)n)) continue;
            for (uint64_t i = 0; i < n / 8 && nc < 4096; i++) {
                uint64_t sobj = w[i];
                if (sobj < 0x100000000ULL || sobj >= 0x7FFFFFFFFFFFULL) continue;
                uint64_t P = a + i * 8;   // поле ника внутри записи
                // owner/тип: u8@P+0x1B в 1..63, u8@P+0x1C==1, u16@P+0x10<500
                uint8_t owner = 0, typ = 0;
                uint16_t st0 = 0;
                if (!read_game_va(ucr3_of(), P + 0x1B, &owner, 1)) continue;
                if (!read_game_va(ucr3_of(), P + 0x1C, &typ, 1)) continue;
                if (owner < 1 || owner > 63 || typ != 1) continue;
                if (!read_game_va(ucr3_of(), P + 0x10, &st0, 2)) continue;
                if (st0 > 500) continue;
                uint32_t len = 0;
                if (!nick_str_ok(sobj, &len)) continue;
                if (self_str_klass == 0)
                    self_str_klass = g_engine.read_game_u64(sobj);   // klass String (для лога)
                Cand& c = cands[nc++];
                c.owner = owner;
                nick_to_utf8(sobj, len, c.nick);
                if (s_nick_nrefs < 768) s_nick_refs[s_nick_nrefs++] = P;
            }
            if (((a - map.begin) & 0xFFFFF) == 0) Sleep(0);
        }
    }
    // голосование: (owner, ник) с максимумом повторов
    static char best_nick[64][24] = {};
    static int best_votes[64];
    for (int i = 0; i < 64; i++) { best_votes[i] = 0; best_nick[i][0] = 0; }
    for (int i = 0; i < nc; i++) {
        int v = 1;
        for (int j = i + 1; j < nc; j++)
            if (cands[j].owner == cands[i].owner &&
                !strncmp(cands[j].nick, cands[i].nick, 24)) v++;
        if (v > best_votes[cands[i].owner]) {
            best_votes[cands[i].owner] = v;
            strncpy_s(best_nick[cands[i].owner], cands[i].nick, _TRUNCATE);
        }
    }
    int got = 0;
    for (int i = 0; i < 64; i++) {
        if (best_votes[i] >= 2) { strncpy_s(s_owner_nick[i], best_nick[i], _TRUNCATE); got++; }
        else if (best_votes[i] == 1 && !s_owner_nick[i][0]) {
            strncpy_s(s_owner_nick[i], best_nick[i], _TRUNCATE); got++;   // единственный кандидат лучше пустоты
        }
        else if (best_votes[i] == 0) s_owner_nick[i][0] = 0;
    }
    LOG("[nerest] ентити-лист: кандидатов %d, слотов с никами %d (strKlass=0x%llX)",
        nc, got, (unsigned long long)self_str_klass);
}

// быстрый контур: перечитать уже известные записи ников (без скана кучи).
// Возврат: сколько записей ещё валидно; 0 = кэш умер (нужен полный скан)
static int reread_nick_map() {
    struct Cand { uint8_t owner; char nick[24]; };
    static Cand cands[768];
    int nc = 0;
    for (int i = 0; i < s_nick_nrefs; i++) {
        uint64_t P = s_nick_refs[i];
        uint64_t sobj = 0;
        if (!read_game_va(ucr3_of(), P, &sobj, 8)) continue;
        if (sobj < 0x100000000ULL || sobj >= 0x7FFFFFFFFFFFULL) continue;
        uint8_t owner = 0, typ = 0;
        if (!read_game_va(ucr3_of(), P + 0x1B, &owner, 1)) continue;
        if (!read_game_va(ucr3_of(), P + 0x1C, &typ, 1)) continue;
        if (owner < 1 || owner > 63 || typ != 1) continue;
        uint32_t len = 0;
        if (!nick_str_ok(sobj, &len)) continue;
        Cand& c = cands[nc++];
        c.owner = owner;
        nick_to_utf8(sobj, len, c.nick);
        if (nc >= 768) break;
    }
    if (nc < 2) return 0;   // кэш мёртв
    static char best_nick[64][24] = {};
    static int best_votes[64];
    for (int i = 0; i < 64; i++) { best_votes[i] = 0; best_nick[i][0] = 0; }
    for (int i = 0; i < nc; i++) {
        int v = 1;
        for (int j = i + 1; j < nc; j++)
            if (cands[j].owner == cands[i].owner &&
                !strncmp(cands[j].nick, cands[i].nick, 24)) v++;
        if (v > best_votes[cands[i].owner]) {
            best_votes[cands[i].owner] = v;
            strncpy_s(best_nick[cands[i].owner], cands[i].nick, _TRUNCATE);
        }
    }
    int got = 0;
    for (int i = 0; i < 64; i++) {
        if (best_votes[i] >= 2) { strncpy_s(s_owner_nick[i], best_nick[i], _TRUNCATE); got++; }
        else if (best_votes[i] == 1 && !s_owner_nick[i][0]) {
            strncpy_s(s_owner_nick[i], best_nick[i], _TRUNCATE); got++;
        }
        else if (best_votes[i] == 0) s_owner_nick[i][0] = 0;
    }
    return got;
}

const char* owner_nick(uint8_t owner) {
    return owner < 64 ? s_owner_nick[owner] : "";
}

void Engine::set_local_nick(const char* n) {
    if (!n || !n[0]) return;
    strncpy_s(local_nick_, n, _TRUNCATE);
    known_owner_ = 0;
    s_nickscan_tick = 0;   // немедленный пересбор карты — ищем этот ник
    LOG("[nerest] local_nick=\"%s\" (identity по нику)", local_nick_);
}

void Engine::force_nick_scan() { s_nickscan_tick = 0; }

int Engine::nick_slots() {
    int n = 0;
    for (int i = 0; i < 64; i++) if (s_owner_nick[i][0]) n++;
    return n;
}

struct VmaNode { uint64_t start, end; uint32_t flags; };

static bool walk_vmas(uint64_t mm, std::vector<VmaNode>& out) {
    out.clear();
    for (uint64_t mmap_off = MM_MMAP; mmap_off <= 0xA0; mmap_off += 8) {
        uint64_t vma;
        if (!read_kernel(mm + mmap_off, &vma, 8) || !vma) continue;
        uint64_t last_start = 0;
        int nodes = 0;
        while (vma && nodes < 16000) {
            uint8_t nb[0x58];   // start/end/next/flags одним куском
            if (!read_kernel(vma, nb, sizeof(nb))) break;
            uint64_t start, end, next;
            uint32_t flags;
            memcpy(&start, nb + VMA_START, 8);
            memcpy(&end,   nb + VMA_END, 8);
            memcpy(&next,  nb + VMA_NEXT, 8);
            memcpy(&flags, nb + VMA_FLAGS, 4);
            // список VMA отсортирован по startу — мусорный next = конец
            if (end <= start || start < last_start) break;
            last_start = start;
            out.push_back({start, end, flags});
            vma = next;
            nodes++;
            if ((nodes & 511) == 0) Sleep(0);   // не залипаем на PGM-lock
        }
        if (!out.empty()) return true;   // этот mmap_off дал живую цепочку
    }
    return false;
}

// ---- ЖИВАЯ КОНСОЛЬ: \\.\pipe\so2dbg (клиент: python/dbg_client.py) ----
// read/kread/scan/sig/klasses/base/setbase/vma/mm/state — интерактивный
// анализ памяти гостя без пересборки и переинжекта.
static bool is_heap_ptr(uint64_t p) {
    return p >= 0x100000000ULL && p < 0x7FFFFFFFFFFFULL;
}

bool Engine::dbg_read(uint64_t va, void* out, uint32_t len) {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    return read_game_va(ucr3(), va, out, len);
}

std::string Engine::attach_diagnostics() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    std::string out;
    char b[256];

    const bool vmm_ready = vmm::g_vmm.ready() && vmm::g_vmm.PhysRead &&
                           vmm::g_vmm.PhysWrite && vmm::g_vmm.pVM;
    snprintf(b, sizeof(b),
        "attach vmm=%d pvm=%p vcpu=%p host_cr3=0x%llX pid=%u mm=0x%llX "
        "game_cr3=0x%llX user_cr3=0x%llX\n",
        vmm_ready ? 1 : 0, vmm::g_vmm.pVM, vmm::g_vmm.pVCpu,
        (unsigned long long)vmm::g_vmm.cr3, game_pid_,
        (unsigned long long)game_mm_, (unsigned long long)game_cr3_,
        (unsigned long long)ucr3());
    out += b;
    if (!vmm_ready) {
        out += "attach FAIL: BstkVMM PhysRead/PhysWrite или pVM не готовы\n";
        return out;
    }
    if (!game_mm_ || !ucr3()) {
        out += "attach FAIL: процесс игры ещё не выбран (запусти attachdiag после старта)\n";
        return out;
    }

    std::vector<VmaNode> nodes;
    if (!walk_vmas(game_mm_, nodes)) {
        out += "vma FAIL: mm/VMA list не читается через kernel CR3\n";
        return out;
    }
    size_t rw = 0, exec = 0, rw_exec = 0;
    const VmaNode* probe_map = nullptr;
    uint64_t probe_va = 0, pa = 0;
    uint8_t before[16] = {};
    bool read_before = false;
    for (const auto& n : nodes) {
        if (n.end <= n.start || n.end - n.start < 0x1000) continue;
        const bool writable = (n.flags & 0x2) != 0;
        const bool executable = (n.flags & 0x4) != 0;
        if (writable) {
            ++rw;
            // The first RW VMA can be a lazy, not-yet-populated reservation
            // (e.g. 0x10000). Find a resident page before testing PhysWrite.
            if (!probe_map && n.start >= 0x100000000ULL &&
                n.start < 0x7FFFFFFFFFFFULL) {
                const uint64_t candidate = (n.start + 0xFFFULL) & ~0xFFFULL;
                const uint64_t candidate_pa = va_to_pa(ucr3(), candidate);
                uint8_t sample[16] = {};
                if (candidate_pa && read_game_va(ucr3(), candidate,
                                                 sample, sizeof(sample))) {
                    probe_map = &n;
                    probe_va = candidate;
                    pa = candidate_pa;
                    memcpy(before, sample, sizeof(before));
                    read_before = true;
                }
            }
        }
        if (executable) ++exec;
        if (writable && executable) ++rw_exec;
    }
    snprintf(b, sizeof(b), "vma nodes=%zu rw=%zu exec=%zu rwx=%zu\n",
             nodes.size(), rw, exec, rw_exec);
    out += b;
    if (!probe_map) {
        out += "probe FAIL: writable VMA не найдена\n";
        return out;
    }

    // Read/write/read of the same bytes. This proves the VMM write path while
    // leaving guest state unchanged; it is deliberately not an arbitrary patch.
    uint8_t after[16] = {};
    const bool write_same = read_before && write_game_va(ucr3(), probe_va, before, sizeof(before));
    const bool read_after = write_same && read_game_va(ucr3(), probe_va, after, sizeof(after));
    const bool equal = read_before && read_after && memcmp(before, after, sizeof(before)) == 0;
    snprintf(b, sizeof(b),
        "probe va=0x%llX pa=0x%llX map=0x%llX-0x%llX flags=0x%X "
        "read_before=%d write_same=%d read_after=%d unchanged=%d\n",
        (unsigned long long)probe_va, (unsigned long long)pa,
        (unsigned long long)probe_map->start, (unsigned long long)probe_map->end,
        probe_map->flags, read_before ? 1 : 0, write_same ? 1 : 0,
        read_after ? 1 : 0, equal ? 1 : 0);
    out += b;
    out += (read_before && write_same && read_after && equal)
        ? "attach PASS: normal process через host VMM, NativeBridge не затронут\n"
        : "attach FAIL: guest VA/PA read-write verification не прошла\n";
    return out;
}

static std::string dbg_hexdump(uint64_t va, const uint8_t* b, uint32_t n) {
    std::string s;
    char lb[96];
    for (uint32_t i = 0; i < n; i += 16) {
        int off = snprintf(lb, sizeof(lb), "%012llX ", (unsigned long long)(va + i));
        for (uint32_t j = 0; j < 16 && i + j < n; j++)
            off += snprintf(lb + off, sizeof(lb) - off, "%02X ", b[i + j]);
        s += lb; s += "\n";
    }
    return s;
}

static std::string dbg_exec(const char* cmdline) {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    std::string out;
    char cmd[64] = {};
    sscanf(cmdline, "%63s", cmd);
    auto& E = g_engine;

    if (!strcmp(cmd, "help") || !*cmd) {
        out = "state | attachdiag | ents | nicks | nick TEXT | nickrefs TEXT | nickpair НИК1 НИК2 | "
              "klass 0xOBJ | base | setbase 0x.. | klasses | read 0xVA [len] | "
              "kread 0xVA [len] | scan 0xVAL [maxMB] | sig TEXT | vma | mm | gen | nr 0/1 | tp 0/1 [meters] | tpdiag | bhdiag | aadiag | skel 0/1\n";
    } else if (!strcmp(cmd, "bhdiag")) {
        out = E.bunnyhop_diagnostics();
    } else if (!strcmp(cmd, "aadiag")) {
        out = E.anti_aim_diagnostics();
    } else if (!strcmp(cmd, "attachdiag")) {
        out = E.attach_diagnostics();
    } else if (!strcmp(cmd, "render")) {
        int mode=-1;
        if (sscanf(cmdline,"%*s %d",&mode)==1 && mode>=0 && mode<=3) {
            render_debug_request(mode);
            out="queued: 0=off 1=chams 2=visibility 3=both\n";
        } else out="usage: render 0..3\n";
    } else if (!strcmp(cmd, "state")) {
        char b[320];
        snprintf(b, sizeof(b),
                 "stop=%d pid=%u base=0x%llX alt=0x%llX cr3_pgd=0x%llX cr3_user=0x%llX\n"
                 "state=%s in_match=%d\n",
                 g_stop, E.game_pid(), (unsigned long long)E.libunity_base(),
                 (unsigned long long)E.dbg_alt(), (unsigned long long)E.dbg_cr3(),
                 (unsigned long long)E.dbg_ucr3(), E.state(), (int)E.in_match());
        out = b;
        snprintf(b, sizeof(b), "ticks=%llu scan_mb=%llu (ep %llu)\n",
                 (unsigned long long)g_dbg_ticks,
                 (unsigned long long)g_dbg_scan_mb,
                 (unsigned long long)g_dbg_scan_epoch);
        out += b;
        snprintf(b, sizeof(b), "engine sees: njh1=0x%llX ake1=0x%llX gat=0x%llX\n",
                 (unsigned long long)g_dbg_njh1, (unsigned long long)g_dbg_ake1,
                 (unsigned long long)g_dbg_gat);
        out += b;
        snprintf(b, sizeof(b), "stage=%llu rw_maps=%zu\n",
                 (unsigned long long)g_dbg_stage, g_game_rw_maps.size());
        out += b;
        snprintf(b, sizeof(b), "anchors: s_njh=0x%llX s_gat=0x%llX arr=0x%llX len=%llu\n",
                 (unsigned long long)g_dbg_s_njh, (unsigned long long)g_dbg_s_gat,
                 (unsigned long long)g_dbg_arr, (unsigned long long)g_dbg_len);
        out += b;
        char b2[96];
        snprintf(b2, sizeof(b2), "procs=%zu cur=%zu auto=%d\n",
                 g_procs.size(), g_cur_proc, (int)g_auto_switch);
        out += b2;
        for (size_t i = 0; i < g_procs.size(); i++) {
            snprintf(b2, sizeof(b2), "  proc[%zu] pid=%u\n", i, g_procs[i].pid);
            out += b2;
        }
    } else if (!strcmp(cmd, "nicks")) {
        s_nickscan_tick = 0;   // форс-пересбор на следующем тике движка
        char b[96];
        snprintf(b, sizeof(b), "карта owner→ник (пересбор запущен):\n");
        out = b;
        for (int i = 0; i < 64; i++)
            if (s_owner_nick[i][0]) {
                snprintf(b, sizeof(b), "  owner=%-3d %s\n", i, s_owner_nick[i]);
                out += b;
            }
    } else if (!strcmp(cmd, "skel")) {
        int requested = -1;
        sscanf(cmdline, "%*s %d", &requested);
        if (requested == 0 || requested == 1) E.set_skeleton(requested == 1);
        char b[640];
        snprintf(b, sizeof(b), "skeleton requested=%d\n", E.skeleton_requested()); out = b;
        for (const auto& player : cached_players()) {
            const auto head = player.skeleton.position(BodyBone::head);
            const auto hips = player.skeleton.position(BodyBone::hips);
            const auto& diag = player.skeleton_diagnostics;
            snprintf(b, sizeof(b),
                "owner=%u alive=%d mask=0x%05X stage=%s root_ok=%d joints=%u age_ms=%llu\n"
                "  head=(%.2f,%.2f,%.2f) hips=(%.2f,%.2f,%.2f) actor=0x%llX\n"
                "  model=0x%llX bindings=0x%llX dictionary=0x%llX entries=%d mapped=0x%05X valid=0x%05X\n",
                player.owner, player.alive, player.skeleton.mask, skeleton_read_stage_name(diag.stage),
                player.skeleton_root_valid, diag.valid_joint_count,
                static_cast<unsigned long long>(player.sampled_ms ? GetTickCount64() - player.sampled_ms : 0),
                head.x, head.y, head.z, hips.x, hips.y, hips.z,
                static_cast<unsigned long long>(player.ake_ptr), static_cast<unsigned long long>(diag.model),
                static_cast<unsigned long long>(diag.bindings), static_cast<unsigned long long>(diag.dictionary),
                diag.entry_count, diag.mapped_mask, diag.valid_mask);
            out += b;
        }
    } else if (!strcmp(cmd, "tp")) {
        int value = -1, distance = E.third_person_distance();
        sscanf(cmdline, "%*s %d %d", &value, &distance);
        E.set_third_person_distance(distance);
        if (value == 0 || value == 1) E.set_third_person(value == 1);
        char b[192];
        snprintf(b, sizeof(b), "%s requested=%d state=%d%s | tp 0/1 [1..5 meters]\n",
                 "third-person", E.third_person_requested(),
                 static_cast<int>(E.third_person_state()),
                 " (0=off/waiting 1=active 2=restore-pending 3=unsupported 4=error)");
        out = b;
    } else if (!strcmp(cmd, "w8") || !strcmp(cmd, "w32") || !strcmp(cmd, "w64")) {
        // Отладочная запись в память игры: w8 VA HEX / w32 / w64.
        uint64_t va = 0, val = 0;
        sscanf(cmdline, "%*s %llX %llX", &va, &val);
        int bits = cmd[1] == '8' ? 8 : cmd[1] == '3' ? 32 : 64;
        char b[96];
        if (!va) {
            snprintf(b, sizeof(b), "%s 0xVA 0xVAL", cmd);
        } else {
            bool ok = false;
            if (bits == 8)  { uint8_t  v = (uint8_t)val;  ok = write_game_va(E.dbg_ucr3(), va, &v, 1); }
            if (bits == 32) { uint32_t v = (uint32_t)val; ok = write_game_va(E.dbg_ucr3(), va, &v, 4); }
            if (bits == 64) { uint64_t v = val;           ok = write_game_va(E.dbg_ucr3(), va, &v, 8); }
            snprintf(b, sizeof(b), "write %d @0x%llX = 0x%llX : %s", bits,
                     (unsigned long long)va, (unsigned long long)val, ok ? "OK" : "FAIL");
        }
        out = b;
    } else if (!strcmp(cmd, "gen")) {
        char b[96];
        snprintf(b, sizeof(b), "my_gen=%llu stop=%d\n",
                 (unsigned long long)s_my_gen, g_stop);
        out = b;
    } else if (!strcmp(cmd, "vp")) {
        // живая VP-матрица + проекция всех игроков в NDC: сверка с экраном
        // (g_vp_live объявлен выше, на уровне so2)
        char b[256];
        uint64_t age = so2::g_vp_live_ms ? GetTickCount64() - so2::g_vp_live_ms : 999999;
        snprintf(b, sizeof(b), "vp age=%llums\n", (unsigned long long)age); out = b;
        const float* m = so2::g_vp_live;
        out += "  m = [";
        for (int i = 0; i < 16; i++) {
            snprintf(b, sizeof(b), "%s%.3f", i ? "," : "", m[i]); out += b;
        }
        out += "]\n";
        auto v = cached_players();
        for (auto& p : v) {
            float w  = m[3]*p.x + m[7]*p.y + m[11]*p.z + m[15];
            float nx = m[0]*p.x + m[4]*p.y + m[8]*p.z + m[12];
            float ny = m[1]*p.x + m[5]*p.y + m[9]*p.z + m[13];
            if (w > 0.05f) {
                snprintf(b, sizeof(b),
                    "  o=%-3u %s w=%6.1f ndc=(%6.3f,%6.3f) pos=(%.1f,%.1f,%.1f)%s\n",
                    (unsigned)p.owner, p.nick[0] ? p.nick : "-", w,
                    nx / w, ny / w, p.x, p.y, p.z, p.local ? " SELF" : "");
            } else {
                snprintf(b, sizeof(b), "  o=%-3u %s ЗА КАМЕРОЙ%s\n",
                    (unsigned)p.owner, p.nick[0] ? p.nick : "-", p.local ? " SELF" : "");
            }
            out += b;
        }
    } else if (!strcmp(cmd, "ents")) {
        // живой дамп кэша сущностей: owner нужен для сверки identity от камеры
        auto v = cached_players();
        char b[176];
        snprintf(b, sizeof(b), "ents=%zu state=%s\n", v.size(), E.state());
        out = b;
        for (auto& p : v) {
            snprintf(b, sizeof(b),
                     "  ake=0x%llX o=%-3u i=%-3u t=%d hp=%-3u pos=(%7.1f,%7.1f,%7.1f) %s%s\n",
                     (unsigned long long)p.ake_ptr, (unsigned)p.owner,
                     (unsigned)p.inst, p.team, (unsigned)p.hp, p.x, p.y, p.z,
                     p.nick[0] ? p.nick : "-", p.local ? "  SELF" : "");
            out += b;
        }
    } else if (!strcmp(cmd, "tasks")) {
        // все задачи гостя с mm — ищем скрытые процессы игры
        uint64_t pos = 0;
        if (!read_kernel(INIT_TASK + TASK_TASKS, &pos, 8)) {
            out = "tasks: read fail\n";
        } else {
            uint64_t head = INIT_TASK + TASK_TASKS;
            int n = 0, shown = 0;
            uint64_t last = 0;
            while (pos != head && n < 1200) {
                uint64_t task = pos - TASK_TASKS;
                if (task == last) break;
                last = task;
                char comm[16] = {};
                if (!read_kernel(task + TASK_COMM, comm, 16)) break;
                comm[15] = 0;
                uint64_t mm = 0;
                read_kernel(task + TASK_MM, &mm, 8);
                if (mm && shown < 80) {
                    int pid = 0;
                    read_kernel(task + TASK_PID, &pid, 4);
                    char b[96];
                    snprintf(b, sizeof(b), "pid=%-6d mm=0x%llX %s\n", pid,
                             (unsigned long long)mm, comm);
                    out += b;
                    shown++;
                }
                if (!read_kernel(pos, &pos, 8)) break;
                n++;
            }
            char b[64];
            snprintf(b, sizeof(b), "total %d tasks\n", n);
            out += b;
        }
    } else if (!strcmp(cmd, "proc")) {
        int idx = -1;
        sscanf(cmdline, "%*s %d", &idx);
        char b[96];
        if (idx >= 0 && (size_t)idx < g_procs.size()) {
            E.apply_proc((size_t)idx);
            if (!E.find_libunity()) E.set_state("libunity не найдена");
            snprintf(b, sizeof(b), "active proc #%d pid=%u\n", idx,
                     g_procs[idx].pid);
        } else {
            snprintf(b, sizeof(b), "proc 0..%zu\n",
                     g_procs.size() ? g_procs.size() - 1 : 0);
        }
        out = b;
    } else if (!strcmp(cmd, "auto")) {
        int v = -1;
        sscanf(cmdline, "%*s %d", &v);
        if (v >= 0) g_auto_switch = v;
        char b[96];
        snprintf(b, sizeof(b), "auto_switch=%d\n", (int)g_auto_switch);
        out = b;
    } else if (!strcmp(cmd, "base")) {
        char b[96];
        snprintf(b, sizeof(b), "base=0x%llX alt=0x%llX\n",
                 (unsigned long long)E.libunity_base(), (unsigned long long)E.dbg_alt());
        out = b;
    } else if (!strcmp(cmd, "setbase")) {
        uint64_t v = 0;
        sscanf(cmdline, "%*s %llX", &v);
        if (v) { E.dbg_set_base(v); }
        char b[96];
        snprintf(b, sizeof(b), "base=0x%llX\n", (unsigned long long)E.libunity_base());
        out = b;
    } else if (!strcmp(cmd, "tpdiag")) {
        out = main_camera_diagnostic();
    } else if (!strcmp(cmd, "klasses")) {
        struct { const char* n; uint64_t off; } slots[] = {
            {"ake", TI_AKE}, {"gat", TI_GAT}, {"njh", TI_NJH},
            {"ylw", TI_YLW}, {"localid", TI_LOCALID},
            {"ktable_static", IL2CPP_KLASS_TABLE},
        };
        uint64_t bases[2] = { E.libunity_base(), E.dbg_alt() };
        for (int bi = 0; bi < 2; bi++) {
            if (!bases[bi]) continue;
            char b[160];
            snprintf(b, sizeof(b), "base[%d]=0x%llX:\n", bi, (unsigned long long)bases[bi]);
            out += b;
            for (auto& sl : slots) {
                uint64_t v = 0;
                bool ok = E.dbg_read(bases[bi] + sl.off, &v, 8);
                snprintf(b, sizeof(b), "  %-14s +0x%llX = 0x%016llX %s%s\n", sl.n,
                         (unsigned long long)sl.off, (unsigned long long)v,
                         ok ? "" : "(read-fail) ",
                         is_heap_ptr(v) ? "[HEAP-ЖИВОЙ]" : "");
                out += b;
            }
        }
    } else if (!strcmp(cmd, "read") || !strcmp(cmd, "kread")) {
        uint64_t va = 0; uint32_t len = 64;
        sscanf(cmdline, "%*s %llX %u", &va, &len);
        if (len > 4096) len = 4096;
        static uint8_t buf[4096];
        bool ok = (cmd[0] == 'r') ? E.dbg_read(va, buf, len)
                                  : read_kernel(va, buf, len);
        out = ok ? dbg_hexdump(va, buf, len) : std::string("read FAIL\n");
    } else if (!strcmp(cmd, "scan")) {
        uint64_t val = 0; uint64_t maxmb = 512;
        sscanf(cmdline, "%*s %llX %llu", &val, &maxmb);
        // сканим ВСЕ ноды процесса (не только RW): копии образа лежат и в R--
        static std::vector<GameMap> allmaps;
        allmaps.clear();
        {
            std::vector<VmaNode> vn;
            if (walk_vmas(E.dbg_mm(), vn))
                for (auto& n : vn)
                    if (n.end > n.start && n.end - n.start >= 0x1000 &&
                        n.end - n.start <= 0x80000000)
                        allmaps.push_back({n.start, n.end});
        }
        char b[96];
        snprintf(b, sizeof(b), "scan 0x%llX (до %lluMB, нод %zu):\n",
                 (unsigned long long)val, (unsigned long long)maxmb,
                 allmaps.size());
        out = b;
        int found = 0;
        uint64_t done = 0;
        for (auto& map : allmaps) {
            if (found >= 16 || done >= maxmb) break;
            for (uint64_t addr = map.begin; addr + 8 <= map.end && found < 16;
                 addr += 0x100000) {
                uint64_t n = std::min<uint64_t>(0x100000, map.end - addr) & ~7ULL;
                static uint64_t words[0x20000];
                if (n > sizeof(words) * 8) n = sizeof(words) * 8;
                if (n < 16) break;
                if (!read_game_va(E.dbg_ucr3(), addr, words, (uint32_t)n)) continue;
                done += n >> 20;
                for (uint64_t i = 0; i < n / 8 && found < 16; i++)
                    if (words[i] == val) {
                        snprintf(b, sizeof(b), "  @0x%llX\n",
                                 (unsigned long long)(addr + i * 8));
                        out += b;
                        found++;
                    }
                if ((done & 0xFF) == 0) Sleep(0);
                if (done >= maxmb) break;
            }
        }
        snprintf(b, sizeof(b), "найдено %d (%lluMB просвечено)\n", found,
                 (unsigned long long)done);
        out += b;
    } else if (!strcmp(cmd, "sig")) {
        char needle[80] = {};
        sscanf(cmdline, "%*s %79s", needle);
        size_t nl = strlen(needle);
        if (nl < 3) { out = "sig ТЕКСТ (>=3 симв)\n"; }
        else {
            out = "sig \"";
            out += needle;
            out += "\":\n";
            static uint8_t buf[0x20000];
            const uint64_t cs = sizeof(buf);
            int found = 0;
            uint64_t done = 0;
            static std::vector<GameMap> allmaps2;
            allmaps2.clear();
            {
                std::vector<VmaNode> vn2;
                if (walk_vmas(E.dbg_mm(), vn2))
                    for (auto& n : vn2)
                        if (n.end > n.start && n.end - n.start >= 0x1000 &&
                            n.end - n.start <= 0x80000000)
                            allmaps2.push_back({n.start, n.end});
            }
            for (auto& map : allmaps2) {
                if (found >= 8 || done >= (uint64_t)1024 << 20) break;
                for (uint64_t a = map.begin; a + nl < map.end && found < 8;
                     a += cs - nl) {
                    uint64_t want = std::min<uint64_t>(cs, map.end - a);
                    if (!read_game_va(E.dbg_ucr3(), a, buf, (uint32_t)want)) break;
                    done += want >> 20;
                    for (uint64_t i = 0; i + nl <= want && found < 8; i++) {
                        if (buf[i] != needle[0]) continue;
                        if (!memcmp(buf + i, needle, nl)) {
                            char b[96];
                            snprintf(b, sizeof(b), "  @0x%llX\n",
                                     (unsigned long long)(a + i));
                            out += b;
                            found++;
                            break;
                        }
                    }
                    if ((done & 0x3F) == 0) Sleep(0);
                }
            }
            char b[96];
            snprintf(b, sizeof(b), "найдено %d (%lluMB)\n", found,
                     (unsigned long long)done);
            out += b;
        }
    } else if (!strcmp(cmd, "nick")) {
        // UTF-16LE поиск il2cpp String: chars@obj+0x14, len int32@obj+0x10,
        // klass@obj+0. Ходовой формат всех ников/строк C# в куче гостя.
        char needle[64] = {};
        sscanf(cmdline, "%*s %63s", needle);
        size_t nl = strlen(needle);
        if (nl < 3) { out = "nick ТЕКСТ (>=3 симв)\n"; }
        else {
            uint16_t w[64];
            int nw = MultiByteToWideChar(CP_UTF8, 0, needle, (int)nl,
                                         (LPWSTR)w, 62);   // кириллица из пайпа
            if (nw <= 0) { out = "nick: UTF-8 декод fail\n"; nw = 0; }
            nl = (size_t)nw;
            out = "nick \"";
            out += needle;
            out += "\":\n";
            static uint8_t buf[0x20000];
            const uint64_t cs = sizeof(buf);
            const uint64_t pb = nl * 2;   // паттерн в байтах
            int found = 0;
            uint64_t done = 0;
            static std::vector<GameMap> nmaps;
            nmaps.clear();
            {
                std::vector<VmaNode> vn;
                if (walk_vmas(E.dbg_mm(), vn))
                    for (auto& n : vn)
                        if (n.end > n.start && n.end - n.start >= 0x1000 &&
                            n.end - n.start <= 0x80000000)
                            nmaps.push_back({n.start, n.end});
            }
            for (auto& map : nmaps) {
                if (found >= 24 || done >= (uint64_t)2600 << 20) break;
                for (uint64_t a = map.begin; a + pb < map.end && found < 24;
                     a += cs - pb) {
                    uint64_t want = std::min<uint64_t>(cs, map.end - a);
                    if (!read_game_va(E.dbg_ucr3(), a, buf, (uint32_t)want)) break;
                    done += want >> 20;
                    for (uint64_t i = 0; i + pb <= want && found < 24; i += 2) {
                        if (memcmp(buf + i, w, (size_t)pb)) continue;
                        uint64_t obj = a + i - 0x14;   // начало String-объекта
                        int32_t slen = 0;
                        uint64_t kls = 0;
                        bool hdr = E.dbg_read(obj + 0x10, &slen, 4) &&
                                   E.dbg_read(obj, &kls, 8) &&
                                   slen == (int32_t)nl && is_heap_ptr(kls);
                        char b[144];
                        snprintf(b, sizeof(b),
                                 "  obj=0x%llX len=%d klass=0x%llX %s\n",
                                 (unsigned long long)obj, slen,
                                 (unsigned long long)kls, hdr ? "[STRING-OK]" : "(hdr?)");
                        out += b;
                        found++;
                        if (found >= 24) break;
                    }
                    if ((done & 0x3F) == 0) Sleep(0);
                }
            }
            char b[96];
            snprintf(b, sizeof(b), "найдено %d (%lluMB)\n", found,
                     (unsigned long long)done);
            out += b;
        }
    } else if (!strcmp(cmd, "klass")) {
        // klass 0xОБЪЕКТ — [obj]=Il2CppClass, klass+0x198=char* name
        uint64_t va = 0;
        sscanf(cmdline, "%*s %llX", &va);
        if (!va) { out = "klass 0xОБЪЕКТ\n"; }
        else {
            uint64_t kls = 0;
            if (!E.dbg_read(va, &kls, 8) || !is_heap_ptr(kls)) {
                out = "klass ptr невалиден\n";
            } else {
                uint64_t namep = 0;
                char name[48] = {};
                bool ok = E.dbg_read(kls + CLASS_NAME, &namep, 8) &&
                          is_heap_ptr(namep) && E.dbg_read(namep, name, 40);
                for (int i = 0; i < 40; i++)
                    if (name[i] && (name[i] < 32 || name[i] > 126)) { name[i] = 0; break; }
                name[40] = 0;
                char b[128];
                snprintf(b, sizeof(b), "obj=0x%llX klass=0x%llX name=%s\n",
                         (unsigned long long)va, (unsigned long long)kls,
                         ok && name[0] ? name : "(имя не читается)");
                out = b;
            }
        }
    } else if (!strcmp(cmd, "nickrefs")) {
        // nickrefs TEXT — все String-копии ника + одним проходом все ссылки на них
        // (ref@адрес → какая копия; контекст ref-0x28..+0x28 для разбора контейнера)
        char needle[64] = {};
        sscanf(cmdline, "%*s %63s", needle);
        size_t nl = strlen(needle);
        if (nl < 3) { out = "nickrefs ТЕКСТ (>=3 симв)\n"; }
        else {
            uint16_t w[64];
            int nw = MultiByteToWideChar(CP_UTF8, 0, needle, (int)nl,
                                         (LPWSTR)w, 62);
            if (nw <= 0) { out = "nickrefs: UTF-8 декод fail\n"; nw = 0; }
            nl = (size_t)nw;
            const uint64_t pb = nl * 2;
            static std::vector<GameMap> nmaps;
            nmaps.clear();
            {
                std::vector<VmaNode> vn;
                if (walk_vmas(E.dbg_mm(), vn))
                    for (auto& n : vn)
                        if (n.end > n.start && n.end - n.start >= 0x1000 &&
                            n.end - n.start <= 0x80000000)
                            nmaps.push_back({n.start, n.end});
            }
            // фаза 1: собрать копии String
            static uint64_t strs[96];
            int nstr = 0;
            {
                static uint8_t buf[0x20000];
                const uint64_t cs = sizeof(buf);
                for (auto& map : nmaps) {
                    if (nstr >= 96) break;
                    for (uint64_t a = map.begin; a + pb < map.end && nstr < 96;
                         a += cs - pb) {
                        uint64_t want = std::min<uint64_t>(cs, map.end - a);
                        if (!read_game_va(E.dbg_ucr3(), a, buf, (uint32_t)want)) break;
                        for (uint64_t i = 0; i + pb <= want && nstr < 96; i += 2) {
                            if (memcmp(buf + i, w, (size_t)pb)) continue;
                            uint64_t obj = a + i - 0x14;
                            int32_t slen = 0;
                            if (E.dbg_read(obj + 0x10, &slen, 4) && slen == (int32_t)nl)
                                strs[nstr++] = obj;
                        }
                    }
                }
            }
            char b[96];
            snprintf(b, sizeof(b), "копий String: %d\n", nstr);
            out = b;
            // фаза 2: ссылки (qword == любая копия)
            static uint64_t words[0x20000];
            int found = 0;
            for (auto& map : nmaps) {
                if (found >= 40) break;
                for (uint64_t a = map.begin; a + 8 <= map.end && found < 40;
                     a += 0x100000) {
                    uint64_t n = std::min<uint64_t>(0x100000, map.end - a) & ~7ULL;
                    if (n > sizeof(words) * 8) n = sizeof(words) * 8;
                    if (n < 16) break;
                    if (!read_game_va(E.dbg_ucr3(), a, words, (uint32_t)n)) continue;
                    for (uint64_t i = 0; i < n / 8 && found < 40; i++) {
                        for (int s = 0; s < nstr; s++) {
                            if (words[i] != strs[s]) continue;
                            uint64_t ref = a + i * 8;
                            snprintf(b, sizeof(b), "ref@0x%llX -> str#%d(0x%llX)\n",
                                     (unsigned long long)ref, s,
                                     (unsigned long long)strs[s]);
                            out += b;
                            // контекст: контейнер где-то до поля
                            uint64_t ctx[12];
                            if (E.dbg_read(ref - 0x28, ctx, sizeof(ctx))) {
                                char c2[256] = {};
                                snprintf(c2, sizeof(c2),
                                    "   [-0x28]: %016llX %016llX %016llX %016llX %016llX\n"
                                    "   [ref..]: %016llX %016llX %016llX %016llX %016llX %016llX\n",
                                    (unsigned long long)ctx[0], (unsigned long long)ctx[1],
                                    (unsigned long long)ctx[2], (unsigned long long)ctx[3],
                                    (unsigned long long)ctx[4],
                                    (unsigned long long)ctx[5], (unsigned long long)ctx[6],
                                    (unsigned long long)ctx[7], (unsigned long long)ctx[8],
                                    (unsigned long long)ctx[9], (unsigned long long)ctx[10]);
                                out += c2;
                            }
                            found++;
                            break;
                        }
                    }
                    if (((a - map.begin) & 0xFFFFF) == 0) Sleep(0);
                }
            }
            snprintf(b, sizeof(b), "ссылок: %d\n", found);
            out += b;
        }
    } else if (!strcmp(cmd, "nickpair")) {
        // nickpair НИК1 НИК2 — найти объекты, где рядом (≤0x400) лежат ссылки
        // на строки ОБЕИХ ников: это и есть ентити-лист/скорборд матча.
        char n1[48] = {}, n2[48] = {};
        sscanf(cmdline, "%*s %47s %47s", n1, n2);
        size_t l1 = strlen(n1), l2 = strlen(n2);
        if (l1 < 3 || l2 < 3) { out = "nickpair НИК1 НИК2 (>=3 симв каждый)\n"; }
        else {
            uint16_t w1[48], w2[48];
            int nw1 = MultiByteToWideChar(CP_UTF8, 0, n1, (int)l1, (LPWSTR)w1, 46);
            int nw2 = MultiByteToWideChar(CP_UTF8, 0, n2, (int)l2, (LPWSTR)w2, 46);
            if (nw1 <= 0 || nw2 <= 0) {
                out = "nickpair: UTF-8 декод fail\n";
                nw1 = nw2 = 0;
            }
            l1 = (size_t)nw1; l2 = (size_t)nw2;
            static std::vector<GameMap> npmaps;
            npmaps.clear();
            {
                std::vector<VmaNode> vn;
                if (walk_vmas(E.dbg_mm(), vn))
                    for (auto& n : vn)
                        if (n.end > n.start && n.end - n.start >= 0x1000 &&
                            n.end - n.start <= 0x80000000)
                            npmaps.push_back({n.start, n.end});
            }
            // фаза 1: все String-копии обоих ников (один проход)
            static uint64_t s1[96], s2[96];
            int ns1 = 0, ns2 = 0;
            {
                static uint8_t buf[0x20000];
                const uint64_t cs = sizeof(buf);
                const uint64_t pb1 = l1 * 2, pb2 = l2 * 2;
                const uint64_t pbm = pb1 > pb2 ? pb1 : pb2;
                for (auto& map : npmaps) {
                    if (ns1 >= 96 && ns2 >= 96) break;
                    for (uint64_t a = map.begin; a + pbm < map.end; a += cs - pbm) {
                        uint64_t want = std::min<uint64_t>(cs, map.end - a);
                        if (!read_game_va(E.dbg_ucr3(), a, buf, (uint32_t)want)) break;
                        for (uint64_t i = 0; i + pbm <= want; i += 2) {
                            int32_t slen = 0;
                            if (i + pb1 <= want && !memcmp(buf + i, w1, (size_t)pb1)) {
                                uint64_t obj = a + i - 0x14;
                                if (E.dbg_read(obj + 0x10, &slen, 4) &&
                                    slen == (int32_t)l1 && ns1 < 96) s1[ns1++] = obj;
                            } else if (i + pb2 <= want && !memcmp(buf + i, w2, (size_t)pb2)) {
                                uint64_t obj = a + i - 0x14;
                                if (E.dbg_read(obj + 0x10, &slen, 4) &&
                                    slen == (int32_t)l2 && ns2 < 96) s2[ns2++] = obj;
                            }
                        }
                    }
                }
            }
            char b[96];
            snprintf(b, sizeof(b), "String-копий: %s=%d, %s=%d\n", n1, ns1, n2, ns2);
            out = b;
            if (!ns1 || !ns2) { out += "какой-то из ников не найден\n"; }
            else {
                // фаза 2: один проход — все ссылки на любую копию; ищем пары
                // разных ников на расстоянии ≤0x400 (один контейнер/лист)
                struct Ref { uint64_t at; int nick; };
                static Ref refs[512];
                int nrefs = 0;
                static uint64_t words[0x20000];
                for (auto& map : npmaps) {
                    if (nrefs >= 512) break;
                    for (uint64_t a = map.begin; a + 8 <= map.end && nrefs < 512;
                         a += 0x100000) {
                        uint64_t n = std::min<uint64_t>(0x100000, map.end - a) & ~7ULL;
                        if (n > sizeof(words) * 8) n = sizeof(words) * 8;
                        if (n < 16) break;
                        if (!read_game_va(E.dbg_ucr3(), a, words, (uint32_t)n)) continue;
                        for (uint64_t i = 0; i < n / 8 && nrefs < 512; i++) {
                            uint64_t v = words[i];
                            int nick = 0;
                            for (int s = 0; s < ns1; s++) if (v == s1[s]) { nick = 1; break; }
                            if (!nick)
                                for (int s = 0; s < ns2; s++) if (v == s2[s]) { nick = 2; break; }
                            if (nick) refs[nrefs++] = { a + i * 8, nick };
                        }
                        if (((a - map.begin) & 0xFFFFF) == 0) Sleep(0);
                    }
                }
                snprintf(b, sizeof(b), "ссылок всего: %d\n", nrefs);
                out += b;
                // фаза 3: кластеры — ref на ник2 рядом с ref на ник1
                int pairs = 0;
                for (int i = 0; i < nrefs && pairs < 12; i++) {
                    if (refs[i].nick != 2) continue;
                    for (int j = 0; j < nrefs && pairs < 12; j++) {
                        if (refs[j].nick != 1) continue;
                        uint64_t d = refs[i].at > refs[j].at ? refs[i].at - refs[j].at
                                                             : refs[j].at - refs[i].at;
                        if (d > 0x400) continue;
                        snprintf(b, sizeof(b),
                                 "ПАРА: %s@0x%llX  %s@0x%llX (Δ=0x%llX)\n",
                                 n1, (unsigned long long)refs[j].at,
                                 n2, (unsigned long long)refs[i].at,
                                 (unsigned long long)d);
                        out += b;
                        // контейнер: от младшего адреса -0x40 до +0x60
                        uint64_t base = refs[i].at < refs[j].at ? refs[i].at : refs[j].at;
                        uint64_t ctx[20];
                        if (E.dbg_read(base - 0x40, ctx, sizeof(ctx))) {
                            char c2[420] = {};
                            snprintf(c2, sizeof(c2),
                                "  ctx-0x40: %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX\n"
                                "  ctx+0x00: %016llX %016llX %016llX %016llX %016llX %016llX\n"
                                "  ctx+0x30: %016llX %016llX %016llX %016llX\n",
                                (unsigned long long)ctx[0], (unsigned long long)ctx[1],
                                (unsigned long long)ctx[2], (unsigned long long)ctx[3],
                                (unsigned long long)ctx[4], (unsigned long long)ctx[5],
                                (unsigned long long)ctx[6], (unsigned long long)ctx[7],
                                (unsigned long long)ctx[8], (unsigned long long)ctx[9],
                                (unsigned long long)ctx[10], (unsigned long long)ctx[11],
                                (unsigned long long)ctx[12], (unsigned long long)ctx[13],
                                (unsigned long long)ctx[16], (unsigned long long)ctx[17],
                                (unsigned long long)ctx[18], (unsigned long long)ctx[19]);
                            out += c2;
                        }
                        pairs++;
                        break;   // для этого ref#2 ближайший уже взят
                    }
                }
                snprintf(b, sizeof(b), "пар-кандидатов: %d\n", pairs);
                out += b;
            }
        }
    } else if (!strcmp(cmd, "vma")) {
        std::vector<VmaNode> nodes;
        if (!walk_vmas(E.dbg_mm(), nodes)) { out = "vma FAIL\n"; return out + ".\n"; }
        std::vector<int> idx(nodes.size());
        for (size_t i = 0; i < nodes.size(); i++) idx[i] = (int)i;
        std::sort(idx.begin(), idx.end(), [&](int a, int b) {
            return (nodes[a].end - nodes[a].start) > (nodes[b].end - nodes[b].start);
        });
        for (int k = 0; k < 16 && k < (int)idx.size(); k++) {
            auto& n = nodes[idx[k]];
            char b[160];
            snprintf(b, sizeof(b), "#%d 0x%llX-0x%llX %lluKB fl=%X %s\n", k,
                     (unsigned long long)n.start, (unsigned long long)n.end,
                     (unsigned long long)((n.end - n.start) / 1024), n.flags,
                     (n.flags & 2) ? "RW" : "R-");
            out += b;
        }
    } else if (!strcmp(cmd, "mm")) {
        uint64_t mmw[12] = {};
        if (!read_kernel(E.dbg_mm(), mmw, sizeof(mmw))) { out = "mm FAIL\n"; return out + ".\n"; }
        char b[256];
        snprintf(b, sizeof(b),
                 "0x00:%016llX 0x08:%016llX 0x10:%016llX 0x18:%016llX\n"
                 "0x20:%016llX 0x28:%016llX 0x30:%016llX 0x38:%016llX\n"
                 "0x40:%016llX 0x48:%016llX 0x50:%016llX 0x58:%016llX\n",
                 (unsigned long long)mmw[0], (unsigned long long)mmw[1],
                 (unsigned long long)mmw[2], (unsigned long long)mmw[3],
                 (unsigned long long)mmw[4], (unsigned long long)mmw[5],
                 (unsigned long long)mmw[6], (unsigned long long)mmw[7],
                 (unsigned long long)mmw[8], (unsigned long long)mmw[9],
                 (unsigned long long)mmw[10], (unsigned long long)mmw[11]);
        out = b;
    } else {
        out = "неизвестная команда (help)\n";
    }
    return out;
}

static void dbg_console_thread() {
    LOG("[dbg] консоль: \\\\.\\pipe\\so2dbg");
    while (!g_stop) {
        HANDLE hp = CreateNamedPipeA("\\\\.\\pipe\\so2dbg",
            PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1, 1 << 16, 1 << 16, 0, nullptr);
        if (hp == INVALID_HANDLE_VALUE) { stop_sleep(2000); continue; }
        ConnectNamedPipe(hp, nullptr);
        char line[512] = {};
        DWORD rd = 0;
        if (ReadFile(hp, line, sizeof(line) - 1, &rd, nullptr) && rd > 0) {
            line[rd] = 0;
            for (int i = 0; i < (int)rd; i++)
                if (line[i] == '\r' || line[i] == '\n') line[i] = 0;
            std::string resp = dbg_exec(line);
            resp += ".\n";
            DWORD wr = 0;
            WriteFile(hp, resp.c_str(), (DWORD)resp.size(), &wr, nullptr);
            FlushFileBuffers(hp);
            LOG("[dbg] cmd: %s", line);
        }
        DisconnectNamedPipe(hp);
        CloseHandle(hp);
    }
}



bool Engine::find_game_process() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    // переключаемся на init_top_pgt для полного доступа к ядру
    init_kernel_cr3();

    // tasks=0x470 — верифицировано по snap.bin: init_task+0x470 → pid1+0x470,
    // pid1.prev → init_task+0x470, kthreadd.prev → pid1+0x470 (цепь сходится)
    const uint64_t TASKS_OFF = TASK_TASKS;
    uint64_t head = INIT_TASK + TASKS_OFF;
    uint64_t pos;
    if (!read_kernel(head, &pos, 8)) {
        LOG("[nerest] init_task.tasks(+0x470) не читается");
        return false;
    }
    LOG("[nerest] tasks(+0x470): next=0x%llX", (unsigned long long)pos);

    char dbg_comm[20] = {};
    read_kernel(INIT_TASK + TASK_COMM, dbg_comm, 16);
    dbg_comm[16] = 0;
    LOG("[nerest] init_task.comm: %s", dbg_comm);

    auto is_kernel_va = [](uint64_t v) {
        return (v >= 0xFFFF888000000000ULL && v < 0xFFFF890000000000ULL) ||
               (v >= 0xFFFFFFFF80000000ULL && v < 0xFFFFFFFF83000000ULL);
    };

    int checked = 0;
    std::vector<ProcInfo> discovered;
    const ProcInfo active{game_pid_, game_mm_, game_cr3_, 0};
    std::vector<process_selection::TaskIdentity> active_tasks;
    uint64_t seen[64] = {};   // защита от циклов
    int seen_n = 0;
    char comm_log[30][20]; int comm_log_n = 0;
    while (pos != head && checked < 900) {
        if (!is_kernel_va(pos)) {
            LOG("[nerest] walk: pos=0x%llX не kernel VA — стоп", (unsigned long long)pos);
            break;
        }
        bool cycle = false;
        for (int i = 0; i < seen_n; i++) if (seen[i] == pos) { cycle = true; break; }
        if (cycle) { LOG("[nerest] walk: цикл на 0x%llX", (unsigned long long)pos); break; }
        if (seen_n < 64) seen[seen_n++] = pos;

        uint64_t task = pos - TASKS_OFF;
        char comm[16] = {};
        if (!read_kernel(task + TASK_COMM, comm, 16)) {
            LOG("[nerest] task 0x%llX: comm не читается (стоп)", (unsigned long long)task);
            break;
        }
        comm[15] = 0;
        if (active.pid) {
            int task_pid = 0;
            if (!read_kernel(task + TASK_PID, &task_pid, sizeof(task_pid))) {
                LOG("[nerest] task 0x%llX: pid не читается (стоп)", (unsigned long long)task);
                break;
            }
            if (task_pid > 0 && static_cast<uint32_t>(task_pid) == active.pid) {
                uint64_t task_mm = 0;
                read_kernel(task + TASK_MM, &task_mm, sizeof(task_mm));
                active_tasks.push_back({active.pid, task_mm});
            }
        }
        if (comm_log_n < 30) {
            strncpy(comm_log[comm_log_n], comm, 19);
            comm_log[comm_log_n][19] = 0;
            comm_log_n++;
        }

        // comm процесса игры: "m.standoff2" / "com.axlebolt.st…" — покрываем оба случая
        if (strstr(comm, "standoff") || strstr(comm, "axlebolt")) {
            int pid = 0;
            read_kernel(task + TASK_PID, &pid, 4);
            uint64_t mm = 0;
            if (read_kernel(task + TASK_MM, &mm, 8) && mm && is_kernel_va(mm)) {
                uint64_t pgd = 0;
                if (read_kernel(mm + MM_PGD, &pgd, 8) &&
                    pgd >= 0x1000 && pgd < 0x300000000 && (pgd & 0xFFF) == 0) {
                    bool dup = false;
                    for (const auto& pi : discovered) if (pi.pid == (uint32_t)pid) dup = true;
                    if (!dup) {
                        discovered.push_back({(uint32_t)pid, mm, pgd, 0});
                        LOG("[nerest] процесс игры #%zu: pid=%d mm=0x%llX CR3(pgd)=0x%llX",
                            discovered.size(), pid, (unsigned long long)mm,
                            (unsigned long long)pgd);
                    }
                    // НЕ выходим — собираем все (сабпроцесс unity может быть рабочим)
                }
            }
        }
        if (!read_kernel(pos, &pos, 8)) break;
        checked++;
    }
    if (process_selection::retired_process_confirmed(active, active_tasks, pos == head))
        discard_exited_process_gameplay();
    auto refreshed = process_selection::refresh(discovered, g_procs);
    if (!refreshed.empty()) {
        const size_t preferred = process_selection::preferred_index(refreshed, active);
        g_procs = std::move(refreshed); // stale PIDs and mm/pgd must not survive a restart
        if (process_selection::same_process(g_procs[preferred], active)) {
            g_cur_proc = preferred;
            // Lobby-to-match transitions can add GC heaps in the same PID.
            // Refresh the read-only VMA inventory without resetting identities,
            // patches, or the current libunity selection.
            collect_rw_vmas();
            return true;
        }
        return apply_proc(preferred);
    }
    g_procs.clear();
    g_cur_proc = 0;
    libunity_base_ = 0;
    libunity_alt_ = 0;
    if (!active.pid || process_selection::retired_process_confirmed(active, active_tasks, pos == head)) {
        game_pid_ = 0;
        game_mm_ = 0;
        game_cr3_ = 0;
        user_cr3_ = 0;
    }
    for (int i = 0; i < comm_log_n; i++)
        LOG("[nerest] walk[%d]: %s", i, comm_log[i]);
    LOG("[nerest] пройдено %d задач, игры нет (walk)", checked);
    return false;
}

// применить g_procs[g_cur_proc] к полям движка (с полным сбросом состояния)
bool Engine::apply_proc(size_t idx) {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    if (idx >= g_procs.size()) return false;
    if (!restore_gameplay()) {
        LOG("[nerest] pid=%u: restore blocked process switch to pid=%u (bh=%d aa=%d nr=%d tp=%d view=%d)",
            game_pid_, g_procs[idx].pid, bh_air_.pending(), aa_patch_.pending(),
            nr_patch_.pending(), tp_patch_.pending(), tp_view_.pending());
        return false;
    }
    clear_auto_fire_damage();
    g_cur_proc = idx;
    auto& pi = g_procs[idx];
    game_pid_ = pi.pid;
    game_mm_ = pi.mm;
    game_cr3_ = pi.pgd;
    page_cache_new_epoch(); // a previous process must not supply cached pages
    libunity_base_ = 0;
    libunity_alt_ = 0;
    user_cr3_ = 0;
    in_match_ = false;
    cwo_owner_ = 0;
    verified_owner_stamp_.store(0, std::memory_order_release);
    identity_hint_ = 0;
    identity_ptr_ = 0;
    known_owner_ = 0;
    my_team_ = 0;
    g_scan_epoch++;               // read_players сбросит свои static-кэши
    LOG("[nerest] активный процесс #%zu: pid=%u (всего %zu)",
        idx, pi.pid, g_procs.size());
    collect_rw_vmas();
    return true;
}

// переключиться на следующий процесс игры (вызов при «слоты не оживают»)
bool Engine::switch_next_proc() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    if (g_procs.size() < 2) return false;
    const size_t previous = g_cur_proc;
    const size_t next = process_selection::next_probe_index(
        g_procs, previous, GetTickCount64());
    if (next >= g_procs.size()) return false;
    LOG("[nerest] проверяю процесс #%zu → #%zu на libunity",
        previous, next);
    if (!apply_proc(next)) return false;
    if (find_libunity()) return true;
    LOG("[nerest] процесс #%zu pid=%u без libunity — возвращаю #%zu pid=%u",
        next, g_procs[next].pid, previous, g_procs[previous].pid);
    if (!apply_proc(previous) || !find_libunity()) {
        set_state("libunity не найдена");
        return false;
    }
    return false;
}

void Engine::collect_rw_vmas() {
    g_game_rw_maps.clear();
    if (!game_mm_) return;
    std::vector<VmaNode> nodes;
    if (!walk_vmas(game_mm_, nodes)) {
        LOG("[nerest] VMA-цепочка не прочиталась (mm=0x%llX)",
            (unsigned long long)game_mm_);
        return;
    }
    for (auto& n : nodes)
        // VM_WRITE = 0x2; до 2GB — GC-куча Unity крупная (были регионы 453MB)
        if ((n.flags & 2) && n.end > n.start &&
            n.end - n.start >= 0x1000 && n.end - n.start <= 0x80000000)
            g_game_rw_maps.push_back({n.start, n.end});
    uint64_t total = 0;
    for (auto& m : g_game_rw_maps) total += m.end - m.begin;
    LOG("[nerest] VMA: %zu нод (весь список), RW %zu регионов %.0f MB",
        nodes.size(), g_game_rw_maps.size(), (double)total / 1048576.0);
}

// ---- сигнатурный поиск: строка "global-metadata.dat" в .rodata первого LOAD
//      по RVA 0x18BBA33 (IDA). Каждое вхождение → base-кандидат образа.
//      Возвращает список хитов (до 8) ----
static std::vector<uint64_t> scan_libunity_string_multi(uint64_t cr3,
                                                        const std::vector<VmaNode>& nodes) {
    std::vector<uint64_t> hits;
    static const char needle[] = "global-metadata.dat";
    const size_t nl = sizeof(needle) - 1;
    static uint8_t buf[0x20000];   // 128KB чанки
    const uint64_t cs = sizeof(buf);
    uint64_t scanned = 0;
    for (auto& n : nodes) {
        if (hits.size() >= 8 || scanned > 0x60000000) break;
        if (n.end - n.start < 0x40000) continue;
        if (n.end - n.start > 0x20000000) continue;
        for (uint64_t a = n.start; a + nl < n.end; a += cs - nl) {
            uint64_t want = std::min<uint64_t>(cs, n.end - a);
            if (!read_game_va(cr3, a, buf, (uint32_t)want)) break;
            for (uint64_t i = 0; i + nl <= want; i++) {
                if (buf[i] != 'g') continue;
                if (memcmp(buf + i, needle, nl) == 0) {
                    hits.push_back(a + i);
                    LOG("[nerest] сигнатура @0x%llX (хит %zu)",
                        (unsigned long long)(a + i), hits.size());
                    break;   // одно вхождение на чанк достаточно
                }
            }
            scanned += want;
            if (((a - n.start) & 0xFFFFF) == 0) Sleep(0);
        }
    }
    return hits;
}

// ---- диагностика: топ-ноды с hexdump'ами (pgd-CR3 и vCPU-CR3) + ELF-магии ----
static void hex_log(const char* tag, uint64_t va, const uint8_t* b, int n) {
    char buf[256];
    int off = snprintf(buf, sizeof(buf), "%s 0x%llX:", tag, (unsigned long long)va);
    for (int i = 0; i < n && off < (int)sizeof(buf) - 4; i++)
        off += snprintf(buf + off, sizeof(buf) - off, " %02X", b[i]);
    LOG("%s", buf);
}

static void diag_dump(uint64_t game_cr3, const std::vector<VmaNode>& nodes) {
    // find_libunity() can be retried once per second while the guest image is
    // unavailable. The full hexdump is useful once, but repeated copies made
    // cheat.log grow without adding information.
    static uint64_t last_dump_ms = 0;
    const uint64_t now = GetTickCount64();
    if (last_dump_ms && now - last_dump_ms < 60000) return;
    last_dump_ms = now;
    std::vector<int> idx(nodes.size());
    for (size_t i = 0; i < nodes.size(); i++) idx[i] = (int)i;
    std::sort(idx.begin(), idx.end(), [&](int a, int b) {
        return (nodes[a].end - nodes[a].start) > (nodes[b].end - nodes[b].start);
    });
    LOG("[diag] нод %zu; топ-16 по размеру (pgd/vcpu hexdump):", nodes.size());
    for (int k = 0; k < 16 && k < (int)idx.size(); k++) {
        auto& n = nodes[idx[k]];
        LOG("[diag] #%d 0x%llX-0x%llX %lluKB fl=%08X %s", k,
            (unsigned long long)n.start, (unsigned long long)n.end,
            (unsigned long long)((n.end - n.start) / 1024), n.flags,
            (n.flags & 2) ? "RW" : "R-");
        uint8_t b[16] = {};
        if (read_game_va(game_cr3, n.start, b, 16)) hex_log("[diag]   pgd:", n.start, b, 16);
        else LOG("[diag]   pgd: READ FAIL");
        if (vmm::g_vmm.cr3 && vmm::g_vmm.cr3 != game_cr3) {
            uint64_t pa = va_to_pa(vmm::g_vmm.cr3, n.start);
            uint8_t c[16] = {};
            if (pa && read_phys(pa, c, 16)) hex_log("[diag]   vcpu:", n.start, c, 16);
            else LOG("[diag]   vcpu: READ FAIL");
        }
    }
    int elfs = 0, chk = 0;
    for (auto& n : nodes) {
        if (n.end - n.start < 0x10000) continue;
        uint8_t m[4] = {};
        if (read_game_va(game_cr3, n.start, m, 4) &&
            m[0] == 0x7F && m[1] == 'E' && m[2] == 'L' && m[3] == 'F') {
            LOG("[diag] ELF @0x%llX (%lluKB)", (unsigned long long)n.start,
                (unsigned long long)((n.end - n.start) / 1024));
            if (++elfs > 40) break;
        }
        if ((++chk & 1023) == 0) Sleep(0);
    }
    if (!elfs) LOG("[diag] ELF-магий НОЛЬ при %d проверках — user-чтение/маппинг", chk);
}

bool Engine::find_libunity() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    if (!restore_gameplay()) return false;
    auto remember_image = [&](bool found) {
        if (g_cur_proc < g_procs.size() && g_procs[g_cur_proc].pid == game_pid_)
            g_procs[g_cur_proc].no_libunity_ms = found ? 0 : GetTickCount64();
    };
    // libunity маппится НЕСПЛОШНЫМИ VMA: ELF-заголовок — в первом маленьком
    // сегменте, .text/.data — отдельные большие VMA. Реальные phdr этого билда:
    // LOAD'ы 83.4 + 101.1 + 6.5 + 8.7 MB (крупнейший 101MB, сумма ~200MB).
    // Детект: ELF64/AArch64 с СУММОЙ PT_LOAD memsz > 144MB.
    // Список VMA берём ЦЕЛИКОМ (libunity в хвосте — раньше срезались лимитом).
    std::vector<VmaNode> nodes;
    if (!walk_vmas(game_mm_, nodes)) return false;

    // калибровка user-CR3: pgd (mm+0x30) может быть битым (FF-заливка) —
    // пробуем ВСЕХ кандидатов (поля mm, KV/PA форматы, vCPU) на крупнейшей
    // RW-ноде и выбираем того, кто даёт живые данные.
    {
        uint64_t tst = 0; uint64_t bestsz = 0;
        for (auto& n : nodes)
            if ((n.flags & 2) && n.end - n.start > bestsz && n.end - n.start <= 0x10000000) {
                bestsz = n.end - n.start; tst = n.start;
            }
        uint64_t mmw[12] = {};
        read_kernel(game_mm_, mmw, sizeof(mmw));
        LOG("[nerest] mm dump 0x00-0x58: %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX",
            (unsigned long long)mmw[0], (unsigned long long)mmw[1],
            (unsigned long long)mmw[2], (unsigned long long)mmw[3],
            (unsigned long long)mmw[4], (unsigned long long)mmw[5],
            (unsigned long long)mmw[6], (unsigned long long)mmw[7],
            (unsigned long long)mmw[8], (unsigned long long)mmw[9],
            (unsigned long long)mmw[10], (unsigned long long)mmw[11]);
        std::vector<uint64_t> cands;
        auto add = [&](uint64_t v) {
            if ((v & 0xFFF) == 0 && v >= 0x100000 && v < 0x100000000ULL) cands.push_back(v);
            uint64_t kv = v - 0xFFFF888000000000ULL;   // direct-map KV → PA
            if (v > 0xFFFF888000000000ULL && (kv & 0xFFF) == 0 && kv >= 0x100000)
                cands.push_back(kv);
        };
        for (int off = 0x18; off <= 0x58; off += 8) add(mmw[off / 8]);
        if (vmm::g_vmm.cr3) add(vmm::g_vmm.cr3);
        std::sort(cands.begin(), cands.end());
        cands.erase(std::unique(cands.begin(), cands.end()), cands.end());
        uint64_t winner = 0;
        for (uint64_t c : cands) {
            if (c == kernel_cr3) continue;
            uint64_t pa = va_to_pa(c, tst);
            uint8_t b[32] = {};
            bool ok = pa && read_phys(pa, b, 32);
            int ff = 0;
            for (int i = 0; i < 32; i++) if (b[i] == 0xFF) ff++;
            LOG("[nerest] CR3-cand 0x%llX: pa=0x%llX read=%s FF %d/32 (%02X%02X%02X%02X)",
                (unsigned long long)c, (unsigned long long)pa,
                ok ? "ok" : "FAIL", ff, b[0], b[1], b[2], b[3]);
            if (ok && ff < 8 && !winner) winner = c;
        }
        if (winner) {
            user_cr3_ = winner;
            LOG("[nerest] РАБОЧИЙ user-CR3 = 0x%llX%s",
                (unsigned long long)winner,
                winner == game_cr3_ ? " (pgd подтверждён)" : " (pgd отвергнут)");
        } else {
            LOG("[nerest] НИ ОДИН CR3-кандидат не дал живых данных на @0x%llX",
                (unsigned long long)tst);
        }
    }

    uint64_t best_base = 0, best_sum = 0;
    int elits = 0, checked = 0;
    for (auto& n : nodes) {
        if (n.end - n.start < 0x1000) continue;
        if ((++checked & 255) == 0) Sleep(0);   // передышка PGM
        uint8_t hdr[64];
        if (!read_game_va(ucr3(), n.start, hdr, 64)) continue;
        if (hdr[0] != 0x7F || hdr[1] != 'E' || hdr[4] != 2) continue;
        uint16_t mach = hdr[18] | (hdr[19] << 8);
        if (mach != 0xB7) continue;   // не AArch64
        uint64_t phoff; uint16_t phentsize, phnum;
        memcpy(&phoff, hdr + 0x20, 8);
        memcpy(&phentsize, hdr + 0x36, 2);
        memcpy(&phnum, hdr + 0x38, 2);
        if (phnum < 2 || phnum > 64 || phentsize != 56 || phoff >= 0x10000) continue;
        uint8_t ph[56 * 64];
        if (!read_game_va(ucr3(), n.start + phoff, ph, (uint32_t)phnum * 56)) continue;
        uint64_t sum = 0;
        for (uint32_t i = 0; i < phnum; i++) {
            uint32_t ptype; uint64_t memsz;
            memcpy(&ptype, ph + i * 56, 4);
            memcpy(&memsz, ph + i * 56 + 0x28, 8);
            if (ptype == 1) sum += memsz;
        }
        if (sum > 0x800000) {   // логируем только крупных (>8MB)
            LOG("[nerest] ELF @0x%llX: сумма LOAD %.1f MB",
                (unsigned long long)n.start, (double)sum / 1048576.0);
            elits++;
        }
        if (sum > 0x9000000) {   // >144MB — это libunity (факт: 199.7MB)
            if (!libunity_base_) libunity_base_ = n.start;
            else if (n.start != libunity_base_) libunity_alt_ = n.start;
        }
        if (sum > best_sum) { best_sum = sum; best_base = n.start; }
    }
    // ---- живость образа: слоты ake/njh/gat; в РАБОЧЕЙ копии хотя бы один —
    // Il2CppClass* (указатель кучи), в девственной — файловые индексы/нули.
    // njh живой всегда (мир трогают при старте), ake может ждать спавна ----
    auto slot_alive = [&](uint64_t base) -> uint64_t {
        if (base < 0x10000) return 0;
        uint64_t s = 0;
        for (uint64_t off : {TI_AKE, TI_NJH, TI_GAT}) {
            uint64_t v = 0;
            if (read_game_va(ucr3(), base + off, &v, 8) &&
                v >= 0x100000000ULL && v < 0x7FFFFFFFFFFFULL) return v;
        }
        return 0;
    };
    if (libunity_base_) {
        uint64_t sa = slot_alive(libunity_base_);
        LOG("[nerest] слот ake копии-1 @0x%llX: 0x%llX (%s)",
            (unsigned long long)libunity_base_, (unsigned long long)sa,
            sa ? "ЖИВАЯ" : "девственная");
        if (!sa && libunity_alt_) {
            uint64_t sb = slot_alive(libunity_alt_);
            LOG("[nerest] слот ake копии-2 @0x%llX: 0x%llX (%s)",
                (unsigned long long)libunity_alt_, (unsigned long long)sb,
                sb ? "ЖИВАЯ" : "девственная");
            if (sb) {
                libunity_base_ = libunity_alt_;
                libunity_alt_ = 0;
                sa = sb;
            }
        }
        if (sa) {
            LOG("[nerest] libunity РАБОЧАЯ: 0x%llX (слот ake=0x%llX)",
                (unsigned long long)libunity_base_, (unsigned long long)sa);
            remember_image(true);
            return true;
        }
        LOG("[nerest] ELF-копии девственные — ищем РАБОЧУЮ по сигнатуре");
    } else {
        LOG("[nerest] ELF-путь дал %.1fMB (мало) — струнный скан сигнатуры",
            (double)best_sum / 1048576.0);
    }
    // струнный скан: каждый хит → base-кандидат, проверяем живость слотом
    auto hits = scan_libunity_string_multi(ucr3(), nodes);
    for (uint64_t h : hits) {
        uint64_t base = h - 0x18BBA33ULL;
        if (base == libunity_base_ || base == libunity_alt_) continue;
        uint64_t s = slot_alive(base);
        LOG("[nerest] кандидат base 0x%llX: слот %s",
            (unsigned long long)base, s ? "ЖИВОЙ" : "девственная/мимо");
        if (s) {
            libunity_base_ = base;
            libunity_alt_ = 0;
            LOG("[nerest] libunity РАБОЧАЯ по сигнатуре: 0x%llX",
                (unsigned long long)libunity_base_);
            remember_image(true);
            return true;
        }
    }
    if (!hits.empty()) {
        // живых нет — берём первый кандидат (вдруг слоты запаздывают) и верим
        libunity_base_ = hits[0] - 0x18BBA33ULL;
        libunity_alt_ = 0;
        LOG("[nerest] живых копий НЕТ, база по сигнатуре: 0x%llX (слоты позже)",
            (unsigned long long)libunity_base_);
        remember_image(true);
        return true;
    }
    LOG("[nerest] libunity НЕ найдена (ELF %.1fMB, строка мимо) — диагностический дамп",
        (double)best_sum / 1048576.0);
    remember_image(false);
    diag_dump(game_cr3_, nodes);
    return false;
}

bool Engine::init() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    set_state("поднимаю BstkVMM");
    if (!vmm::g_vmm.ready()) {
        if (!vmm::init()) return false;
    }
    vmm_ok_ = true;   // без этого ready() навсегда false и init крутится по кругу
    // валидация ядра
    char banner[32];
    if (read_kernel(LINUX_BANNER, banner, 24)) {
        banner[24] = 0;
        LOG("[nerest] banner: %.24s", banner);
    }
    set_state("ищу процесс игры");
    if (!find_game_process()) {
        if (g_procs.empty()) {
            LOG("[nerest] процесс игры не найден");
            set_state("процесс не найден (эмулятор/игра запущены?)");
        } else {
            LOG("[nerest] процесс найден, но переключение заблокировано");
            set_state("процесс найден, жду восстановления состояния");
        }
        return false;
    }
    set_state("ищу libunity");
    bool found_image = false;
    const size_t initial = g_cur_proc;
    for (size_t offset = 0; offset < g_procs.size(); ++offset) {
        const size_t index = (initial + offset) % g_procs.size();
        if (offset && !apply_proc(index)) break;
        if (find_libunity()) { found_image = true; break; }
    }
    if (!found_image) {
        LOG("[nerest] libunity не найдена");
        set_state("libunity не найдена");
        return false;
    }
    set_state("готов, жду мир");
    LOG("[nerest] ГОТОВ: pid=%u CR3=0x%llX libunity=0x%llX RW=%zu",
        game_pid_, (unsigned long long)game_cr3_,
        (unsigned long long)libunity_base_, g_game_rw_maps.size());
    return true;
}

void Engine::set_state(const char* s) {
    strncpy(state_str_, s, sizeof(state_str_) - 1);
    state_str_[sizeof(state_str_) - 1] = 0;
}

// ---- ГЛАВНОЕ: мир njh+0x40→gat +0x30→gzx +0x18→yjk +0x10→items → сущности ake ----
// Цепочка и поля сверены с FINDINGS.md (живые дампы) и профилем Nerest.
std::vector<Player> Engine::read_players() {
    std::lock_guard<std::recursive_mutex> lock(s_engine_mu);
    const uint64_t read_started_ms = GetTickCount64();
    const auto clear_verified_owner = [&] {
        cwo_owner_ = 0;
        verified_owner_stamp_.store(0, std::memory_order_release);
    };
    // Keep the last successful Chain-A reading across an individual scan.
    // Clearing it at every scan entry made the renderer observe a false gap
    // whenever the guest memory walk took longer than a render frame.  A
    // missing Chain-A result is carried for at most a few player snapshots.
    const uint64_t verified_stamp = verified_owner_stamp_.load(std::memory_order_acquire);
    const uint64_t verified_ms = verified_stamp >> 8;
    const uint32_t verified_owner = static_cast<uint32_t>(verified_stamp & 0xFF);
    if (!in_match_ || verified_owner < 1 || verified_owner > 63 ||
        !verified_ms || read_started_ms < verified_ms ||
        read_started_ms - verified_ms > 120) {
        clear_verified_owner();
    } else {
        cwo_owner_ = verified_owner;
    }
    g_dbg_ticks++;
    g_dbg_stage = 1;
    // новый тик = новое поколение страничного кэша (данные не старше тика)
    page_cache_new_epoch();
    {
        static uint64_t s_pc_log = 0;
        static uint32_t s_last_hits = 0, s_last_miss = 0;
        if (GetTickCount64() > s_pc_log) {
            s_pc_log = GetTickCount64() + 5000;
            if (s_last_hits || s_last_miss)
                LOG("[pcache] hits=%u miss=%u (повторные чтения из кэша)",
                    s_pc_hits, s_pc_miss);
            s_last_hits = s_pc_hits; s_last_miss = s_pc_miss;
        }
    }
    std::vector<Player> out;
    if (!ready() || g_game_rw_maps.empty()) {
        set_state("жду процесс/память");
        in_match_ = false;
        clear_verified_owner();
        return out;
    }

    static int s_tick = 0;
    bool verbose = (++s_tick % 80 == 1);   // entity detail about once per 10 s at 8 Hz

    struct HeapCursor {
        std::vector<GameMap> maps;
        size_t index = 0;
        uint64_t cursor = 0;
        uint64_t bytes = 0;
        bool active = false;
    };
    static HeapCursor s_world_scan, s_ake_scan;
    static std::vector<uint64_t> s_ake_objs;
    static uint64_t s_seed_ake = 0, s_njh_live = 0, s_next_ake_scan_ms = 0;
    const uint64_t tick_ms = read_started_ms;
    LARGE_INTEGER scan_start{}, scan_frequency{};
    QueryPerformanceCounter(&scan_start);
    QueryPerformanceFrequency(&scan_frequency);
    const LONGLONG scan_budget = (scan_frequency.QuadPart * 25) / 10000; // 2.5 ms total.
    LONGLONG scan_used = 0;
    auto begin_scan_slice = [&] { QueryPerformanceCounter(&scan_start); };
    auto end_scan_slice = [&] {
        LARGE_INTEGER current{};
        QueryPerformanceCounter(&current);
        scan_used += current.QuadPart - scan_start.QuadPart;
    };
    auto scan_time_left = [&] {
        LARGE_INTEGER current{};
        QueryPerformanceCounter(&current);
        return !g_stop && scan_used + current.QuadPart - scan_start.QuadPart < scan_budget;
    };
    auto start_scan = [&](HeapCursor& scan) {
        scan = {};
        scan.maps = g_game_rw_maps; // Snapshot remains stable until this pass ends.
        uint64_t preferred = s_seed_ake;
        {
            std::lock_guard<std::mutex> lock(g_pl_mu);
            for (const auto& player : g_pl_cache)
                if (player.local && player.alive) { preferred = player.ake_ptr; break; }
        }
        std::stable_sort(scan.maps.begin(), scan.maps.end(),
            [preferred](const GameMap& a, const GameMap& b) {
                auto rank = [preferred](const GameMap& map) {
                    if (preferred >= map.begin && preferred < map.end) return 0;
                    return map.end - map.begin >= 0x100000 ? 1 : 2;
                };
                const int ar = rank(a), br = rank(b);
                return ar != br ? ar < br : a.begin > b.begin;
            });
        scan.active = true;
    };
    // Reverse 4KB steps favor newly allocated respawn bodies and keep a single
    // guest read bounded. Failed pages advance too, so one hole cannot stall us.
    auto next_page = [&](HeapCursor& scan, uint64_t& address, uint32_t& length) {
        while (scan.index < scan.maps.size()) {
            const auto& map = scan.maps[scan.index];
            if (!scan.cursor) scan.cursor = map.end;
            if (scan.cursor <= map.begin || map.end <= map.begin) {
                ++scan.index; scan.cursor = 0; continue;
            }
            length = static_cast<uint32_t>((std::min<uint64_t>)(0x1000, scan.cursor - map.begin));
            address = scan.cursor - length;
            scan.cursor = address;
            scan.bytes += length;
            return true;
        }
        scan.active = false;
        return false;
    };
    auto remember_ake = [&](uint64_t object) {
        if (std::find(s_ake_objs.begin(), s_ake_objs.end(), object) != s_ake_objs.end()) return;
        s_ake_objs.insert(s_ake_objs.begin(), object);
        if (s_ake_objs.size() > 512) s_ake_objs.pop_back();
    };

    // 1) классы из РАНТАЙМ-ТАБЛИЦЫ il2cpp — как сам il2cpp (IDA sub_633EE24 =
    //    GetTypeInfoFromTypeDefinitionIndex: static 0xC56E940 → Il2CppClass**[n];
    //    слоты .data упакованы kind<<29|idx<<1|1, ake/gat/njh — kind=1 TypeInfo,
    //    индексы 0x1C844/0x1D0F1/0x1E05C). Fallback — слоты Nerest (лоадер
    //    подменяет их на Il2CppClass* при старте сцены).
    uint64_t ktable = read_game_u64(libunity_base_ + IL2CPP_KLASS_TABLE);
    uint64_t njh_cands[2] = {
        ktable ? read_game_u64(ktable + 8ULL * IDX_NJH) : 0,
        read_game_u64(libunity_base_ + TI_NJH)
    };
    uint64_t ake_cands[2] = {
        ktable ? read_game_u64(ktable + 8ULL * IDX_AKE) : 0,
        read_game_u64(libunity_base_ + TI_AKE)
    };
    uint64_t njh_class = njh_cands[0] ? njh_cands[0] : njh_cands[1];
    auto is_ake = [&](uint64_t kls) {
        return kls && (kls == ake_cands[0] || kls == ake_cands[1]);
    };
    static uint64_t s_ktable_log = 1;   // 1 ≠ 0 → первый лог выйдет
    if (ktable != s_ktable_log) {
        s_ktable_log = ktable;
        LOG("[nerest] il2cpp-таблица@0x%llX: njh=0x%llX/0x%llX ake=0x%llX/0x%llX",
            (unsigned long long)ktable,
            (unsigned long long)njh_cands[0], (unsigned long long)njh_cands[1],
            (unsigned long long)ake_cands[0], (unsigned long long)ake_cands[1]);
    }

    auto gptr = [](uint64_t p) { return p >= 0x100000000ULL && p < 0x7FFFFFFFFFFFULL; };

    // игра маплит ДВЕ копии libunity: в первой слоты/таблица зашифрованы (мусор) —
    // при мусоре перечитываем на второй копии и переключаем базу насовсем
    static int s_tbl_spam = 0;
    if (!gptr(ktable) && libunity_alt_ && (++s_tbl_spam & 31) == 1) {
        uint64_t kt2 = read_game_u64(libunity_alt_ + IL2CPP_KLASS_TABLE);
        LOG("[nerest] таблица на копии-1 мусор (0x%llX); копия-2 таблица: 0x%llX",
            (unsigned long long)ktable, (unsigned long long)kt2);
        if (gptr(kt2) && restore_gameplay()) {
            libunity_base_ = libunity_alt_;
            libunity_alt_ = 0;
            ktable = kt2;
            s_ktable_log = 1;   // перелогировать классы на новой базе
            njh_cands[0] = read_game_u64(ktable + 8ULL * IDX_NJH);
            ake_cands[0] = read_game_u64(ktable + 8ULL * IDX_AKE);
            njh_cands[1] = read_game_u64(libunity_base_ + TI_NJH);
            ake_cands[1] = read_game_u64(libunity_base_ + TI_AKE);
            njh_class = njh_cands[0] ? njh_cands[0] : njh_cands[1];
            LOG("[nerest] БАЗА libunity → копия-2: 0x%llX",
                (unsigned long long)libunity_base_);
        }
    }

    // self: ЛОКАЛЬНЫЙ ИГРОК так, как его находит сама игра (dump100.cs,
    // wvu::jjsz @0x8204C74): njh+0xC0 → hbu (наш клиент) → +0xB0 → stn
    // (наш актёр) → байт +0x13 (btem) = слот/owner. Живой GC-указатель.
    // TI_LOCALID 0xBE51020 в живом билде мёртв (двойная индирекция .data);
    // CWO+0x2C = MaxCommandsToSend (неткод-константа, не owner) — убраны.
    uint32_t my_owner = 0;
    static uint32_t s_myown_log = 0xFFFFFFFF;
    // при identity по нику объект-указатель камеры НЕ гейтит p.local
    const bool nick_ident = (known_owner_ != 0);

    // 2) цепочка от njh-инстанса до списка сущностей.
    // yjk = List<krm> (ida_research/01, энумератор sub_53802B4): _items@0x10,
    // _size u32@0x18, _version@0x1C. Граница цикла — _size (хвост capacity = null).
    auto chain = [&](uint64_t njh, uint64_t* arr_out, uint32_t* len_out) -> bool {
        uint64_t gat = read_game_u64(njh + NJH_FACTORY);
        if (!gptr(gat)) return false;
        uint64_t gzx = read_game_u64(gat + GAT_STORE);
        if (!gptr(gzx)) return false;
        uint64_t yjk = read_game_u64(gzx + GZX_LIST);
        if (!gptr(yjk)) return false;
        uint64_t arr = read_game_u64(yjk + LIST_ITEMS);   // List._items
        if (!gptr(arr)) return false;
        uint32_t sz = read_game_u32(yjk + LIST_COUNT);    // List._size (u32@0x18)
        if (sz < 1 || sz > 100) return false;
        int ok = 0;
        for (uint32_t i = 0; i < sz && i < 5; i++)
            if (gptr(read_game_u64(arr + ARRAY_DATA + (uint64_t)i * 8))) ok++;
        if (ok < 2) return false;
        *arr_out = arr; *len_out = sz;
        return true;
    };

    // якорь мира: njh-инстанс → +0x40 gat → цепь; ЕСЛИ njh-объектов в куче нет
    // (статик-класс) — прямой gat-инстанс (v34-путь): gat+0x30 → gzx → +0x18 → list
    auto chain_from_gat = [&](uint64_t gat, uint64_t* arr_out, uint32_t* len_out) -> bool {
        uint64_t gzx = read_game_u64(gat + GAT_STORE);
        if (!gptr(gzx)) return false;
        uint64_t yjk = read_game_u64(gzx + GZX_LIST);
        if (!gptr(yjk)) return false;
        uint64_t arr = read_game_u64(yjk + LIST_ITEMS);
        if (!gptr(arr)) return false;
        uint32_t sz = read_game_u32(yjk + LIST_COUNT);
        if (sz < 1 || sz > 100) return false;
        int ok = 0;
        for (uint32_t i = 0; i < sz && i < 5; i++)
            if (gptr(read_game_u64(arr + ARRAY_DATA + (uint64_t)i * 8))) ok++;
        if (ok < 2) return false;
        *arr_out = arr; *len_out = sz;
        return true;
    };
    uint64_t gat_class = read_game_u64(libunity_base_ + TI_GAT);
    g_dbg_njh1 = njh_cands[1];
    g_dbg_ake1 = ake_cands[1];
    g_dbg_gat = gat_class;
    static uint64_t s_njh = 0, s_gat = 0;
    static uint64_t s_epoch = 0;
    if (s_epoch != g_scan_epoch) {   // A new process cannot reuse old anchors.
        s_epoch = g_scan_epoch;
        s_njh = 0; s_gat = 0;
        s_world_scan = {}; s_ake_scan = {};
        s_ake_objs.clear();
        s_seed_ake = 0; s_njh_live = 0; s_next_ake_scan_ms = 0;
        s_ktable_log = 1;
        s_myown_log = 0xFFFFFFFF;
        clear_verified_owner();
    }
    bool chain_a_verified_this_scan = false;
    // КЛЮЧЕВАЯ identity — CHAIN A (игровой LocalPlayer, live-путь игры):
    // якорь njh (или ake+0x18) → +0xC0 hbu → +0xB0 stn → байт +0x13.
    // Доминирует над камерой и ником — это указатель из самого клиента.
    auto local_actor_resolve = [&](uint64_t ake_obj) {
        uint64_t world = s_njh ? s_njh : (ake_obj ? read_game_u64(ake_obj + 0x18) : 0);
        if (!gptr(world)) return;
        uint64_t hbu = read_game_u64(world + 0xC0);   // <capi>hoj — наш клиент
        uint64_t stn = gptr(hbu) ? read_game_u64(hbu + 0xB0) : 0;   // <rqmc>wxr — наш актёр
        uint32_t mo = gptr(stn) ? (read_game_u32(stn + 0x13) & 0xFF) : 0;
        // диагностика обрыва цепи (раз в 5с): где именно пусто + дамп stn
        static uint64_t s_chainA_log = 0;
        if (GetTickCount64() > s_chainA_log) {
            s_chainA_log = GetTickCount64() + 5000;
            uint8_t sd[32] = {};
            for (int d = 0; d < 32; d++) sd[d] = read_game_u32(stn + 0x10 + d) & 0xFF;
            LOG("[chainA] world=0x%llX hbu=0x%llX stn=0x%llX btem@13=%u | stn+0x10..0x2F: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
                (unsigned long long)world, (unsigned long long)hbu,
                (unsigned long long)stn, mo,
                sd[0],sd[1],sd[2],sd[3],sd[4],sd[5],sd[6],sd[7],
                sd[8],sd[9],sd[10],sd[11],sd[12],sd[13],sd[14],sd[15],
                sd[16],sd[17],sd[18],sd[19],sd[20],sd[21],sd[22],sd[23],
                sd[24],sd[25],sd[26],sd[27],sd[28],sd[29],sd[30],sd[31]);
        }
        if (!gptr(hbu) || !gptr(stn) || mo < 1 || mo > 63) return;
        if (mo != s_myown_log) {
            LOG("[nerest] my_owner=%u (CHAIN A: hbu→stn→btem — игровой LocalPlayer)", mo);
            s_myown_log = mo;
        }
        my_owner = mo;
        chain_a_verified_this_scan = true;
        cwo_owner_ = mo;   // поле «канонический игровой овнер» (переиспользуем)
    };
    uint64_t arr = 0; uint32_t len = 0;
    if (s_njh && !chain(s_njh, &arr, &len)) s_njh = 0;
    if (!s_njh && s_gat && !chain_from_gat(s_gat, &arr, &len)) s_gat = 0;
    local_actor_resolve(0);   // по проверенному якорю; фолбэк из сущностей — ниже
    g_dbg_stage = 2;
    g_dbg_s_njh = s_njh; g_dbg_s_gat = s_gat;
    if (!s_njh && !s_gat) {
        if ((!njh_cands[0] && !njh_cands[1]) || !gptr(gat_class)) {
            set_state("il2cpp-классы не готовы (грузится)");
            in_match_ = false;
            clear_verified_owner();
            return out;   // слоты не заполнены
        }
        g_dbg_stage = 3;
        if (!s_world_scan.active) start_scan(s_world_scan);
        static uint64_t words[0x1000 / sizeof(uint64_t)];
        uint64_t addr = 0;
        uint32_t length = 0;
        begin_scan_slice();
        for (unsigned pages = 0; pages < 512 && !s_njh && !s_gat && scan_time_left(); ++pages) {
            if (!next_page(s_world_scan, addr, length)) break;
            if (!read_game_va(ucr3(), addr, words, length)) continue;
            for (uint32_t i = 0; i < length / sizeof(uint64_t); ++i) {
                const uint64_t cand = addr + i * sizeof(uint64_t);
                if ((njh_cands[0] && words[i] == njh_cands[0]) ||
                    (njh_cands[1] && words[i] == njh_cands[1])) {
                    if (chain(cand, &arr, &len)) { s_njh = cand; break; }
                } else if (gat_class && words[i] == gat_class) {
                    if (chain_from_gat(cand, &arr, &len)) { s_gat = cand; break; }
                } else if (is_ake(words[i])) {
                    // A body can provide the world anchor before a standalone
                    // world object is found. Its fields are validated below.
                    remember_ake(cand);
                    const uint64_t world = read_game_u64(cand + 0x18);
                    if (gptr(world) && chain(world, &arr, &len)) {
                        s_njh = world; s_seed_ake = cand; break;
                    }
                }
            }
        }
        end_scan_slice();
        g_dbg_scan_mb = s_world_scan.bytes >> 20;
        g_dbg_scan_epoch = g_scan_epoch;
        if (s_njh || s_gat) s_world_scan = {};
        if (!s_njh && !s_gat && s_ake_objs.empty()) {
            set_state("ищу мир (порционный скан)");
            in_match_ = false;
            clear_verified_owner();
            return out;
        }
    }
    g_dbg_s_njh = s_njh; g_dbg_s_gat = s_gat; g_dbg_arr = arr; g_dbg_len = len;
    g_dbg_stage = 4;
    in_match_ = true;

    // 3) Player actors: live transform/network root, optional model bounds.
    int rej_netid = 0, rej_stats = 0, rej_view = 0, rej_pos = 0;
    const PatchContext player_context{ucr3(), libunity_base_, game_pid_};
    const auto player_read = [](const PatchContext& context, uint64_t address, void* destination, size_t size) {
        return size <= 0x10000 && read_game_va(context.cr3, address, destination, static_cast<uint32_t>(size));
    };
    const auto read_equipment = [&](Player& player, uint64_t stats) {
        const auto equipment = read_player_equipment(player_context, player.ake_ptr, stats,
                                                    player_read, libunity_alt_, player.local);
        player.armor = equipment.armor;
        player.max_armor = equipment.max_armor;
        player.armor_valid = equipment.armor_valid;
        player.has_helmet = equipment.has_helmet;
        player.helmet_valid = equipment.helmet_valid;
        player.weapon_id = equipment.weapon_id;
        player.weapon_valid = equipment.weapon_valid;
        player.weapon_part = equipment.weapon_part;
        player.weapon_object = equipment.weapon_object;
        player.grenade_throw = equipment.grenade;
    };
    const auto read_position = [&](Player& player) {
        PlayerPosition position{};
        if (!read_actor_position(player_context, player.ake_ptr, position, player_read, libunity_alt_)) return false;
        player.x = position.feet.x; player.y = position.feet.y; player.z = position.feet.z;
        player.head_y = player.y + 1.8f;
        player.jsx_ptr = read_game_u64(player.ake_ptr + AKE_VIEW);
        // Bounds may stop updating with model culling. They provide height
        // only when their center still matches the live movement root.
        const uint64_t array = read_game_u64(player.ake_ptr + AKE_POSARR);
        const uint64_t count = gptr(array) ? read_game_u64(array + ARRAY_LEN) : 0;
        if (count >= 2 && count <= 64) {
            float points[64 * 3]{};
            PlayerBounds bounds{};
            if (read_game_va(ucr3(), array + ARRAY_DATA, points, static_cast<uint32_t>(count * 12)) &&
                player_bounds(points, static_cast<size_t>(count), bounds)) {
                const float dx = bounds.feet.x - player.x, dz = bounds.feet.z - player.z;
                const float height = bounds.head_y - bounds.feet.y;
                if (dx * dx + dz * dz < 1.f && std::fabs(bounds.feet.y - player.y) < .6f &&
                    height >= .6f && height <= 2.5f) player.head_y = player.y + height;
            }
        }
        return true;
    };
    for (uint32_t i = 0; i < len && out.size() < 40; i++) {
        uint64_t ent = read_game_u64(arr + ARRAY_DATA + (uint64_t)i * 8);
        if (!gptr(ent)) continue;
        // netid-четвёрка (ida_research/01): _id u32@0x10, owner u8@0x14,
        // type u8@0x15, instance u16@0x16
        uint32_t eid   = read_game_u32(ent + AKE_NETID);
        uint8_t  owner = read_game_u8(ent + AKE_OWNER);
        uint8_t  etype = read_game_u8(ent + AKE_ETYPE);
        uint16_t inst  = read_game_u16(ent + AKE_INST);
        uint64_t stats = read_game_u64(ent + AKE_STATS);
        uint64_t view  = read_game_u64(ent + AKE_VIEW);
        uint64_t klass = read_game_u64(ent);
        if (verbose && i < 6)
            LOG("[nerest] ent[%u]=0x%llX klass%s owner=%u type=%u inst=%u stats=0x%llX view=0x%llX",
                i, (unsigned long long)ent, is_ake(klass) ? "=ake" : "!",
                owner, etype, inst, (unsigned long long)stats, (unsigned long long)view);
        // The world list also contains weapons and match objects. Their fields
        // can look like HP/positions; only player actors have a humanoid rig.
        if (!is_ake(klass) || etype != 1 || owner >= 64 || inst < 1) {
            rej_netid++; continue;
        }
        if (!gptr(stats)) { rej_stats++; continue; }
        // Renderer/view creation can be deferred for distant actors. Their
        // network actor, health and movement components remain authoritative.

        Player p{};
        p.ake_ptr = ent;
        p.guest_pid = game_pid_;
        p.team = (int)(read_game_u8(ent + AKE_TEAM) & 3);   // флаги jqli: младшие 2 бита
        p.owner = owner;
        p.inst = inst;
        // объектная identity: камера сидит на конкретном ake-объекте,
        // stale-дубликаты того же слота SELF-ом не метятся
        p.local = my_owner != 0 && owner == (my_owner & 0xFF) &&
                  (nick_ident || identity_ptr_ == 0 || ent == identity_ptr_);
        p.health_valid = read_game_va(ucr3(), stats + YLW_U16, &p.hp, sizeof(p.hp));
        read_equipment(p, stats);
        p.alive = p.hp > 0;

        if (!read_position(p)) { rej_pos++; continue; }

        if (verbose && i < 6) {
            float hpf = 0;
            read_game_va(ucr3(), stats + YLW_FLOAT, &hpf, 4);
            LOG("[nerest] ent[%u] → team=%d local=%d hp=%u hpF=%.0f pos=(%.1f %.1f %.1f) src=%d",
                i, p.team, (int)p.local, (unsigned)p.hp, hpf, p.x, p.y, p.z, 3);
        }
        out.push_back(p);
    }
    if (verbose)
        LOG("[nerest] сущностей: %zu из %u (отказ: netid=%d stats=%d view=%d pos=%d)",
            out.size(), len, rej_netid, rej_stats, rej_view, rej_pos);
    char st[112];
    // ---- ФОЛБЭК: список мира пуст/чужой — ПРЯМОЙ СКАН ПО КЛАССУ ake ----
    if (out.empty() && in_match_ && (ake_cands[1] || ake_cands[0])) {
        uint64_t ake_cls = ake_cands[1] ? ake_cands[1] : ake_cands[0];
        // игра маплит 2 копии libunity → у одного типа ДВА Il2CppClass;
        // игроки делятся между ними — ищем/валидируем ОБА
        uint64_t ake_cls2 = (ake_cands[0] && ake_cands[0] != ake_cls) ? ake_cands[0] : 0;
        if (!s_ake_scan.active && tick_ms >= s_next_ake_scan_ms) start_scan(s_ake_scan);
        if (s_ake_scan.active) {
            static uint64_t words[0x1000 / sizeof(uint64_t)];
            uint64_t address = 0;
            uint32_t length = 0;
            begin_scan_slice();
            for (unsigned pages = 0; pages < 512 && scan_time_left(); ++pages) {
                if (!next_page(s_ake_scan, address, length)) {
                    s_next_ake_scan_ms = tick_ms + 24000;
                    break;
                }
                if (!read_game_va(ucr3(), address, words, length)) continue;
                for (uint32_t i = 0; i < length / sizeof(uint64_t); ++i)
                    if (words[i] == ake_cls || (ake_cls2 && words[i] == ake_cls2))
                        remember_ake(address + i * sizeof(uint64_t));
            }
            end_scan_slice();
        }
        // ---- ЦЕПЬ СУЩНОСТЕЙ (agent3, live-verified): seed ake → +0x18 njh →
        // +0x40 gat → +0x30 gzx → +0x18 yjk → +0x10 krm[] — полный ЖИВОЙ список
        // всех инкарнаций по указателям. Протектор трогает только статику —
        // внутрикучные ссылки целы. Скан кучи остаётся лишь для поиска seed. ----
        auto gq = [](uint64_t v) { return v >= 0x100000000ULL && v < 0x7FFFFFFFFFFFULL; };
        auto k_ok = [&](uint64_t k) { return k == ake_cls || (ake_cls2 && k == ake_cls2); };
        if (s_seed_ake && !k_ok(read_game_u64(s_seed_ake))) s_seed_ake = 0;
        if (!s_seed_ake)
            for (uint64_t o : s_ake_objs)
                if (k_ok(read_game_u64(o))) { s_seed_ake = o; break; }
        bool chain_alive = false;
        // до 4 кандидатов-сидов: у части сущностей ake+0x18=0 (мёртвое состояние)
        int seed_tries = 0;
        for (uint64_t seed : s_ake_objs) {
            if (chain_alive || seed_tries >= 12) break;
            if (!k_ok(read_game_u64(seed))) continue;
            uint64_t njh_i = read_game_u64(seed + 0x18);
            // трупы/призраки с пустым world съедали попытки — пропускаем
            // их БЕЗ счёта (попытка тратится только на валидный world)
            if (!gq(njh_i)) {
                if (gq(s_njh_live)) njh_i = s_njh_live;
                else continue;
            }
            seed_tries++;
            s_seed_ake = seed;
            uint64_t gat_i = gq(njh_i) ? read_game_u64(njh_i + 0x40) : 0;
            uint64_t gzx_p = gq(gat_i) ? read_game_u64(gat_i + 0x30) : 0;
            uint64_t yjk_p = gq(gzx_p) ? read_game_u64(gzx_p + 0x18) : 0;
            uint64_t arr_c = gq(yjk_p) ? read_game_u64(yjk_p + LIST_ITEMS) : 0;
            uint32_t len_c = gq(arr_c) ? read_game_u32(yjk_p + LIST_COUNT) : 0;
            if (len_c < 1 || len_c > 200) continue;
            static std::vector<uint64_t> s_chain_objs;
            s_chain_objs.clear();
            int valid_akes = 0;
            for (uint32_t ci = 0; ci < len_c; ci++) {
                uint64_t e = read_game_u64(arr_c + ARRAY_DATA + (uint64_t)ci * 8);
                if (!gq(e)) continue;
                s_chain_objs.push_back(e);
                if (k_ok(read_game_u64(e))) valid_akes++;
            }
            if (s_chain_objs.size() >= 2 && valid_akes >= 2) {
                chain_alive = true;
                s_ake_objs = s_chain_objs;
                s_ake_scan = {};
                s_next_ake_scan_ms = tick_ms + 24000;
                s_njh_live = njh_i;
                if (s_njh != njh_i) {
                    s_njh = njh_i;
                    LOG("[nerest] ЦЕПЬ: njh=0x%llX сущностей %u (валидных %d)",
                        (unsigned long long)njh_i, len_c, valid_akes);
                }
                break; // Replacing s_ake_objs invalidates this range-for iterator.
            }
        }
        int ake_rej = 0, klass_fail = 0;
        for (uint64_t obj : s_ake_objs) {
            if (out.size() >= 48) break;
            {
            uint64_t kobj = read_game_u64(obj);
            if (kobj != ake_cls && kobj != ake_cls2) { ake_rej++; klass_fail++; continue; }
        }
            uint8_t owner = read_game_u8(obj + AKE_OWNER);
            uint8_t etype = read_game_u8(obj + AKE_ETYPE);
            uint16_t inst = read_game_u16(obj + AKE_INST);
            uint64_t stats = read_game_u64(obj + AKE_STATS);
            uint64_t view = read_game_u64(obj + AKE_VIEW);
            if (owner >= 64 || inst < 1 || etype != 1 || !gptr(stats)) {
                ake_rej++;
                continue;
            }
            Player p2{};
            p2.ake_ptr = obj;
            p2.guest_pid = game_pid_;
            p2.owner = owner;
            p2.inst = inst;
            p2.local = (my_owner != 0 && owner == (my_owner & 0xFF) &&
                        (nick_ident || identity_ptr_ == 0 || obj == identity_ptr_));
            p2.team = (int)(read_game_u8(obj + AKE_TEAM) & 3);
            {
                float yw = 0;
                read_game_va(ucr3(), stats + 0x20, &yw, 4);
                p2.yaw = fmodf(fmodf(yw, 360.f) + 360.f, 360.f);
            }
            p2.health_valid = read_game_va(ucr3(), stats + YLW_U16, &p2.hp, sizeof(p2.hp));
            read_equipment(p2, stats);
            p2.alive = p2.hp > 0;
            if (!read_position(p2)) { ake_rej++; continue; }

            out.push_back(p2);
            if (verbose)
                LOG("[nerest] ake-obj 0x%llX o=%u i=%u team=%d hp=%u pos=(%.1f,%.1f,%.1f)",
                    (unsigned long long)obj, owner, inst, p2.team, p2.hp,
                    p2.x, p2.y, p2.z);
        }
        // живость матча: сущности обязаны двигаться/менять HP. В лобби объекты-
        // призраки прошлого матча лежат в куче с валидными полями, но ЗАМЕРЛИ.
        static uint64_t s_prev_id[24]; static float s_prev_p[24][3]; static uint16_t s_prev_hp[24];
        static int s_prev_n = 0;
        static uint64_t s_history_epoch = 0, s_unchanged_since = 0;
        static uint64_t s_moved_id[64]; static int s_moved_n = 0;
        if (s_history_epoch != g_scan_epoch) {
            s_history_epoch = g_scan_epoch;
            s_prev_n = 0; s_moved_n = 0; s_unchanged_since = 0;
        }
        bool spawned = out.size() != static_cast<size_t>(s_prev_n);
        int changed = 0;
        for (auto& p2 : out) {
            bool existed = false;
            for (int k = 0; k < s_prev_n; k++)
                if (s_prev_id[k] == p2.ake_ptr) {
                    existed = true;
                    float dx = s_prev_p[k][0] - p2.x, dy = s_prev_p[k][1] - p2.y,
                          dz = s_prev_p[k][2] - p2.z;
                    if (std::fabs(dx) + std::fabs(dy) + std::fabs(dz) > 0.05f ||
                        s_prev_hp[k] != p2.hp)
                        changed++;
                    break;
                }
            if (!existed) spawned = true;
        }
        s_prev_n = 0;
        for (auto& p2 : out) {
            if (s_prev_n >= 24) break;
            s_prev_id[s_prev_n] = p2.ake_ptr;
            s_prev_p[s_prev_n][0] = p2.x; s_prev_p[s_prev_n][1] = p2.y;
            s_prev_p[s_prev_n][2] = p2.z; s_prev_hp[s_prev_n] = p2.hp;
            s_prev_n++;
        }
        if (changed > 0) {
            s_unchanged_since = 0;
            for (auto& p2 : out) {
                bool known = false;
                for (int k = 0; k < s_moved_n; k++)
                    if (s_moved_id[k] == p2.ake_ptr) { known = true; break; }
                if (!known && s_moved_n < 64) s_moved_id[s_moved_n++] = p2.ake_ptr;
            }
        }
        // смена эпохи: большинство «двигавшихся» объектов исчезло — матч кончился
        int present = 0;
        for (int k = 0; k < s_moved_n; k++)
            for (auto& p2 : out)
                if (s_moved_id[k] == p2.ake_ptr) { present++; break; }
        if (s_moved_n > 0 && present * 2 < s_moved_n) {
            s_moved_n = 0;
            s_unchanged_since = 0;
            LOG("[nerest] смена эпохи: объекты прошлого матча ушли");
        }
        if (!out.empty() && changed == 0 && s_moved_n == 0 && !spawned) {
            if (!s_unchanged_since) s_unchanged_since = tick_ms;
        } else s_unchanged_since = 0;
        if (s_unchanged_since && tick_ms - s_unchanged_since > 25000) {
            // 25с: список стабилен, НИКТО НИ РАЗУ не шевелился — призраки лобби
            s_unchanged_since = 0;
            s_ake_objs.clear();
            s_prev_n = 0;
            s_moved_n = 0;
            s_ake_scan = {};
            s_next_ake_scan_ms = tick_ms + 2000;
            in_match_ = false;
            out.clear();
            clear_verified_owner();
            // Keep the last actor identity through the lobby. The heap scan
            // can rediscover the same frozen actors after its next 25-second
            // timeout; resetting here would log them as new HP observations.
            set_state("НЕ В МАТЧЕ (лобби)");
            LOG("[nerest] ЛОББИ: сущности-призраки замерли навсегда");
            return out;
        }
        // The live list refreshes every tick. If it breaks during respawn,
        // resume discovery promptly without dropping current valid players.
        if (klass_fail > 0)
            s_next_ake_scan_ms = (std::min)(s_next_ake_scan_ms, tick_ms + 200);
        for (auto& q : out)
            if (q.hp == 0) {
                s_next_ake_scan_ms = (std::min)(s_next_ake_scan_ms, tick_ms + 200);
                break;
            }
        static uint64_t s_ake_log = 0;
        if (GetTickCount64() - s_ake_log >= 5000) {
            s_ake_log = GetTickCount64();
            LOG("[nerest] СКАН-AKE: объектов %zu, сущностей %zu (отказ %d, мёртв %d, движ %d)",
                s_ake_objs.size(), out.size(), ake_rej, klass_fail, changed);
        }
    }

    // ---- дедуп по owner: смерть спавнит НОВЫЙ ake-объект, старый (труп)
    // остаётся в куче до конца раунда → «новый игрок» в списке. Один слот =
    // один игрок: оставляем объект с максимальным instance (текущее тело),
    // при равенстве приоритет у объекта, на котором стоит камера (identity) ----
    if (out.size() > 1) {
        int slot_idx[64];
        for (int i = 0; i < 64; i++) slot_idx[i] = -1;
        std::vector<Player> ded;
        ded.reserve(out.size());
        for (auto& p : out) {
            if (p.owner >= 64) { ded.push_back(p); continue; }
            int j = slot_idx[p.owner];
            if (j < 0) {
                slot_idx[p.owner] = (int)ded.size();
                ded.push_back(p);
                continue;
            }
            Player& keep = ded[j];
            bool replace = p.inst > keep.inst ||
                (p.inst == keep.inst && identity_ptr_ && p.ake_ptr == identity_ptr_);
            if (replace) keep = p;
        }
        static uint64_t last_dedup_log = 0;
        if (ded.size() < out.size() && GetTickCount64() - last_dedup_log > 5000) {
            last_dedup_log = GetTickCount64();
            LOG("[nerest] dedup owners: %zu -> %zu", out.size(), ded.size());
        }
        out.swap(ded);
    }
    // НИКИ ПО СЛОТАМ: карта строится актёрами (build_actor_map) — слоты
    // точные (stn.btem == OwnerId), подвязка честная
    for (auto& p : out)
        if (p.owner < 64 && s_owner_nick[p.owner][0])
            strncpy_s(p.nick, s_owner_nick[p.owner], _TRUNCATE);
    // CHAIN A повторно (якорь мог отсутствовать в начале прохода)
    if (!chain_a_verified_this_scan)
        for (size_t ci = 0; ci < out.size() && ci < 4 &&
                            !chain_a_verified_this_scan; ci++)
            local_actor_resolve(out[ci].ake_ptr);
    if (!chain_a_verified_this_scan && cwo_owner_) {
        const auto stamp = verified_owner_stamp_.load(std::memory_order_acquire);
        const auto ms = stamp >> 8;
        const auto now = GetTickCount64();
        const bool owner_present = std::any_of(out.begin(), out.end(),
            [&](const Player& player) { return player.owner == cwo_owner_; });
        if (!owner_present || !ms || now < ms || now - ms > 120)
            clear_verified_owner();
    }
    // ---- IDENTITY: прямой приоритет (голосование убрано — CWO оказался
    // неткод-константой): A) игровой LocalPlayer hbu→stn→btem;
    // B) kgqz снапшота (серверная истина); C) камера (VP на теле);
    // D) ник (косметика). A и B — сами механизмы игры, им верим. ----
    {
        uint32_t a = cwo_owner_ ? (cwo_owner_ & 0xFF) : 0;
        uint32_t b = s_kgqz_owner;
        uint32_t cam = identity_hint_ ? (identity_hint_ & 0xFF) : 0;
        uint32_t nick = known_owner_ ? (known_owner_ & 0xFF) : 0;
        uint32_t my = 0;
        const char* src_tag = "нет";
        if (a)                     { my = a;    src_tag = "A: игровой LocalPlayer"; }
        else if (b)                { my = b;    src_tag = "B: kgqz снапшота"; }
        else if (cam)              { my = cam;  src_tag = "камера (VP)"; }
        else if (nick)             { my = nick; src_tag = "ник"; }
        if (my) {
            static uint32_t s_vote_log = 0xFFFFFFFF;
            static const char* s_vote_tag = "";
            if (my != s_vote_log || strcmp(s_vote_tag, src_tag) != 0) {
                s_vote_log = my; s_vote_tag = src_tag;
                LOG("[nerest] identity: owner=%u (%s) [A=%u B=%u кам=%u ник=%u]",
                    my, src_tag, a, b, cam, nick);
            }
            for (auto& p : out)
                p.local = (p.owner == (my & 0xFF));
            // команда — из СВОЕЙ сущности (ake+0x90 jqli), не из CWO
            for (auto& p : out)
                if (p.local) { my_team_ = p.team; break; }
        }
    }

    // ---- АКТЁРЫ: ники по слотам + identity по нику (дёшево, каждые ~3с) ----
    {
        static uint64_t s_actor_tick = 0;
        static int s_actor_fails = 0;
        if (g_dbg_ticks >= s_actor_tick && !out.empty()) {
            s_actor_tick = g_dbg_ticks + 30;
            if (build_actor_map(out[0].ake_ptr) >= 2) {
                s_actor_fails = 0;
                if (local_nick_[0]) {
                    uint32_t found = 0;
                    for (int i = 0; i < 64; i++)
                        if (s_owner_nick[i][0] && !_stricmp(s_owner_nick[i], local_nick_)) {
                            found = (uint32_t)i; break;
                        }
                    if (found != known_owner_) {
                        known_owner_ = found;
                        if (found) LOG("[nerest] identity по нику: owner=%u (%s)", found, local_nick_);
                    }
                }
            } else if (++s_actor_fails >= 10) {
                // Preserve fast player snapshots; broad nickname scans are
                // diagnostic-only. The overlay can show owner IDs meanwhile.
                reread_nick_map();
            }
        }
    }

    if (out.empty()) {
        in_match_ = false;
        clear_verified_owner();
        set_state("НЕ В МАТЧЕ (лобби)");
    } else {
        std::array<health_transition_probe::Sample, 64> hp_samples{};
        std::size_t hp_count = 0;
        for (const auto& player : out)
            if (player.owner < hp_samples.size() && player.ake_ptr &&
                hp_count < hp_samples.size())
                hp_samples[hp_count++] = {
                    player.owner, player.inst, player.ake_ptr, player.hp,
                    player.health_valid
                };
        const uint64_t host_ms = GetTickCount64();
        s_hp_transitions.observe(game_pid_, g_scan_epoch, host_ms,
                                 hp_samples.data(), hp_count,
                                 [&](const health_transition_probe::Event& event) {
            const char* kind = "unknown";
            switch (event.kind) {
            case health_transition_probe::Kind::appear: kind = "appear"; break;
            case health_transition_probe::Kind::change: kind = "change"; break;
            case health_transition_probe::Kind::disappear: kind = "disappear"; break;
            case health_transition_probe::Kind::respawn: kind = "respawn"; break;
            case health_transition_probe::Kind::replace: kind = "replace"; break;
            case health_transition_probe::Kind::reappear: kind = "reappear"; break;
            }
            const auto& before = event.before;
            const auto& after = event.after;
            const unsigned owner = event.kind == health_transition_probe::Kind::disappear
                ? before.owner : after.owner;
            LOG("[hp-trace] kind=%s host_ms=%llu pid=%u epoch=%llu owner=%u "
                "old_inst=%u old_actor=0x%llX old_hp=%d "
                "new_inst=%u new_actor=0x%llX new_hp=%d",
                kind, (unsigned long long)host_ms, game_pid_,
                (unsigned long long)g_scan_epoch, owner,
                before.instance, (unsigned long long)before.actor,
                before.health_valid ? (int)before.hp : -1,
                after.instance, (unsigned long long)after.actor,
                after.health_valid ? (int)after.hp : -1);
        });
        // The overlay radar already consumes this snapshot. The legacy full
        // LastSeen scan/write loop must not block players or weapon updates.
        size_t alive_n = 0;
        for (auto& q : out) if (q.hp > 0) alive_n++;
        snprintf(st, sizeof(st), "В МАТЧЕ: игроков %zu (живых %zu)",
                 out.size(), alive_n);
        set_state(st);
    }
    // Publish the authoritative owner only with a completed player snapshot.
    // A Chain-A read near scan entry alone may refer to a departing world.
    if (in_match_ && chain_a_verified_this_scan && cwo_owner_ >= 1 &&
        cwo_owner_ <= 63) {
        const auto matching = std::count_if(out.begin(), out.end(),
            [&](const Player& player) {
                return player.owner == cwo_owner_ && player.local &&
                    player.ake_ptr && player.alive && player.hp;
            });
        if (matching == 1) {
            verified_owner_stamp_.store((GetTickCount64() << 8) | cwo_owner_,
                                        std::memory_order_release);
        } else {
            clear_verified_owner();
        }
    }
    return out;
}

} // namespace nerest
} // namespace so2
