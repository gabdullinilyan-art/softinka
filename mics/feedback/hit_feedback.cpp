// hit_feedback.cpp — события от guest hooks проходят через worker и
// ограниченную очередь к ImGui render thread. Исходящий HitRequest даёт только
// геометрию; клиентский DamageData запускает маркер, частицы, лог и звук.
// Сам DamageData ещё не доказывает принятие попадания сервером.
#include "mics/feedback/hit_feedback.hpp"
#include "mics/feedback/hitsound_assets.hpp"
#include "features/features.hpp"
#include "mics/feedback/hit_hooks.hpp"
#include "game/game_data.hpp"
#include "game/nerest_engine.hpp"
#include "game/player_skeleton.hpp"
#include "game/player_equipment.hpp"
#include "visuals/camera/camera_projection.hpp"
#include "core/common.hpp"
#include "visuals/render/renderer.hpp"

#include "imgui.h"

#include <mmsystem.h>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <array>
#include <cfloat>

namespace so2::hit_feedback {

// ---------------------------------------------------------------- звук
// The supplied samples are embedded as PCM. The dedicated audio worker owns
// each WAV buffer until synchronous playback completes.
enum : uint32_t {
    kMarkers = 1u, kSound = 2u, kTracers = 4u, kMineOnly = 8u,
    kLogs = 16u, kParticles = 32u, kDeathEffect = 64u, kDeathRing = 128u
};
static std::atomic<uint32_t> g_feedback_flags{kMarkers | kSound | kTracers | kMineOnly};
static std::atomic<float> g_feedback_volume{0.5f};
static std::atomic<int> g_feedback_hit_style{1};
static std::atomic<int> g_feedback_kill_style{4};

static bool log_sample(uint64_t count) {
    return count <= 4 || (count & (count - 1)) == 0;
}

struct SoundRequest { uint64_t born_ms; bool kill, headshot; float volume; int style; };
static std::mutex g_sound_mutex;
static std::condition_variable g_sound_cv;
static std::deque<SoundRequest> g_sound_requests;
static std::thread* g_sound_worker = nullptr;
static bool g_sound_stop = true;

static void sound_loop() {
    static uint64_t attempted = 0, stale = 0;
    for (;;) {
        SoundRequest request{};
        {
            std::unique_lock<std::mutex> lock(g_sound_mutex);
            g_sound_cv.wait(lock, [] { return g_sound_stop || !g_sound_requests.empty(); });
            if (g_sound_stop) return;
            request = g_sound_requests.front();
            g_sound_requests.pop_front();
        }
        const uint64_t now = GetTickCount64();
        if (now < request.born_ms || now-request.born_ms > 180) {
            if (log_sample(++stale))
                LOG("[hits] sound skipped: stale count=%llu",
                    static_cast<unsigned long long>(stale));
            continue;
        }
        const std::vector<uint8_t> wav = hitsound_assets::make_wav(
            request.style, request.volume);
        const BOOL played = !wav.empty() && PlaySoundA(
            reinterpret_cast<LPCSTR>(wav.data()), nullptr,
                                       SND_MEMORY | SND_SYNC | SND_NODEFAULT);
        const DWORD error = played ? 0 : GetLastError();
        ++attempted;
        if (!played || log_sample(attempted))
            LOG("[hits] PlaySoundA sync count=%llu success=%d error=%lu kill=%d head=%d style=%d volume=%.2f",
                static_cast<unsigned long long>(attempted), int(played), error,
                int(request.kill), int(request.headshot), request.style,
                request.volume);
    }
}

static void play(bool kill, bool headshot) {
    static std::atomic<uint64_t> disabled{0};
    if (!(g_feedback_flags.load(std::memory_order_acquire) & kSound)) {
        const uint64_t count = disabled.fetch_add(1, std::memory_order_relaxed) + 1;
        if (log_sample(count))
            LOG("[hits] sound skipped: disabled count=%llu",
                static_cast<unsigned long long>(count));
        return;
    }
    std::lock_guard<std::mutex> lock(g_sound_mutex);
    if (g_sound_stop) return;
    // A kill sound supersedes delayed ticks. Keep the queue short during a
    // spray; stale sounds are dropped again by sound_loop before playback.
    if (kill) g_sound_requests.clear();
    if (g_sound_requests.size() >= 4) g_sound_requests.pop_front();
    g_sound_requests.push_back({GetTickCount64(),kill,headshot,
        g_feedback_volume.load(std::memory_order_acquire),
        kill ? g_feedback_kill_style.load(std::memory_order_acquire)
             : g_feedback_hit_style.load(std::memory_order_acquire)});
    g_sound_cv.notify_one();
}

void test_sound(bool kill) { play(kill, !kill); }

// ---------------------------------------------------------------- имена
// Игровая нумерация HumanBodyBones (player_skeleton.hpp).
static bool bone_is_head(int id) { return id == 10 || id == 9; }

static const char* bone_region(int id) {
    if (id == 10 || id == 9) return "head";
    if ((id >= 1 && id <= 6) || id == 19 || id == 20) return "leg";
    if (id >= 21 && id <= 53) return "hand";
    if (id >= 11 && id <= 18) return "arm";
    return "body";
}

static void format_hit_text(char out[128], const char* victim, int damage,
                            int bone, bool kill, uint16_t weapon_id) {
    const char* weapon = nerest::player_weapon_name(static_cast<uint8_t>(weapon_id));
    char name[49]{};
    size_t used = 0;
    if (victim) {
        const auto* p = reinterpret_cast<const unsigned char*>(victim);
        while (*p && used < sizeof(name)-1) {
            const size_t bytes = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 :
                                 (*p & 0xF0) == 0xE0 ? 3 :
                                 (*p & 0xF8) == 0xF0 ? 4 : 1;
            if (used + bytes >= sizeof(name)) break;
            bool complete = true;
            for (size_t index = 1; index < bytes; ++index)
                if (!p[index] || (p[index] & 0xC0) != 0x80) complete = false;
            if (!complete) break;
            if (*p < 32 || *p == 127) name[used++] = ' ';
            else for (size_t index = 0; index < bytes; ++index)
                name[used++] = static_cast<char>(p[index]);
            p += bytes;
        }
    }
    if (!name[0]) strcpy(name, "Player");
    snprintf(out, 128, "hit %s's %s for %d dmg%s%s%s", name,
             bone_region(bone), damage, kill ? "  KILL" : "",
             weapon ? "  [" : "", weapon ? weapon : "");
    if (weapon) {
        const size_t length = strlen(out);
        if (length < 127) { out[length] = ']'; out[length + 1] = 0; }
    }
}

// game bone id -> BodyBone (обратная карта kHumanBodyBoneIds)
static nerest::BodyBone bone_to_body(int id) {
    using B = nerest::BodyBone;
    switch (id) {
    case 0: return B::hips;    case 7: return B::spine;
    case 8: return B::chest;   case 54: return B::upper_chest;
    case 9: return B::neck;    case 10: return B::head;
    case 11: return B::left_shoulder;   case 13: return B::left_upper_arm;
    case 15: return B::left_lower_arm;  case 17: return B::left_hand;
    case 12: return B::right_shoulder;  case 14: return B::right_upper_arm;
    case 16: return B::right_lower_arm; case 18: return B::right_hand;
    case 1: return B::left_upper_leg;   case 3: return B::left_lower_leg;
    case 5: return B::left_foot;        case 2: return B::right_upper_leg;
    case 4: return B::right_lower_leg;  case 6: return B::right_foot;
    default: return B::chest;
    }
}

// ---------------------------------------------------------------- состояние
struct Marker {           // всплывающая 3D-метка урона
    Vector3 pos; uint64_t born_ms; int damage; bool head, kill;
};
struct LogEntry {         // строка центрированного hit log'а
    uint64_t born_ms; char text[128]; bool head, kill;
};
struct Tracer {           // линия выстрела
    Vector3 a, b; uint64_t born_ms; bool hit;
};
struct PendingHit {       // ghiz-событие, ждущее DamageData
    hits::HitEvent ev; bool done;
};

enum class VisualKind : uint8_t { reset, tracer, marker, log };
struct VisualEvent {
    VisualKind kind{};
    uint64_t born_ms = 0;
    Vector3 a{}, b{};
    int damage = 0;
    bool head = false, kill = false;
    bool local_tracer = false;
    char text[128]{};
};

// Hit hooks and audio run on a worker. ImGui state is owned exclusively by
// the render thread; only bounded, value-only events cross this mutex.
static std::mutex g_visual_queue_mutex;
static std::deque<VisualEvent> g_visual_queue;
static std::atomic<uint64_t> g_queued_tracers{0}, g_queued_markers{0};
static std::atomic<uint64_t> g_queued_logs{0}, g_dropped_visuals{0};
static std::atomic<uint64_t> g_rendered_frames{0};
static std::atomic<uint32_t> g_active_tracers{0}, g_active_markers{0}, g_active_logs{0};
static void queue_visual(VisualEvent event) {
    std::lock_guard<std::mutex> lock(g_visual_queue_mutex);
    if (g_visual_queue.size() >= 96) {
        g_visual_queue.pop_front();
        g_dropped_visuals.fetch_add(1, std::memory_order_relaxed);
    }
    g_visual_queue.push_back(event);
    switch (event.kind) {
    case VisualKind::reset: break;
    case VisualKind::tracer: g_queued_tracers.fetch_add(1,std::memory_order_relaxed); break;
    case VisualKind::marker: g_queued_markers.fetch_add(1,std::memory_order_relaxed); break;
    case VisualKind::log: g_queued_logs.fetch_add(1,std::memory_order_relaxed); break;
    }
}

static std::deque<Marker>   g_markers;
static std::deque<LogEntry> g_logs;
static std::deque<Tracer>   g_tracers;
static std::deque<PendingHit> g_pending;
static std::unordered_map<uint32_t, const nerest::Player*> g_by_owner;

static constexpr uint64_t kMarkerLife = 1100, kLogLife = 6000;
static constexpr uint64_t kTracerLifeHit = 260, kTracerLifeShot = 170;
static constexpr uint64_t kMatchWindow = 300;

static void push_log(const char* text, bool head, bool kill) {
    if (g_logs.size() >= 8) g_logs.pop_front();
    LogEntry e{}; e.born_ms = GetTickCount64(); e.head = head; e.kill = kill;
    strncpy(e.text, text, sizeof(e.text) - 1);
    g_logs.push_back(e);
    VisualEvent event{};
    event.kind = VisualKind::log;
    event.born_ms = e.born_ms;
    event.head = head;
    event.kill = kill;
    strncpy(event.text, e.text, sizeof(event.text) - 1);
    queue_visual(event);
}

static void push_tracer(Vector3 origin, Vector3 impact, uint64_t now, bool hit,
                        bool local_tracer) {
    if (!camera_projection::finite(origin) || !camera_projection::finite(impact) ||
        len3(impact - origin) < .01f || len3(impact - origin) > 1000.f) return;
    if (g_tracers.size() >= 24) g_tracers.pop_front();
    g_tracers.push_back({origin, impact, now, hit});
    VisualEvent event{};
    event.kind = VisualKind::tracer;
    event.born_ms = now;
    event.a = origin;
    event.b = impact;
    event.head = hit;
    event.local_tracer = local_tracer;
    queue_visual(event);
}

static void push_marker(Vector3 point, uint64_t now, int damage,
                        bool head, bool kill) {
    if (!camera_projection::finite(point) || damage <= 0 || damage > 4095) return;
    if (g_markers.size() >= 12) g_markers.pop_front();
    g_markers.push_back({point, now, damage, head, kill});
    VisualEvent event{};
    event.kind = VisualKind::marker;
    event.born_ms = now;
    event.a = point;
    event.damage = damage;
    event.head = head;
    event.kill = kill;
    queue_visual(event);
}

static const char* victim_name(uint8_t owner) {
    auto it = g_by_owner.find(owner);
    if (it != g_by_owner.end() && it->second->nick[0]) return it->second->nick;
    const char* n = nerest::owner_nick(owner);
    if (n && n[0]) return n;
    static char fallback[16];
    snprintf(fallback, sizeof(fallback), "slot %u", (unsigned)owner);
    return fallback;
}

// ---------------------------------------------------------------- independent event/audio worker
static void process() {
    const uint64_t now = GetTickCount64();
    static uint64_t tracer_local = 0, tracer_no_owner = 0;
    static uint64_t tracer_other_owner = 0, tracer_far = 0;
    static uint64_t damage_local = 0, damage_no_owner = 0;
    static uint64_t damage_other_owner = 0;
    static uint32_t last_pid = 0;
    static uint32_t last_verified_owner = 0;
    static uint64_t last_local_actor = 0;
    static uint16_t last_local_inst = 0;
    const uint32_t pid = nerest::g_engine.game_pid();
    if (pid != last_pid || !nerest::g_engine.in_match()) {
        g_markers.clear(); g_logs.clear(); g_tracers.clear(); g_pending.clear();
        if (pid != last_pid || last_pid) {
            std::lock_guard<std::mutex> lock(g_visual_queue_mutex);
            g_visual_queue.clear();
        }
        last_pid = pid;
    }

    // --- актуальный снапшот игроков: имена, HP, кости, мой owner ---
    uint64_t published_ms = 0;
    bool published_in_match = false;
    const auto players = nerest::cached_players(&published_ms,&published_in_match);
    const uint32_t verified_owner = nerest::g_engine.verified_local_owner();
    const bool fresh_snapshot = published_in_match && published_ms &&
        now >= published_ms && now-published_ms <= 120;
    uint32_t my_owner = 0;
    uint64_t my_actor = 0;
    uint16_t my_inst = 0;
    Vector3 my_pos{0,0,0}; float my_head = 0.f; bool have_me = false;
    g_by_owner.clear();
    for (const auto& p : players) {
        if (!fresh_snapshot || p.guest_pid != pid || !p.ake_ptr || !p.inst)
            continue;
        g_by_owner[p.owner] = &p;
        if (verified_owner && p.owner == verified_owner && p.local &&
            p.alive && p.hp > 0) {
            my_owner = p.owner;
            my_actor = p.ake_ptr;
            my_inst = p.inst;
            my_pos = { p.x, p.y, p.z };
            my_head = p.head_y > p.y ? p.head_y : p.y + 1.62f;
            have_me = true;
        }
    }
    if (!my_owner) {
        // Unknown identity cannot make an old HitRequest authoritative again.
        g_pending.clear();
    } else if (my_owner != last_verified_owner || my_actor != last_local_actor ||
               my_inst != last_local_inst) {
        g_pending.clear(); g_tracers.clear(); g_markers.clear(); g_logs.clear();
        {
            std::lock_guard<std::mutex> lock(g_visual_queue_mutex);
            g_visual_queue.clear();
        }
        VisualEvent reset{};
        reset.kind = VisualKind::reset;
        reset.born_ms = now;
        queue_visual(reset);
        last_verified_owner = my_owner;
        last_local_actor = my_actor;
        last_local_inst = my_inst;
    }
    const Vector3 my_eye{ my_pos.x, my_head - 0.15f, my_pos.z };

    // --- события от детуров ---
    std::vector<hits::HitEvent> ev_hits;
    std::vector<hits::DamageEvent> ev_dmgs;
    std::vector<hits::TracerEvent> ev_tracers;
    hits::poll(ev_hits, ev_dmgs, ev_tracers);
    if (!nerest::g_engine.in_match()) return;

    // A known producer owner is authoritative. Only ownerless native events
    // use proximity to the verified local eye as a fallback.
    const uint32_t flags = g_feedback_flags.load(std::memory_order_acquire);
    if (flags & kTracers) {
        for (const auto& t : ev_tracers) {
            const bool local_tracer = t.producer_owner
                ? my_owner && t.producer_owner == my_owner
                : have_me && len3(t.start - my_eye) <= 4.f;
            if (flags & kMineOnly) {
                if (t.producer_owner) {
                    if (!my_owner) {
                        const uint64_t count = ++tracer_no_owner;
                        if (log_sample(count))
                            LOG("[hits] tracer skipped: no local owner count=%llu packet_owner=%u players=%zu",
                                static_cast<unsigned long long>(count), t.producer_owner,
                                players.size());
                        continue;
                    }
                    if (t.producer_owner != my_owner) {
                        const uint64_t count = ++tracer_other_owner;
                        if (log_sample(count))
                            LOG("[hits] tracer skipped: other owner count=%llu packet_owner=%u local_owner=%u",
                                static_cast<unsigned long long>(count), t.producer_owner, my_owner);
                        continue;
                    }
                } else if (!have_me || len3(t.start - my_eye) > 4.f) {
                    const uint64_t count = ++tracer_far;
                    if (log_sample(count))
                        LOG("[hits] tracer skipped: unknown owner/far start count=%llu local_owner=%u have_actor=%d",
                            static_cast<unsigned long long>(count), my_owner, (int)have_me);
                    continue;
                }
            }
            const uint64_t local_count = ++tracer_local;
            if (log_sample(local_count))
                LOG("[hits] tracer accepted count=%llu packet_owner=%u local_owner=%u",
                    static_cast<unsigned long long>(local_count), t.producer_owner, my_owner);
            // Each hook/bridge event is already delivered once by hits::poll.
            // Position-based dedup loses pellets and fast consecutive shots,
            // including two rays with the same origin and endpoint.
            push_tracer(t.start, t.finish, now, false, local_tracer);
        }
    }

    // Исходящие HitRequest (ake::ghiz): только корреляция позиций. Сам по
    // себе этот callback не доказывает, что сервер принял попадание.
    for (const auto& h : ev_hits) {
        if (!my_owner || h.producer_owner != my_owner) continue;
        if (g_pending.size() >= 64) g_pending.pop_front();
        g_pending.push_back({ h, false });
    }

    // Подтверждённый PlayerDamageEvent (ARM) либо HUD DamageData (native x64).
    // Сопоставляем только события без собственных ShotPoint/HitPoint.
    for (const auto& d : ev_dmgs) {
        if (d.damage <= 0 || d.damage > 4095) continue;
        if (!my_owner) {
            const uint64_t count = ++damage_no_owner;
            if (log_sample(count))
                LOG("[hits] DAMAGE skipped: no local owner count=%llu producer=%d victim=%u players=%zu",
                    static_cast<unsigned long long>(count), d.producer_owner,
                    d.victim_slot, players.size());
            continue;
        }
        if (d.producer_owner != (int)my_owner) {
            const uint64_t count = ++damage_other_owner;
            if (log_sample(count))
                LOG("[hits] DAMAGE skipped: other owner count=%llu producer=%d local_owner=%u victim=%u",
                    static_cast<unsigned long long>(count), d.producer_owner,
                    my_owner, d.victim_slot);
            continue;
        }
        const uint64_t local_count = ++damage_local;
        if (log_sample(local_count))
            LOG("[hits] DAMAGE local count=%llu owner=%u victim=%u amount=%d point=%d have_actor=%d",
                static_cast<unsigned long long>(local_count), my_owner,
                d.victim_slot, d.damage, (int)d.has_points, (int)have_me);
        PendingHit* best = nullptr;
        uint64_t best_delta = kMatchWindow + 1;
        if (!d.has_points) {
            for (auto& p : g_pending) {
                if (p.done) continue;
                const uint64_t delta = d.ms >= p.ev.ms ? d.ms - p.ev.ms : p.ev.ms - d.ms;
                if (delta > kMatchWindow || delta >= best_delta) continue;
                if (d.bone >= 0 && p.ev.bone >= 0 && d.bone != p.ev.bone) continue;
                if (d.victim_slot && p.ev.victim_owner &&
                    d.victim_slot != p.ev.victim_owner && g_pending.size() > 1) continue;
                best = &p;
                best_delta = delta;
            }
        }
        if (best) {
            best->done = true;
            const bool head = bone_is_head(d.bone >= 0 ? d.bone : best->ev.bone);
            if (flags & kMarkers) {
                push_marker(best->ev.point, now, d.damage, head, d.killing);
            } else if (flags & (kParticles | kDeathEffect | kDeathRing)) {
                push_marker(best->ev.point, now, d.damage, head, d.killing);
            }
            if (flags & kTracers) {
                push_tracer(best->ev.shot, best->ev.point, now, true, true);
            }
            if (flags & kLogs) {
                char buf[128];
                format_hit_text(buf, victim_name(best->ev.victim_owner), d.damage,
                                d.bone >= 0 ? d.bone : best->ev.bone,
                                d.killing, d.weapon_id);
                push_log(buf, head, d.killing);
            }
            play(d.killing, head);
        } else {
            // ARM PlayerDamageEvent carries exact HitPoint/ShotPoint. Native
            // hyi::actn falls back to the victim's current skeleton position.
            Vector3 pos = d.point;
            bool have_pos = d.has_points;
            const bool head = bone_is_head(d.bone);
            if (!have_pos) {
                auto it = g_by_owner.find((uint8_t)(d.victim_slot));
                if (it != g_by_owner.end() && d.bone >= 0) {
                    const auto bb = bone_to_body(d.bone);
                    if (it->second->skeleton.has(bb)) {
                        pos = it->second->skeleton.position(bb);
                        have_pos = true;
                    } else if (it->second->skeleton.has(nerest::BodyBone::head)) {
                        pos = it->second->skeleton.position(nerest::BodyBone::head);
                        have_pos = true;
                    }
                }
            }
            if (have_pos && (flags & (kMarkers | kParticles | kDeathEffect | kDeathRing)))
                push_marker(pos, now, d.damage, head, d.killing);
            if (have_pos && (flags & kTracers) && (d.has_points || have_me)) {
                push_tracer(d.has_points ? d.shot : my_eye, pos, now, true, true);
            }
            if (flags & kLogs) {
                char buf[128];
                format_hit_text(buf, victim_name(d.victim_slot), d.damage,
                                d.bone, d.killing, d.weapon_id);
                push_log(buf, head, d.killing);
            }
            play(d.killing, head);
        }
    }

    // Локальный HitRequest без DamageData истекает без hit-маркера/звука.
    for (auto& p : g_pending) {
        if (!p.done && now > p.ev.ms && now - p.ev.ms > kMatchWindow)
            p.done = true;
    }
    while (!g_pending.empty() && (g_pending.front().done || now - g_pending.front().ev.ms > 2000))
        g_pending.pop_front();

    // Keep worker-side metadata bounded. All drawing happens from its
    // value-only queue on the ImGui thread.
    while (!g_tracers.empty() && now - g_tracers.front().born_ms > kTracerLifeHit)
        g_tracers.pop_front();
    while (!g_markers.empty() && now - g_markers.front().born_ms > kMarkerLife)
        g_markers.pop_front();
    while (!g_logs.empty() && now - g_logs.front().born_ms > kLogLife)
        g_logs.pop_front();
}

struct RenderTracer {
    Vector3 origin{}, impact{};
    uint64_t born_ms = 0;
    bool confirmed = false, local = false;
    Vector3 camera_origin{};
    bool camera_origin_valid = false;
};
struct RenderMarker {
    Vector3 point{};
    uint64_t born_ms = 0;
    int damage = 0;
    bool head = false, kill = false, effects_spawned = false;
};
struct RenderLog { std::string text; uint64_t born_ms = 0; bool head = false, kill = false; };
struct Particle { ImVec2 pos{}, velocity{}; float remaining = 0.f, life = 0.f, radius = 0.f; ImU32 color = 0; bool active = false; };
struct DeathRing { ImVec2 center{}; float elapsed = 0.f, life = 0.f, radius = 0.f; ImU32 color = 0; bool active = false; };
static std::deque<RenderTracer> g_render_tracers;
static std::deque<RenderMarker> g_render_markers;
static std::deque<RenderLog> g_render_logs;
static std::array<Particle, 256> g_particles{};
static std::array<DeathRing, 16> g_rings{};
static size_t g_particle_head = 0, g_ring_head = 0;
static uint32_t g_random = 0xA591A7D3u;
static uint64_t g_render_tick_ms = 0;
static uint32_t g_render_pid = 0;

static float random_range(float low, float high) {
    g_random ^= g_random << 13;
    g_random ^= g_random >> 17;
    g_random ^= g_random << 5;
    return low + (high - low) * (g_random & 0xFFFFFFu) / 16777215.f;
}

static ImU32 scaled_alpha(ImU32 color, float factor) {
    const ImU32 alpha = static_cast<ImU32>(std::clamp(
        float((color >> IM_COL32_A_SHIFT) & 0xFFu) * factor, 0.f, 255.f));
    return (color & ~(0xFFu << IM_COL32_A_SHIFT)) | (alpha << IM_COL32_A_SHIFT);
}

static void emit_particle(ImVec2 origin, ImU32 color, float speed,
                          float life, float radius, float angle, float vertical_scale) {
    Particle& p = g_particles[g_particle_head++ % g_particles.size()];
    p = {origin, {std::cos(angle) * speed, std::sin(angle) * speed * vertical_scale},
         life, life, radius, color, true};
}

static void spawn_hit_particles(ImVec2 screen) {
    if (!g_cfg.hits_particles) return;
    for (int i = 0; i < 12; ++i) {
        const int red = static_cast<int>(random_range(200.f, 255.f));
        const int green = static_cast<int>(random_range(0.f, 40.f));
        const int blue = static_cast<int>(random_range(0.f, 20.f));
        emit_particle(screen, IM_COL32(red, green, blue, 230),
                      random_range(30.f, 120.f), random_range(.12f, .35f),
                      random_range(2.f, 5.f), random_range(0.f, 6.2831853f), .6f);
    }
    for (int i = 0; i < 3; ++i)
        emit_particle(screen, IM_COL32(255, 220, 60, 255),
                      random_range(80.f, 180.f), random_range(.06f, .18f),
                      random_range(1.5f, 3.f), random_range(0.f, 6.2831853f), .5f);
}

static void spawn_death_particles(ImVec2 screen) {
    if (g_cfg.hits_death_effect) {
        for (int i = 0; i < 32; ++i) {
            const bool spark = i % 5 == 0;
            const int red = spark ? 255 : static_cast<int>(random_range(100.f, 255.f));
            const int green = spark ? 180 : static_cast<int>(random_range(0.f, 80.f));
            const int blue = spark ? 30 : static_cast<int>(random_range(0.f, 30.f));
            emit_particle(screen, IM_COL32(red, green, blue, 255),
                          random_range(60.f, 200.f), random_range(.3f, .8f),
                          random_range(3.f, 8.f), random_range(0.f, 6.2831853f), .55f);
        }
        for (int i = 0; i < 8; ++i) {
            const int gray = static_cast<int>(random_range(150.f, 250.f));
            emit_particle(screen, IM_COL32(gray, gray, gray, 180),
                          random_range(20.f, 80.f), random_range(.4f, 1.f),
                          random_range(6.f, 14.f), random_range(0.f, 6.2831853f), 1.f);
        }
    }
    if (g_cfg.hits_death_ring) {
        g_rings[g_ring_head++ % g_rings.size()] =
            {screen, 0.f, .5f, 80.f, IM_COL32(255, 80, 20, 200), true};
        g_rings[g_ring_head++ % g_rings.size()] =
            {screen, 0.f, .7f, 120.f, IM_COL32(255, 200, 20, 140), true};
    }
}

static void update_effects(ImDrawList* draw, float dt) {
    for (auto& p : g_particles) {
        if (!p.active) continue;
        p.remaining -= dt;
        if (p.remaining <= 0.f) { p.active = false; continue; }
        p.velocity.y += 200.f * dt;
        p.pos.x += p.velocity.x * dt;
        p.pos.y += p.velocity.y * dt;
        const float t = p.remaining / p.life;
        if (p.radius * t > .5f)
            draw->AddCircleFilled(p.pos, p.radius * t, scaled_alpha(p.color, t*t), 8);
    }
    for (auto& ring : g_rings) {
        if (!ring.active) continue;
        ring.elapsed += dt;
        if (ring.elapsed >= ring.life) { ring.active = false; continue; }
        const float progress = ring.elapsed / ring.life;
        draw->AddCircle(ring.center, ring.radius * progress,
                        scaled_alpha(ring.color, 1.f-progress), 32,
                        2.5f * (1.f-.7f*progress));
    }
}

struct Projection {
    float matrix[16]{};
    float width = 0.f, height = 0.f;
    bool valid = false;
    camera_projection::CameraFrame camera{};

    bool point(Vector3 world, ImVec2& screen) const {
        if (!camera_projection::finite(world)) return false;
        camera_projection::ScreenPoint projected{};
        if (valid && camera_projection::project(matrix, world, width, height, projected)) {
            screen = {projected.x, projected.y};
            return true;
        }
        return false;
    }
};

static Projection current_projection() {
    Projection out{};
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    out.width = display.x; out.height = display.y;
    if (out.width <= 0.f || out.height <= 0.f) return out;
    const float aspect = out.width / out.height;

    uint64_t published_ms = 0;
    bool published_in_match = false;
    const auto players = nerest::cached_players(&published_ms,&published_in_match);
    const uint64_t now = GetTickCount64();
    const uint32_t owner = nerest::g_engine.verified_local_owner();
    const uint32_t pid = nerest::g_engine.game_pid();
    if (!published_in_match || !published_ms || now < published_ms ||
        now-published_ms > 250 || !owner) return out;
    const nerest::Player* local = nullptr;
    for (const auto& player : players)
        if (player.local && player.owner == owner && player.guest_pid == pid &&
            player.ake_ptr && player.inst && player.alive && player.hp > 0) {
            local = &player;
            break;
        }
    if (!local) return out;
    const Vector3 feet{local->x,local->y,local->z};
    const float setback = nerest::g_engine.camera_setback();
    const auto accept = [&](const float* matrix) {
        camera_projection::CameraFrame frame{};
        if (!camera_projection::inspect(matrix,frame,aspect) ||
            !camera_projection::matches_local(frame,feet,setback)) return false;
        memcpy(out.matrix,matrix,sizeof(out.matrix));
        out.camera = frame;
        out.valid = true;
        return true;
    };
    float native[16]{};
    camera_projection::CameraFrame native_frame{};
    const bool native_ok = nerest::g_engine.camera_matrix(native) &&
        camera_projection::inspect(native,native_frame,aspect) &&
        camera_projection::matches_local(native_frame,feet,setback);
    float gpu[16]{};
    camera_projection::CameraFrame gpu_frame{};
    const bool gpu_ok = scene_camera_matrix(gpu) &&
        camera_projection::inspect(gpu, gpu_frame, aspect);
    if (gpu_ok) {
        // Unity render textures may invert clip Y. ImGui uses top-left Y.
        if (native_ok ? dot(gpu_frame.up,native_frame.up) < 0.f :
                        gpu_frame.up.y < 0.f)
            for (int index : {1, 5, 9, 13}) gpu[index] = -gpu[index];
        if (accept(gpu) && native_ok) {
            camera_projection::CameraFrame adjusted{};
            if (camera_projection::inspect(gpu,adjusted,aspect) &&
                std::fabs(adjusted.focal_x/native_frame.focal_x-1.f) < .02f &&
                std::fabs(adjusted.focal_y/native_frame.focal_y-1.f) < .02f)
                accept(native);
        }
    }
    if (!out.valid && native_ok) accept(native);
    if (!out.valid) {
        // The host already captures the active render matrix for ESP. Use it
        // during a short read gap, but still require the same verified local
        // player/camera pose before accepting a hit-effect projection.
        const uint64_t camera_ms = g_vp_live_ms;
        if (camera_ms && now >= camera_ms && now-camera_ms < 400) {
            const long sequence = g_vp_seq;
            if ((sequence & 1) == 0) {
                float live[16]{};
                memcpy(live, g_vp_live, sizeof(live));
                if (sequence == g_vp_seq) accept(live);
            }
        }
    }
    return out;
}

static ImU32 tracer_color(float alpha) {
    return ImGui::ColorConvertFloat4ToU32({
        std::clamp(g_cfg.tracer_color[0], 0.f, 1.f),
        std::clamp(g_cfg.tracer_color[1], 0.f, 1.f),
        std::clamp(g_cfg.tracer_color[2], 0.f, 1.f),
        std::clamp(g_cfg.tracer_color[3], 0.f, 1.f) * std::clamp(alpha, 0.f, 1.f)});
}

static void draw_tracers(ImDrawList* draw, const Projection& projection,
                         uint64_t now) {
    if (!g_cfg.tracers_enabled) return;
    const float life_ms = 1000.f * std::clamp(g_cfg.tracer_lifetime, .08f, 3.f);
    const float thickness = std::clamp(g_cfg.tracer_thickness, .5f, 8.f);
    for (auto& trace : g_render_tracers) {
        const float age_ms = float(now - trace.born_ms);
        const float alpha = g_cfg.tracer_fade ? 1.f-age_ms/life_ms : 1.f;
        if (alpha <= 0.f) continue;
        if (trace.local && !projection.valid) continue;
        // The gameplay ray can start at a muzzle or a third-person actor.
        // For our shots, anchor the visible streak to the active local camera.
        // Advancing 25 cm along camera-forward keeps the first sample outside
        // the near plane while projecting to the crosshair at screen center.
        // Freeze this anchor at first render so a later camera turn does not
        // drag an already fired streak around the player's screen.
        const bool just_anchored = trace.local && !trace.camera_origin_valid;
        if (just_anchored) {
            trace.camera_origin = projection.camera.eye +
                                  projection.camera.forward * .25f;
            trace.camera_origin_valid = true;
        }
        const Vector3 origin = trace.local
            ? trace.camera_origin
            : trace.origin;
        ImVec2 start{}, finish{};
        const bool have_start = projection.point(origin, start);
        if (!have_start) continue;
        if (just_anchored)
            start = {projection.width*.5f, projection.height*.5f};
        if (!projection.point(trace.impact, finish)) continue;
        const bool finish_on_screen = finish.x >= 0.f && finish.x <= projection.width &&
            finish.y >= 0.f && finish.y <= projection.height;
        if (g_cfg.tracer_mode == 0) {
            camera_projection::ScreenPoint a{start.x,start.y,1.f}, b{finish.x,finish.y,1.f};
            if (camera_projection::clip_screen_segment(a,b,projection.width,projection.height)) {
                start = {a.x,a.y}; finish = {b.x,b.y};
                draw->AddLine(start, finish, IM_COL32(0,0,0,int(100.f*alpha)), thickness+1.5f);
                draw->AddLine(start, finish, tracer_color(.5f*alpha), thickness*.5f);
                draw->AddLine(start, finish, tracer_color(alpha), thickness);
                const float progress = std::clamp(age_ms / 120.f, 0.f, 1.f);
                const ImVec2 head{start.x+(finish.x-start.x)*progress,
                                  start.y+(finish.y-start.y)*progress};
                draw->AddCircleFilled(head, thickness*1.2f,
                    IM_COL32(255,255,230,int(220.f*alpha)), 8);
            }
        } else {
            ImVec2 prev{}; bool prev_ok = false;
            for (int part = 0; part <= 12; ++part) {
                const float fraction = float(part) / 12.f;
                const Vector3 world = origin +
                    (trace.impact-origin)*fraction;
                ImVec2 point{};
                const bool ok = projection.point(world, point);
                if (ok && just_anchored && part == 0)
                    point = {projection.width*.5f, projection.height*.5f};
                if (ok && prev_ok) {
                    camera_projection::ScreenPoint a{prev.x,prev.y,1.f};
                    camera_projection::ScreenPoint b{point.x,point.y,1.f};
                    if (camera_projection::clip_screen_segment(a,b,
                            projection.width,projection.height)) {
                        const float segment_alpha = alpha*(.3f+.7f*fraction);
                        draw->AddLine({a.x,a.y},{b.x,b.y},
                                      IM_COL32(0,0,0,int(90.f*segment_alpha)),thickness+1.5f);
                        draw->AddLine({a.x,a.y},{b.x,b.y},
                                      tracer_color(segment_alpha),thickness);
                    }
                }
                prev = point; prev_ok = ok;
            }
            if (have_start) {
                camera_projection::ScreenPoint a{start.x,start.y,1.f},
                                               b{finish.x,finish.y,1.f};
                if (camera_projection::clip_screen_segment(a,b,
                        projection.width,projection.height))
                    draw->AddLine({a.x,a.y},{b.x,b.y},tracer_color(.18f*alpha),thickness*4.f);
            }
        }
        if (g_cfg.tracer_spark && finish_on_screen) {
            const float radius = std::clamp(thickness*3.f*alpha,1.f,8.f);
            draw->AddCircleFilled(finish,radius*.5f,
                IM_COL32(255,255,255,int(220.f*alpha)),8);
            draw->AddCircle(finish,radius,tracer_color(.7f*alpha),12,1.2f);
            for (const ImVec2 direction : {ImVec2{1,0},ImVec2{0,1},
                                            ImVec2{-1,0},ImVec2{0,-1}})
                draw->AddLine(finish,
                    {finish.x+direction.x*radius*2.5f,
                     finish.y+direction.y*radius*2.5f},
                    tracer_color(.5f*alpha),.9f);
        }
    }
}

static void draw_markers(ImDrawList* draw, const Projection& projection,
                         uint64_t now) {
    if (!g_cfg.hits_markers) return;
    for (const auto& marker : g_render_markers) {
        const float age = float(now-marker.born_ms) / float(kMarkerLife);
        if (age < 0.f || age >= 1.f) continue;
        ImVec2 screen{};
        if (!projection.point(marker.point,screen)) continue;
        if (screen.x < 0.f || screen.x > projection.width ||
            screen.y < 0.f || screen.y > projection.height) continue;
        screen.y -= 12.f+age*40.f;
        const std::string label = std::to_string(marker.damage);
        const ImVec2 extent = ImGui::CalcTextSize(label.c_str());
        screen.x -= extent.x*.5f;
        const int opacity = int(255.f*std::min(1.f,(1.f-age)*3.f));
        draw->AddText({screen.x+1.f,screen.y+1.f},IM_COL32(0,0,0,opacity),label.c_str());
        draw->AddText(screen,marker.kill ? IM_COL32(255,190,45,opacity) :
                      marker.head ? IM_COL32(255,95,90,opacity) :
                      IM_COL32(255,255,255,opacity),label.c_str());
    }
}

static float smoothstep(float value) {
    value = std::clamp(value,0.f,1.f);
    return value*value*(3.f-2.f*value);
}

static void draw_logs(ImDrawList* draw, const Projection& projection,
                      uint64_t now) {
    if (!g_cfg.hits_logs) return;
    ImFont* font = ImGui::GetFont();
    const float size = std::clamp(g_cfg.hits_log_size,10.f,26.f);
    const float life = std::clamp(g_cfg.hits_log_duration,1.f,8.f);
    const float mix = std::clamp(g_cfg.hits_log_mix,0.f,.5f);
    float row = 0.f;
    for (auto it = g_render_logs.rbegin(); it != g_render_logs.rend(); ++it) {
        const float age = float(now-it->born_ms)/1000.f;
        if (age < 0.f || age >= life) continue;
        const float opacity = smoothstep(age/.12f)*smoothstep((life-age)/.55f);
        if (opacity <= .001f) continue;
        const ImVec2 extent = font->CalcTextSizeA(size,FLT_MAX,0,it->text.c_str());
        const ImVec2 position{(projection.width-extent.x)*.5f,
                              projection.height*.5f+60.f+row+8.f*(1.f-opacity)};
        draw->AddText(font,size,{position.x+1,position.y+1},
                      IM_COL32(0,0,0,int(210.f*opacity)),it->text.c_str());
        const int first = draw->VtxBuffer.Size;
        draw->AddText(font,size,position,IM_COL32_WHITE,it->text.c_str());
        for (int index = first; index < draw->VtxBuffer.Size; ++index) {
            auto& vertex = draw->VtxBuffer[index];
            const float across = std::clamp((vertex.pos.x-position.x)/
                                            std::max(1.f,extent.x),0.f,1.f);
            ImVec4 tint{};
            for (int channel = 0; channel < 4; ++channel) {
                const float a = std::clamp(g_cfg.hits_log_color_a[channel],0.f,1.f);
                const float b = std::clamp(g_cfg.hits_log_color_b[channel],0.f,1.f);
                (&tint.x)[channel] = (a+(b-a)*mix)*(1.f-across)+
                                     (b+(a-b)*mix)*across;
            }
            tint.w *= opacity;
            vertex.col = ImGui::ColorConvertFloat4ToU32(tint);
        }
        row += (size+5.f)*std::min(1.f,opacity*4.f);
    }
}

static std::atomic<bool> g_worker_stop{false};
static std::thread* g_worker = nullptr;

void start() {
    if (g_worker) return;
    {
        std::lock_guard<std::mutex> lock(g_sound_mutex);
        g_sound_stop = false;
        g_sound_requests.clear();
    }
    g_sound_worker = new std::thread(sound_loop);
    g_worker_stop.store(false, std::memory_order_release);
    g_worker = new std::thread([] {
        while (!g_worker_stop.load(std::memory_order_acquire)) {
            process();
            Sleep(16);
        }
    });
}

void stop() {
    g_worker_stop.store(true, std::memory_order_release);
    if (g_worker) {
        g_worker->join();
        delete g_worker;
        g_worker = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(g_sound_mutex);
        g_sound_stop = true;
        g_sound_requests.clear();
    }
    g_sound_cv.notify_one();
    if (g_sound_worker) {
        g_sound_worker->join();
        delete g_sound_worker;
        g_sound_worker = nullptr;
    }
    std::lock_guard<std::mutex> lock(g_visual_queue_mutex);
    g_visual_queue.clear();
}

void draw(GameData&) {
    uint32_t flags = 0;
    if (g_cfg.hits_markers) flags |= kMarkers;
    if (g_cfg.hits_sound) flags |= kSound;
    if (g_cfg.tracers_enabled) flags |= kTracers;
    if (g_cfg.tracer_mine_only) flags |= kMineOnly;
    if (g_cfg.hits_logs) flags |= kLogs;
    if (g_cfg.hits_particles) flags |= kParticles;
    if (g_cfg.hits_death_effect) flags |= kDeathEffect;
    if (g_cfg.hits_death_ring) flags |= kDeathRing;
    g_feedback_volume.store(g_cfg.hits_sound_vol, std::memory_order_release);
    g_feedback_hit_style.store(g_cfg.hits_sound_hit_style, std::memory_order_release);
    g_feedback_kill_style.store(g_cfg.hits_sound_kill_style, std::memory_order_release);
    g_feedback_flags.store(flags, std::memory_order_release);

    const uint64_t now = GetTickCount64();
    const uint32_t pid = nerest::g_engine.game_pid();
    if (!nerest::g_engine.in_match() || !pid ||
        (g_render_pid && g_render_pid != pid)) {
        g_render_tracers.clear(); g_render_markers.clear(); g_render_logs.clear();
        for (auto& particle : g_particles) particle.active = false;
        for (auto& ring : g_rings) ring.active = false;
        std::lock_guard<std::mutex> lock(g_visual_queue_mutex);
        g_visual_queue.clear();
        g_active_tracers.store(0,std::memory_order_relaxed);
        g_active_markers.store(0,std::memory_order_relaxed);
        g_active_logs.store(0,std::memory_order_relaxed);
        g_render_pid = pid;
        g_render_tick_ms = now;
        return;
    }
    g_render_pid = pid;
    const float dt = g_render_tick_ms && now >= g_render_tick_ms
        ? std::clamp(float(now-g_render_tick_ms)/1000.f,0.f,.05f) : 0.f;
    g_render_tick_ms = now;
    const Projection projection = current_projection();
    ImDrawList* draw_list = ImGui::GetBackgroundDrawList();
    std::deque<VisualEvent> incoming;
    {
        std::lock_guard<std::mutex> lock(g_visual_queue_mutex);
        incoming.swap(g_visual_queue);
    }
    for (const auto& event : incoming) {
        if (event.kind == VisualKind::reset) {
            g_render_tracers.clear(); g_render_markers.clear(); g_render_logs.clear();
            for (auto& particle : g_particles) particle.active = false;
            for (auto& ring : g_rings) ring.active = false;
            continue;
        }
        if (event.born_ms > now || now-event.born_ms > 2000) continue;
        if (event.kind == VisualKind::tracer) {
            if (!g_cfg.tracers_enabled) continue;
            bool upgraded = false;
            if (event.head) {
                for (auto it = g_render_tracers.rbegin();
                     it != g_render_tracers.rend(); ++it) {
                    if (it->confirmed || now-it->born_ms > 150) continue;
                    if (len3(it->origin-event.a) < 1.5f &&
                        len3(it->impact-event.b) < 1.5f) {
                        it->confirmed = true;
                        it->local = it->local || event.local_tracer;
                        it->born_ms = event.born_ms;
                        upgraded = true;
                        break;
                    }
                }
            }
            if (!upgraded) {
                if (g_render_tracers.size() >= 96) g_render_tracers.pop_front();
                g_render_tracers.push_back({event.a,event.b,event.born_ms,
                                            event.head,event.local_tracer});
            }
        } else if (event.kind == VisualKind::marker) {
            if (g_render_markers.size() >= 24) g_render_markers.pop_front();
            g_render_markers.push_back({event.a,event.born_ms,event.damage,
                                        event.head,event.kill,false});
        } else if (event.kind == VisualKind::log && g_cfg.hits_logs) {
            if (g_render_logs.size() >= 8) g_render_logs.pop_front();
            g_render_logs.push_back({event.text,event.born_ms,event.head,event.kill});
        }
    }
    const float tracer_life_ms = 1000.f*std::clamp(g_cfg.tracer_lifetime,.08f,3.f);
    while (!g_render_tracers.empty() &&
           now-g_render_tracers.front().born_ms >= tracer_life_ms)
        g_render_tracers.pop_front();
    while (!g_render_markers.empty() &&
           now-g_render_markers.front().born_ms >= kMarkerLife)
        g_render_markers.pop_front();
    // A damage event can arrive between camera snapshots. Retry its visual
    // projection for a short window rather than permanently losing particles
    // because the matrix was unavailable on that single render frame.
    if (projection.valid) {
        for (auto& marker : g_render_markers) {
            if (marker.effects_spawned) continue;
            if (now < marker.born_ms || now-marker.born_ms > 500) {
                marker.effects_spawned = true;
                continue;
            }
            ImVec2 screen{};
            if (!projection.point(marker.point,screen) ||
                screen.x < 0.f || screen.x > projection.width ||
                screen.y < 0.f || screen.y > projection.height) continue;
            spawn_hit_particles(screen);
            if (marker.kill) spawn_death_particles(screen);
            marker.effects_spawned = true;
        }
    }
    const uint64_t log_life_ms = static_cast<uint64_t>(1000.f*
        std::clamp(g_cfg.hits_log_duration,1.f,8.f));
    while (!g_render_logs.empty() &&
           now-g_render_logs.front().born_ms >= log_life_ms)
        g_render_logs.pop_front();
    draw_tracers(draw_list,projection,now);
    draw_markers(draw_list,projection,now);
    update_effects(draw_list,dt);
    draw_logs(draw_list,projection,now);
    g_active_tracers.store(static_cast<uint32_t>(g_render_tracers.size()),
                           std::memory_order_relaxed);
    g_active_markers.store(static_cast<uint32_t>(g_render_markers.size()),
                           std::memory_order_relaxed);
    g_active_logs.store(static_cast<uint32_t>(g_render_logs.size()),
                        std::memory_order_relaxed);
    g_rendered_frames.fetch_add(1,std::memory_order_relaxed);
}

Status status() {
    return {g_queued_tracers.load(std::memory_order_relaxed),
            g_queued_markers.load(std::memory_order_relaxed),
            g_queued_logs.load(std::memory_order_relaxed),
            g_dropped_visuals.load(std::memory_order_relaxed),
            g_rendered_frames.load(std::memory_order_relaxed),
            g_active_tracers.load(std::memory_order_relaxed),
            g_active_markers.load(std::memory_order_relaxed),
            g_active_logs.load(std::memory_order_relaxed)};
}

} // namespace so2::hit_feedback
