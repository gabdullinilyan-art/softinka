#include "features/aim/silent_bridge.hpp"
#include "features/aim/legacy_silent_bridge.hpp"
#include "game/nerest_engine.hpp"
#include "features/aim/silent_assist_gate.hpp"
#include "guest/silent/silent_outbox.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <thread>
#include "core/common.hpp"

#pragma comment(lib, "ws2_32.lib")

namespace so2::silent_bridge {

static std::atomic<bool> g_started{false};
static std::atomic<bool> g_stop{false};
static std::atomic<SOCKET> g_client{INVALID_SOCKET};
static std::atomic<SOCKET> g_listener{INVALID_SOCKET};
static std::thread g_thread;
static std::mutex g_lifecycle_mu;
static std::mutex g_send;
static silent_outbox::Queue g_outbox; // Protected by g_send.
static constexpr std::uint64_t k_target_heartbeat_ms = 100;
static std::atomic<bool> g_legacy_active{false};
static std::atomic<std::uint64_t> g_sent_valid{0};
static std::atomic<std::uint64_t> g_sent_invalid{0};
static std::atomic<std::uint64_t> g_no_client{0};
static std::atomic<std::uint64_t> g_send_errors{0};
static std::atomic<std::uint64_t> g_last_valid_ms{0};
static std::atomic<std::uint64_t> g_next_status_ms{0};
static std::atomic<std::uint64_t> g_shot_diag_count{0};
// Once this socket's guest reports that the paired command hooks are ready,
// use only native input for the rest of that connection. The host never sends
// FIRE_ARMED while this is false, so an in-flight request cannot overlap a
// fallback mouse pulse before its capability ACK arrives.
static std::atomic<bool> g_native_input_available{false};
static std::atomic<bool> g_native_input_fault{false};
struct TargetSnapshot {
    std::uint64_t published_ms = 0;
    std::uint32_t target_owner = 0;
    std::uint32_t local_owner = 0;
    float x = 0.f, y = 0.f, z = 0.f;
    float screen_distance = 0.f;
    bool valid = false;
};
static std::mutex g_target_mu;
static TargetSnapshot g_target;
struct AppliedSnapshot {
    std::uint64_t received_ms = 0;
    std::uint32_t tick = 0;
    std::uint8_t local_owner = 0;
    std::uint8_t target_owner = 0;
    bool wall_target = false;
    bool fire_armed = false;
    bool command_input_ready = false;
    std::uint64_t proof_epoch = 0;
    std::uint64_t proof_sequence = 0;
    std::uint64_t target_actor_key = 0;
    float proof_damage_mult = 0.f;
    std::uint64_t local_actor_key = 0;
    std::uint64_t weapon_part_key = 0;
    std::uint64_t weapon_object_key = 0;
    float target[3]{};
    float origin[3]{};
};
static std::mutex g_applied_mu;
static AppliedSnapshot g_applied;
static std::uint32_t g_wire_sequence = 0; // Protected by g_send.
static so2_silent_target g_last_assist_ack{}; // Protected by g_send.
static std::uint64_t g_last_assist_ack_ms = 0; // Protected by g_send.
static std::uint32_t g_min_applied_sequence = 0; // Protected by g_applied_mu.
static bool g_have_min_applied_sequence = false;

static bool sequence_at_least(std::uint32_t value, std::uint32_t minimum) {
    return static_cast<std::int32_t>(value - minimum) >= 0;
}

static void clear_applied() {
    std::lock_guard<std::mutex> lock(g_applied_mu);
    g_applied = {};
}

static void invalidate_applied_before(std::uint32_t sequence) {
    std::lock_guard<std::mutex> lock(g_applied_mu);
    g_applied = {};
    if (!g_have_min_applied_sequence ||
        sequence_at_least(sequence, g_min_applied_sequence)) {
        g_min_applied_sequence = sequence;
        g_have_min_applied_sequence = true;
    }
}

static bool record_applied(const so2_silent_target& packet) {
    if (packet.magic != SO2_SILENT_MAGIC || packet.valid > 1) return false;
    constexpr std::uint8_t assist_mask = SO2_SILENT_NOSPREAD_FLAG |
        SO2_SILENT_RECOIL_CONTROL_FLAG;
    if ((packet.assist_flags & ~assist_mask) != 0 ||
        std::any_of(std::begin(packet.assist_padding),
                    std::end(packet.assist_padding),
                    [](std::uint8_t value) { return value != 0; })) return false;
    const bool assisted = packet.assist_flags != 0;
    if (assisted && !so2_silent_assist_scope_valid(&packet)) return false;
    if (!packet.valid) {
        if (packet.reserved[1] ||
            packet.reserved[2] != (assisted ? SO2_SILENT_OWNER_MARKER : 0) ||
            (!assisted && (packet.reserved[0] || packet.local_actor_key ||
                           packet.weapon_part_key || packet.weapon_object_key)) ||
            packet.x || packet.y || packet.z ||
            packet.origin_x || packet.origin_y || packet.origin_z ||
            packet.proof_epoch || packet.proof_sequence ||
            packet.target_actor_key || packet.proof_damage_mult)
            return false;
        if (assisted) {
            g_last_assist_ack = packet;
            g_last_assist_ack_ms = GetTickCount64();
        }
        invalidate_applied_before(packet.tick + 1u);
        return true;
    }
    if (!so2_silent_scope_valid(&packet) ||
        (so2_silent_wall_target(&packet) &&
         (!packet.proof_epoch || !packet.proof_sequence ||
          !packet.target_actor_key ||
          !std::isfinite(packet.proof_damage_mult) ||
          packet.proof_damage_mult <= 0.f ||
          packet.proof_damage_mult > 1.f)) ||
        (!so2_silent_wall_target(&packet) &&
         (packet.proof_epoch || packet.proof_sequence ||
          packet.target_actor_key || packet.proof_damage_mult)) ||
        !std::isfinite(packet.x) || !std::isfinite(packet.y) ||
        !std::isfinite(packet.z) || !std::isfinite(packet.origin_x) ||
        !std::isfinite(packet.origin_y) || !std::isfinite(packet.origin_z))
        return false;
    const bool fire_armed = (packet.reserved[2] & SO2_SILENT_FIRE_ARMED_FLAG) != 0;
    if (fire_armed && (!packet.local_actor_key || !packet.weapon_part_key ||
                       !packet.weapon_object_key)) return false;
    if (!fire_armed && !assisted &&
        (packet.local_actor_key || packet.weapon_part_key ||
         packet.weapon_object_key)) return false;
    if (assisted) {
        g_last_assist_ack = packet;
        g_last_assist_ack_ms = GetTickCount64();
    }
    std::lock_guard<std::mutex> lock(g_applied_mu);
    if (g_have_min_applied_sequence &&
        !sequence_at_least(packet.tick, g_min_applied_sequence)) return true;
    g_applied = {GetTickCount64(), packet.tick, packet.reserved[0],
                 packet.reserved[1], so2_silent_wall_target(&packet) != 0,
                 fire_armed,
                 (packet.reserved[2] & SO2_SILENT_INPUT_READY_FLAG) != 0,
                 packet.proof_epoch, packet.proof_sequence,
                 packet.target_actor_key, packet.proof_damage_mult,
                 packet.local_actor_key, packet.weapon_part_key,
                 packet.weapon_object_key,
                 {packet.x, packet.y, packet.z},
                 {packet.origin_x, packet.origin_y, packet.origin_z}};
    if (g_applied.command_input_ready)
        g_native_input_available.store(true, std::memory_order_release);
    else if (g_native_input_available.load(std::memory_order_acquire))
        g_native_input_fault.store(true, std::memory_order_release);
    return true;
}

static bool close_to(const float observed[3], float x, float y, float z) {
    const double dx = double(observed[0]) - x;
    const double dy = double(observed[1]) - y;
    const double dz = double(observed[2]) - z;
    const double tolerance = SO2_SILENT_ACK_POINT_TOLERANCE_M;
    return dx * dx + dy * dy + dz * dz <= tolerance * tolerance;
}

bool applied(std::uint32_t local_owner, std::uint32_t target_owner,
             float x, float y, float z, float origin_x, float origin_y,
             float origin_z, const WallShotScope* wall) {
    if (local_owner == 0 || local_owner > SO2_SILENT_MAX_OWNER ||
        target_owner == 0 || target_owner > SO2_SILENT_MAX_OWNER ||
        !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
        !std::isfinite(origin_x) || !std::isfinite(origin_y) ||
        !std::isfinite(origin_z)) return false;
    const auto now = GetTickCount64();
    std::lock_guard<std::mutex> send_lock(g_send);
    if (g_client.load(std::memory_order_acquire) == INVALID_SOCKET ||
        !g_outbox.required_ack_sequence) return false;
    std::lock_guard<std::mutex> applied_lock(g_applied_mu);
    return g_outbox.ack_is_current(g_applied.tick) &&
        g_applied.received_ms && now >= g_applied.received_ms &&
        now - g_applied.received_ms <= SO2_SILENT_ACK_MAX_AGE_MS &&
        g_applied.local_owner == local_owner &&
        g_applied.target_owner == target_owner &&
        g_applied.wall_target == (wall != nullptr) &&
        (!wall || (g_applied.proof_epoch == wall->proof_epoch &&
                   g_applied.proof_sequence == wall->proof_sequence &&
                   g_applied.target_actor_key == wall->target_actor_key &&
                   g_applied.proof_damage_mult ==
                       wall->proof_damage_mult)) &&
        close_to(g_applied.target, x, y, z) &&
        close_to(g_applied.origin, origin_x, origin_y, origin_z);
}

bool command_input_ready() {
    return g_client.load(std::memory_order_acquire) != INVALID_SOCKET &&
        g_native_input_available.load(std::memory_order_acquire);
}

bool command_input_fault() {
    return g_client.load(std::memory_order_acquire) != INVALID_SOCKET &&
        g_native_input_fault.load(std::memory_order_acquire);
}

static void remember_target(bool valid, float x, float y, float z,
                            std::uint32_t target_owner, float screen_distance,
                            std::uint32_t local_owner) {
    std::lock_guard<std::mutex> lock(g_target_mu);
    g_target = {GetTickCount64(), target_owner, local_owner,
                x, y, z, screen_distance, valid};
}

void diagnose_shot(const float shot[3], const float endpoint[3],
                   std::uint32_t sequence, std::uint64_t guest_ms) {
    const auto now = GetTickCount64();
    TargetSnapshot target;
    {
        std::lock_guard<std::mutex> lock(g_target_mu);
        target = g_target;
    }
    const auto count = g_shot_diag_count.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto age = target.published_ms && now >= target.published_ms
        ? now - target.published_ms : UINT64_MAX;
    if (!target.valid || age > 500) {
        LOG("[silent-shot] count=%llu seq=%u host_ms=%llu guest_ms=%llu target_valid=%d age_ms=%llu target_owner=%u local_owner=%u",
            static_cast<unsigned long long>(count), sequence,
            static_cast<unsigned long long>(now),
            static_cast<unsigned long long>(guest_ms),
            static_cast<int>(target.valid),
            static_cast<unsigned long long>(age), target.target_owner,
            target.local_owner);
        return;
    }
    const double dx = double(target.x) - shot[0];
    const double dy = double(target.y) - shot[1];
    const double dz = double(target.z) - shot[2];
    const double vx = double(endpoint[0]) - shot[0];
    const double vy = double(endpoint[1]) - shot[1];
    const double vz = double(endpoint[2]) - shot[2];
    const double distance = std::sqrt(dx*dx + dy*dy + dz*dz);
    const double ray_length = std::sqrt(vx*vx + vy*vy + vz*vz);
    if (!std::isfinite(distance) || !std::isfinite(ray_length) ||
        distance < .001 || ray_length < .001) return;
    const double cosine = std::clamp((dx*vx + dy*vy + dz*vz) /
                                     (distance * ray_length), -1.0, 1.0);
    const double angle_degrees = std::acos(cosine) * (180.0 / 3.141592653589793);
    const double lateral = distance * std::sqrt(std::max(0.0, 1.0 - cosine*cosine));
    LOG("[silent-shot] count=%llu seq=%u host_ms=%llu guest_ms=%llu target_owner=%u local_owner=%u target_age_ms=%llu screen_px=%.1f "
        "target=(%.2f,%.2f,%.2f) origin=(%.2f,%.2f,%.2f) angle_deg=%.2f lateral_m=%.2f",
        static_cast<unsigned long long>(count), sequence,
        static_cast<unsigned long long>(now),
        static_cast<unsigned long long>(guest_ms), target.target_owner,
        target.local_owner,
        static_cast<unsigned long long>(age), target.screen_distance,
        target.x, target.y, target.z, shot[0], shot[1], shot[2],
        angle_degrees, lateral);
    // This samples the current owv command after the guest shot packet arrives.
    // It can land on the next tick, so only the actual writer callback can
    // establish what was serialized for this shot.
    nerest::ShotInputSnapshot input{};
    const bool input_valid = nerest::g_engine.shot_input_snapshot(input);
    const double horizontal = std::hypot(dx, dz);
    const double target_yaw = std::atan2(dx, dz) * (180.0 / 3.141592653589793);
    const double target_pitch = -std::atan2(dy, horizontal) * (180.0 / 3.141592653589793);
    LOG("[silent-command] seq=%u host_ms=%llu guest_ms=%llu sample_valid=%d "
        "source_age_ms=%llu tick=%u attack=%d input=0x%llX "
        "angles=(%.2f,%.2f) movement_valid=%d movement=(%.2f,%.2f) "
        "target_angles=(%.2f,%.2f)",
        sequence, static_cast<unsigned long long>(now),
        static_cast<unsigned long long>(guest_ms), static_cast<int>(input_valid),
        static_cast<unsigned long long>(input.source_age_ms), input.tick,
        static_cast<int>(input.attack), static_cast<unsigned long long>(input.input),
        input.pitch, input.yaw, static_cast<int>(input.secondary_valid),
        input.secondary_pitch, input.secondary_yaw, target_pitch, target_yaw);
}

static void maybe_log_status(bool current_valid) {
    const auto now = GetTickCount64();
    auto due = g_next_status_ms.load(std::memory_order_relaxed);
    if (now < due || !g_next_status_ms.compare_exchange_strong(
            due, now + 10000, std::memory_order_relaxed)) return;
    const auto last = g_last_valid_ms.load(std::memory_order_relaxed);
    LOG("[silent] target tx connected=%d legacy=%d valid_now=%d valid=%llu "
        "invalid=%llu no_client=%llu errors=%llu last_valid_age_ms=%llu",
        g_client.load(std::memory_order_relaxed) != INVALID_SOCKET ||
            g_legacy_active.load(std::memory_order_relaxed),
        g_legacy_active.load(std::memory_order_relaxed),
        current_valid, static_cast<unsigned long long>(g_sent_valid.load()),
        static_cast<unsigned long long>(g_sent_invalid.load()),
        static_cast<unsigned long long>(g_no_client.load()),
        static_cast<unsigned long long>(g_send_errors.load()),
        static_cast<unsigned long long>(last ? now - last : 0));
}

static bool configure_client(SOCKET client) {
    const int nodelay = 1;
    u_long nonblocking = 1;
    return setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                      reinterpret_cast<const char*>(&nodelay),
                      sizeof(nodelay)) == 0 &&
        ioctlsocket(client, FIONBIO, &nonblocking) == 0;
}

// Call with g_send held. A transient WSAEWOULDBLOCK is handled by leaving the
// remaining bytes in g_outbox; only a real socket failure disconnects.
static void disconnect_client_locked(SOCKET client) {
    if (g_client.load(std::memory_order_acquire) != client) return;
    g_client.store(INVALID_SOCKET, std::memory_order_release);
    g_native_input_available.store(false, std::memory_order_release);
    g_native_input_fault.store(false, std::memory_order_release);
    g_outbox.clear();
    clear_applied();
    g_last_assist_ack = {};
    g_last_assist_ack_ms = 0;
    closesocket(client);
}

static void flush_client_locked(SOCKET client) {
    for (unsigned attempt = 0; attempt < 2 && g_outbox.has_head; ++attempt) {
        const bool valid = g_outbox.head.valid != 0;
        const int sent = send(client, g_outbox.next_bytes(),
                              static_cast<int>(g_outbox.bytes_left()), 0);
        if (sent > 0) {
            if (g_outbox.advance(static_cast<std::size_t>(sent))) {
                if (valid) {
                    g_sent_valid.fetch_add(1, std::memory_order_relaxed);
                    g_last_valid_ms.store(GetTickCount64(),
                                          std::memory_order_relaxed);
                } else {
                    g_sent_invalid.fetch_add(1, std::memory_order_relaxed);
                }
            }
            continue;
        }
        if (sent == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
            return;
        g_send_errors.fetch_add(1, std::memory_order_relaxed);
        disconnect_client_locked(client);
        return;
    }
}

static void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        LOG("[silent] WSAStartup failed");
        g_started.store(false);
        return;
    }
    SOCKET listener = INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(SO2_SILENT_PORT);
    address.sin_addr.s_addr = INADDR_ANY;
    // Exclusive bind avoids ambiguous delivery when an older DLL still owns
    // the port. Its validated publish routine remains available below.
    for (unsigned attempt = 0; attempt < 50 && !g_stop.load(); ++attempt) {
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) break;
        int yes = 1;
        if (setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char *>(&yes), sizeof(yes)) == 0 &&
            bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0 &&
            listen(listener, 1) == 0) break;
        closesocket(listener);
        listener = INVALID_SOCKET;
        Sleep(100);
    }
    if (listener != INVALID_SOCKET) {
        g_listener.store(listener, std::memory_order_release);
        u_long nonblocking = 1;
        ioctlsocket(listener, FIONBIO, &nonblocking);
        LOG("[silent] listening on port %d", SO2_SILENT_PORT);
    } else if (!g_stop.load()) {
        LOG("[silent] port %d held; checking exact v70 channel", SO2_SILENT_PORT);
    }

    unsigned char ack_bytes[sizeof(so2_silent_target)]{};
    std::size_t ack_have = 0;
    SOCKET ack_socket = INVALID_SOCKET;
    while (!g_stop.load(std::memory_order_acquire)) {
        if (listener == INVALID_SOCKET) { Sleep(20); continue; }
        const SOCKET current = g_client.load(std::memory_order_acquire);
        if (current != ack_socket) {
            ack_socket = current;
            ack_have = 0;
        }
        fd_set readable, writable;
        FD_ZERO(&readable);
        FD_ZERO(&writable);
        FD_SET(listener, &readable);
        if (current != INVALID_SOCKET) {
            FD_SET(current, &readable);
            std::lock_guard<std::mutex> lock(g_send);
            if (g_client.load(std::memory_order_acquire) == current &&
                g_outbox.has_head) FD_SET(current, &writable);
        }
        timeval timeout{0, 5000};
        const int ready = select(0, &readable, &writable, nullptr, &timeout);
        if (ready == SOCKET_ERROR) {
            if (!g_stop.load(std::memory_order_acquire)) Sleep(2);
            continue;
        }
        if (ready <= 0) continue;
        if (FD_ISSET(listener, &readable)) {
            SOCKET client = accept(listener, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                if (!configure_client(client)) {
                    closesocket(client);
                } else {
                    std::lock_guard<std::mutex> lock(g_send);
                    if (g_stop.load()) { closesocket(client); break; }
                    clear_applied();
                    g_last_assist_ack = {};
                    g_last_assist_ack_ms = 0;
                    g_native_input_available.store(false,
                                                   std::memory_order_release);
                    g_native_input_fault.store(false,
                                               std::memory_order_release);
                    g_outbox.clear();
                    const SOCKET old = g_client.exchange(client);
                    if (old != INVALID_SOCKET) closesocket(old);
                    ack_socket = client;
                    ack_have = 0;
                    LOG("[silent] guest connected on owned socket");
                }
            } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
                LOG("[silent] accept failed: %d", WSAGetLastError());
                break;
            }
            continue;
        }
        if (current == INVALID_SOCKET)
            continue;
        if (FD_ISSET(current, &writable)) {
            std::lock_guard<std::mutex> lock(g_send);
            if (g_client.load(std::memory_order_acquire) == current)
                flush_client_locked(current);
        }
        if (!FD_ISSET(current, &readable)) continue;
        std::lock_guard<std::mutex> lock(g_send);
        if (g_client.load(std::memory_order_acquire) != current) continue;
        const int received = recv(current,
            reinterpret_cast<char*>(ack_bytes + ack_have),
            static_cast<int>(sizeof(ack_bytes) - ack_have), 0);
        if (received > 0) {
            ack_have += static_cast<std::size_t>(received);
            if (ack_have == sizeof(ack_bytes)) {
                so2_silent_target ack{};
                std::memcpy(&ack, ack_bytes, sizeof(ack));
                ack_have = 0;
                if (!record_applied(ack)) {
                    disconnect_client_locked(current);
                }
            }
        } else if (received == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
            disconnect_client_locked(current);
            ack_have = 0;
        }
    }
    if (listener != INVALID_SOCKET) {
        g_listener.store(INVALID_SOCKET, std::memory_order_release);
        closesocket(listener);
    }
    {
        std::lock_guard<std::mutex> lock(g_send);
        const SOCKET client = g_client.exchange(INVALID_SOCKET);
        g_native_input_available.store(false, std::memory_order_release);
        g_native_input_fault.store(false, std::memory_order_release);
        g_outbox.clear();
        clear_applied();
        g_last_assist_ack = {};
        g_last_assist_ack_ms = 0;
        if (client != INVALID_SOCKET) closesocket(client);
    }
    WSACleanup();
    g_started.store(false, std::memory_order_release);
}

void start() {
    std::lock_guard<std::mutex> lock(g_lifecycle_mu);
    if (g_started.exchange(true)) return;
    if (g_thread.joinable()) g_thread.join();
    g_stop.store(false, std::memory_order_release);
    g_thread = std::thread(server);
}

void stop() {
    std::lock_guard<std::mutex> lifecycle(g_lifecycle_mu);
    g_stop.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> send_lock(g_send);
        const SOCKET client = g_client.exchange(INVALID_SOCKET);
        if (client != INVALID_SOCKET) {
            shutdown(client, SD_BOTH);
            closesocket(client);
        }
        g_outbox.clear();
        clear_applied();
        g_last_assist_ack = {};
        g_last_assist_ack_ms = 0;
        g_legacy_active.store(false, std::memory_order_release);
    }
    if (g_thread.joinable()) g_thread.join();
}

bool connected() {
    return g_client.load(std::memory_order_acquire) != INVALID_SOCKET ||
        g_legacy_active.load(std::memory_order_acquire);
}

bool assist_channel_connected() {
    return g_client.load(std::memory_order_acquire) != INVALID_SOCKET;
}

bool assist_applied(std::uint8_t requested_flags) {
    if (!requested_flags ||
        (requested_flags & (std::uint8_t)~SO2_SILENT_ASSIST_FLAG_MASK))
        return false;
    std::lock_guard<std::mutex> lock(g_send);
    return g_client.load(std::memory_order_acquire) != INVALID_SOCKET &&
        g_outbox.has_last_queued &&
        g_outbox.last_queued.assist_flags == requested_flags &&
        assist_ack_matches(g_outbox.last_queued, g_last_assist_ack,
                           g_last_assist_ack_ms, GetTickCount64());
}

void publish(bool valid, std::uint32_t tick, float x, float y, float z,
             std::uint32_t target_owner, float screen_distance,
             std::uint32_t local_owner, float origin_x, float origin_y,
             float origin_z, const WallShotScope* wall,
             const FireIdentity* fire, const AssistIdentity* assist,
             std::uint8_t assist_flags) {
    const bool wall_target = wall != nullptr;
    const bool fire_armed = fire != nullptr;
    constexpr std::uint8_t assist_mask = SO2_SILENT_NOSPREAD_FLAG |
        SO2_SILENT_RECOIL_CONTROL_FLAG;
    bool assist_active = assist && assist_flags &&
        (assist_flags & ~assist_mask) == 0 &&
        local_owner > 0 && local_owner <= SO2_SILENT_MAX_OWNER &&
        assist->local_actor_key && assist->weapon_part_key &&
        assist->weapon_object_key;
    if (assist_active && fire &&
        (assist->local_actor_key != fire->local_actor_key ||
         assist->weapon_part_key != fire->weapon_part_key ||
         assist->weapon_object_key != fire->weapon_object_key))
        assist_active = false;
    valid = valid && local_owner > 0 && local_owner < 64 &&
        target_owner > 0 && target_owner < 64 && target_owner != local_owner &&
        std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
        std::isfinite(origin_x) && std::isfinite(origin_y) &&
        std::isfinite(origin_z) &&
        (!wall || (wall->proof_epoch && wall->proof_sequence &&
                   wall->target_actor_key &&
                   std::isfinite(wall->proof_damage_mult) &&
                   wall->proof_damage_mult > 0.f &&
                   wall->proof_damage_mult <= 1.f)) &&
        (!fire || (fire->local_actor_key && fire->weapon_part_key &&
                   fire->weapon_object_key));
    // The legacy channel has no shot-time wall proof. Never send it a wall
    // target, even when a stale helper still owns the old socket.
    if (wall_target &&
        g_client.load(std::memory_order_acquire) == INVALID_SOCKET)
        valid = false;
    so2_silent_target packet{};
    packet.magic = SO2_SILENT_MAGIC;
    packet.tick = tick;
    packet.valid = valid ? 1 : 0;
    if (valid || assist_active) {
        packet.reserved[0] = static_cast<std::uint8_t>(local_owner);
        packet.reserved[1] = valid ? static_cast<std::uint8_t>(target_owner) : 0;
        packet.reserved[2] = SO2_SILENT_OWNER_MARKER |
            (valid && wall_target ? SO2_SILENT_WALL_FLAG : 0) |
            (valid && fire_armed ? SO2_SILENT_FIRE_ARMED_FLAG : 0);
        if (assist_active) {
            packet.assist_flags = assist_flags;
            packet.local_actor_key = assist->local_actor_key;
            packet.weapon_part_key = assist->weapon_part_key;
            packet.weapon_object_key = assist->weapon_object_key;
        }
    }
    if (valid) {
        packet.x = x;
        packet.y = y;
        packet.z = z;
        packet.origin_x = origin_x;
        packet.origin_y = origin_y;
        packet.origin_z = origin_z;
        if (wall) {
            packet.proof_epoch = wall->proof_epoch;
            packet.proof_sequence = wall->proof_sequence;
            packet.target_actor_key = wall->target_actor_key;
            packet.proof_damage_mult = wall->proof_damage_mult;
        }
        if (fire) {
            packet.local_actor_key = fire->local_actor_key;
            packet.weapon_part_key = fire->weapon_part_key;
            packet.weapon_object_key = fire->weapon_object_key;
        }
    }
    std::lock_guard<std::mutex> lock(g_send);
    if (!valid) clear_applied();
    const SOCKET client = g_client.load(std::memory_order_acquire);
    if (client == INVALID_SOCKET) {
        if (auto legacy = legacy_silent_bridge::resolve_exact_v70()) {
            legacy(valid, tick, valid ? x : 0.f,
                   valid ? y : 0.f, valid ? z : 0.f);
            remember_target(valid, x, y, z, target_owner, screen_distance,
                            local_owner);
            g_legacy_active.store(true, std::memory_order_release);
            if (valid) {
                g_sent_valid.fetch_add(1, std::memory_order_relaxed);
                g_last_valid_ms.store(GetTickCount64(), std::memory_order_relaxed);
            } else {
                g_sent_invalid.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            remember_target(false, 0.f, 0.f, 0.f, 0, 0.f, 0);
            g_legacy_active.store(false, std::memory_order_release);
            g_no_client.fetch_add(1, std::memory_order_relaxed);
        }
        maybe_log_status(valid);
        return;
    }
    g_legacy_active.store(false, std::memory_order_release);
    const auto now = GetTickCount64();
    if (!g_outbox.should_queue(packet, now, k_target_heartbeat_ms)) {
        remember_target(valid, x, y, z, target_owner, screen_distance,
                        local_owner);
        maybe_log_status(valid);
        return;
    }
    packet.tick = ++g_wire_sequence;
    if (!packet.tick) packet.tick = ++g_wire_sequence;
    if (!valid) invalidate_applied_before(packet.tick + 1u);
    // The network worker finishes partial nonblocking sends and collapses
    // later unsent updates. The render thread only copies this one packet.
    g_outbox.enqueue(packet, now);
    remember_target(valid, x, y, z, target_owner, screen_distance,
                    local_owner);
    maybe_log_status(valid);
}

} // namespace so2::silent_bridge
