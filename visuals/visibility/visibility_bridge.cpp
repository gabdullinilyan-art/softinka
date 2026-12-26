#include <winsock2.h>
#include <ws2tcpip.h>
#include "visuals/visibility/visibility_bridge.hpp"
#include "core/common.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace so2::visibility_bridge {
namespace {

constexpr std::uint64_t k_fresh_ms = 100;
constexpr std::uint64_t k_hitbox_fresh_ms = 75;
// A wall proof depends on the exact path through the obstacle. Do not carry
// it across another Unity tick or a meaningful change in muzzle position.
constexpr std::uint64_t k_wall_hitbox_fresh_ms = 35;
constexpr float k_wall_muzzle_tolerance_squared = .02f * .02f;
// The guest retains a positive proof for 75 ms from its creation. The host
// keeps its identifier for a shorter interval, measured from both the first
// receipt and the original request, while fresh Unity replies still confirm
// the same target geometry and penetration ratio.
constexpr std::uint64_t k_wall_proof_receipt_lease_ms = 50;
constexpr std::uint64_t k_wall_proof_request_lease_ms = 60;
constexpr float k_wall_proof_geometry_tolerance_squared = .001f * .001f;
// Aim retains strict geometry near thin cover. ESP is a visual classification:
// its skeleton snapshots update about every 33 ms, independently of the
// Physics reply. A 10 cm displacement is less than one running frame.
constexpr float k_point_tolerance_squared = .10f * .10f;
constexpr float k_origin_tolerance_squared = .10f * .10f;
// The guest answers with the Unity-tick HitTransform muzzle. Its request may
// trail the 30 Hz host sample while moving; the current sample and the actual
// generated shot each must remain within 20 cm of that verified origin.
constexpr float k_exact_muzzle_tolerance_squared = .20f * .20f;
constexpr float k_request_muzzle_tolerance_squared = .45f * .45f;
constexpr std::uint64_t k_esp_fresh_ms = 150;
constexpr float k_esp_point_tolerance_squared = .45f * .45f;
constexpr float k_esp_origin_tolerance_squared = .45f * .45f;

enum class HitboxResult : std::size_t {
    no_answer, stale, scope, muzzle, no_target, pose,
    no_exact, blocked, bad_geometry, accepted, count
};
std::array<std::atomic<std::uint64_t>,
           static_cast<std::size_t>(HitboxResult::count)> g_hitbox_results{};

std::optional<HitboxGeometry> hitbox_reject(HitboxResult reason) {
    g_hitbox_results[static_cast<std::size_t>(reason)].fetch_add(
        1, std::memory_order_relaxed);
    return std::nullopt;
}

void hitbox_accepted() {
    g_hitbox_results[static_cast<std::size_t>(HitboxResult::accepted)].fetch_add(
        1, std::memory_order_relaxed);
}

struct Publication {
    so2_visibility_request packet{};
    std::uint64_t published_ms = 0;
    std::uint64_t mode_generation = 0;
    bool host_muzzle = false;
    bool valid = false;
};

struct Answer {
    so2_visibility_request request{};
    so2_visibility_response response{};
    std::uint64_t published_ms = 0;
    std::uint64_t received_ms = 0;
    std::uint64_t mode_generation = 0;
    bool host_muzzle = false;
    bool valid = false;
};

struct WallProofLease {
    WallScope scope{};
    Vector3 center{};
    Vector3 impact{};
    Vector3 origin{};
    std::uint64_t actor_key = 0;
    std::uint64_t epoch = 0;
    std::uint64_t sequence = 0;
    std::uint64_t request_ms = 0;
    std::uint64_t received_ms = 0;
    std::uint32_t guest_pid = 0;
    std::uint16_t instance = 0;
    std::uint8_t local_owner = 0;
    std::uint8_t owner = 0;
    std::uint8_t human_bone = 0;
    float damage_ratio = 0.f;
};

std::mutex g_state_mu;
Publication g_latest;
Answer g_answer;
// Owners are unique in a visibility packet; one short lease per target owner
// avoids one actor's probe evicting another actor's pending ACK.
std::array<WallProofLease, 64> g_wall_proof_leases{};
std::uint64_t g_mode_generation = 0;
bool g_connected = false;
std::uint64_t g_connection_epoch = 0;

std::mutex g_lifecycle_mu;
std::thread g_thread;
std::atomic<bool> g_started{false};
std::atomic<bool> g_stop{false};
std::atomic<SOCKET> g_client{INVALID_SOCKET};
std::atomic<SOCKET> g_listener{INVALID_SOCKET};
std::atomic<std::uint64_t> g_epoch_serial{0};

bool finite(Vector3 point) {
    return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

bool wall_scope_valid(const WallScope& scope) {
    return scope.enabled && scope.local_actor_key && scope.weapon_object &&
        scope.weapon_part && scope.damage_object && scope.weapon_id &&
        scope.penetration_power > 0 && scope.penetration_power <= 1000;
}

bool same_wall_request(const so2_visibility_request& a,
                       const so2_visibility_request& b) {
    return a.auto_wall == b.auto_wall &&
        a.local_actor_key == b.local_actor_key &&
        a.weapon_object == b.weapon_object &&
        a.weapon_part == b.weapon_part &&
        a.damage_object == b.damage_object &&
        a.penetration_power == b.penetration_power &&
        a.weapon_instance == b.weapon_instance &&
        a.weapon_id == b.weapon_id;
}

bool same_wall_scope(const so2_visibility_request& request,
                     const WallScope& scope) {
    return wall_scope_valid(scope) && request.auto_wall == 1 &&
        request.local_actor_key == scope.local_actor_key &&
        request.weapon_object == scope.weapon_object &&
        request.weapon_part == scope.weapon_part &&
        request.damage_object == scope.damage_object &&
        request.penetration_power == scope.penetration_power &&
        request.weapon_instance == scope.weapon_instance &&
        request.weapon_id == scope.weapon_id;
}

WallScope wall_scope_from(const so2_visibility_request& request) {
    return {request.local_actor_key, request.weapon_object,
            request.weapon_part, request.damage_object,
            request.penetration_power, request.weapon_instance,
            request.weapon_id, request.auto_wall == 1};
}

float distance_squared(Vector3 a, Vector3 b) {
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return dx*dx + dy*dy + dz*dz;
}

Vector3 point_at(const float point[3]) {
    return {point[0], point[1], point[2]};
}

void clear_connection() {
    std::lock_guard<std::mutex> lock(g_state_mu);
    g_connected = false;
    g_connection_epoch = 0;
    g_answer = {};
    g_wall_proof_leases = {};
}

std::uint64_t next_epoch() {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    const auto serial = g_epoch_serial.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto epoch = static_cast<std::uint64_t>(counter.QuadPart) ^
        (GetTickCount64() << 17) ^ (serial << 47) ^
        (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) ^
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&g_thread));
    return epoch ? epoch : serial;
}

bool send_exact(SOCKET socket, const void* data, std::size_t size) {
    const char* cursor = static_cast<const char*>(data);
    while (size && !g_stop.load(std::memory_order_acquire)) {
        const int sent = send(socket, cursor, static_cast<int>(size), 0);
        if (sent <= 0) return false;
        cursor += sent;
        size -= static_cast<std::size_t>(sent);
    }
    return size == 0;
}

bool recv_exact(SOCKET socket, void* data, std::size_t size) {
    char* cursor = static_cast<char*>(data);
    while (size && !g_stop.load(std::memory_order_acquire)) {
        const int received = recv(socket, cursor, static_cast<int>(size), 0);
        if (received <= 0) return false;
        cursor += received;
        size -= static_cast<std::size_t>(received);
    }
    return size == 0;
}

bool valid_response(const so2_visibility_request& request,
                    const so2_visibility_response& response) {
    if (response.magic != SO2_VISIBILITY_RESPONSE_MAGIC ||
        response.version != SO2_VISIBILITY_VERSION ||
        response.size != sizeof(response) ||
        response.epoch != request.epoch ||
        response.sequence != request.sequence ||
        response.guest_pid != request.guest_pid ||
        response.local_owner != request.local_owner ||
        (response.reserved & ~SO2_VISIBILITY_USED_MUZZLE) != 0 ||
        ((response.reserved & SO2_VISIBILITY_USED_MUZZLE) &&
         !(request.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE)) ||
        response.target_count != request.target_count) return false;
    if (response.reserved & SO2_VISIBILITY_USED_MUZZLE) {
        if (!finite(point_at(response.muzzle_origin)) ||
            distance_squared(point_at(response.muzzle_origin),
                             point_at(request.origin)) > 2.5f * 2.5f)
            return false;
    } else if (response.muzzle_origin[0] != 0.f ||
               response.muzzle_origin[1] != 0.f ||
               response.muzzle_origin[2] != 0.f) {
        return false;
    }
    for (std::size_t i = 0; i < request.target_count; ++i) {
        const auto& sent = request.targets[i];
        const auto& received = response.targets[i];
        const std::uint32_t allowed =
            (std::uint32_t{1} << sent.point_count) - 1u;
        if (received.actor_key != sent.actor_key || received.owner != sent.owner ||
            received.state > SO2_VISIBILITY_INVISIBLE ||
            (received.checked_mask & ~allowed) != 0 ||
            (received.blocked_mask & ~received.checked_mask) != 0 ||
            received.hitbox_point_index != sent.hitbox_point_index ||
            received.hitbox_status > SO2_VISIBILITY_HITBOX_GEOMETRY ||
            received.reserved >= SO2_VISIBILITY_HITBOX_DIAG_COUNT ||
            received.penetration_state > SO2_VISIBILITY_PEN_PENETRABLE ||
            received.penetration_reason > SO2_VISIBILITY_PEN_DIAG_POWER ||
            !std::isfinite(received.damage_mult)) return false;
        if (sent.hitbox_point_index == UINT8_MAX) {
            if (sent.human_bone != UINT8_MAX || sent.instance != 0 ||
                received.hitbox_status != 0 ||
                received.reserved != SO2_VISIBILITY_HITBOX_DIAG_NONE ||
                received.penetration_state != SO2_VISIBILITY_PEN_UNKNOWN ||
                received.damage_mult != 0.f) return false;
        } else {
            if (sent.hitbox_point_index >= sent.point_count ||
                sent.human_bone >= 55) return false;
            const auto bit = std::uint32_t{1} << sent.hitbox_point_index;
            if (received.hitbox_status == SO2_VISIBILITY_HITBOX_CONFIRMED &&
                (!(received.checked_mask & bit) ||
                 (received.blocked_mask & bit) ||
                 received.reserved != SO2_VISIBILITY_HITBOX_DIAG_NONE ||
                 !finite(point_at(received.hitbox_center)) ||
                 !finite(point_at(received.hitbox_impact)))) return false;
            if (received.hitbox_status == SO2_VISIBILITY_HITBOX_GEOMETRY &&
                (!(received.checked_mask & bit) ||
                 !(received.blocked_mask & bit) ||
                 received.reserved != SO2_VISIBILITY_HITBOX_DIAG_WORLD_BLOCKED ||
                 !finite(point_at(received.hitbox_center)) ||
                 !finite(point_at(received.hitbox_impact)))) return false;
            if (received.penetration_state == SO2_VISIBILITY_PEN_PENETRABLE) {
                if (request.auto_wall != 1 || request.penetration_power <= 0 ||
                    received.hitbox_status != SO2_VISIBILITY_HITBOX_GEOMETRY ||
                    received.penetration_reason != SO2_VISIBILITY_PEN_DIAG_NONE ||
                    received.damage_mult <= 0.f ||
                    received.damage_mult > 1.f) return false;
            } else if (received.damage_mult != 0.f ||
                       (received.penetration_state == SO2_VISIBILITY_PEN_SOLID &&
                        received.hitbox_status != SO2_VISIBILITY_HITBOX_GEOMETRY)) {
                return false;
            }
        }
    }
    return true;
}

void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        LOG("[visibility-bridge] WSAStartup failed");
        g_started.store(false, std::memory_order_release);
        return;
    }

    SOCKET listener = INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(SO2_VISIBILITY_PORT);
    address.sin_addr.s_addr = INADDR_ANY;
    for (unsigned attempt = 0; attempt < 50 && !g_stop.load(); ++attempt) {
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) break;
        int yes = 1;
        if (setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char*>(&yes), sizeof(yes)) == 0 &&
            bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
            listen(listener, 1) == 0) break;
        closesocket(listener);
        listener = INVALID_SOCKET;
        Sleep(100);
    }
    if (listener == INVALID_SOCKET) {
        if (!g_stop.load()) LOG("[visibility-bridge] port %d unavailable", SO2_VISIBILITY_PORT);
        WSACleanup();
        g_started.store(false, std::memory_order_release);
        return;
    }
    g_listener.store(listener, std::memory_order_release);
    u_long nonblocking = 1;
    if (ioctlsocket(listener, FIONBIO, &nonblocking) != 0) {
        LOG("[visibility-bridge] listener nonblocking setup failed: %d", WSAGetLastError());
        closesocket(listener);
        g_listener.store(INVALID_SOCKET, std::memory_order_release);
        WSACleanup();
        g_started.store(false, std::memory_order_release);
        return;
    }
    LOG("[visibility-bridge] listening on port %d", SO2_VISIBILITY_PORT);

    SOCKET client = INVALID_SOCKET;
    std::uint64_t epoch = 0, sequence = 0, next_error_log = 0, next_status_log = 0;
    std::uint64_t rtt_count = 0, rtt_sum = 0, rtt_max = 0;
    std::uint64_t rtt_over_32 = 0, rtt_over_75 = 0, rtt_over_100 = 0;
    std::uint64_t unpublished = 0;
    std::uint64_t exact_response_count = 0, exact_requested = 0,
                  exact_confirmed = 0;
    std::array<std::uint64_t, SO2_VISIBILITY_HITBOX_DIAG_COUNT>
        exact_failures{};
    static constexpr std::array<const char*, SO2_VISIBILITY_HITBOX_DIAG_COUNT>
        exact_stage_names{{"unknown", "profile", "actor_model",
            "bone_collider", "bounds", "pose_hint", "closest_point",
            "distance", "collider_raycast", "impact", "identity",
            "muzzle_drift", "query_budget", "raycast_budget",
            "bad_segment", "world_blocked", "guest_unavailable"}};
    auto disconnect = [&] {
        if (client != INVALID_SOCKET) {
            g_client.store(INVALID_SOCKET, std::memory_order_release);
            shutdown(client, SD_BOTH);
            closesocket(client);
            client = INVALID_SOCKET;
        }
        clear_connection();
        epoch = sequence = 0;
    };

    while (!g_stop.load(std::memory_order_acquire)) {
        const SOCKET incoming = accept(listener, nullptr, nullptr);
        if (incoming != INVALID_SOCKET) {
            disconnect();
            client = incoming;
            // Winsock accepts the listener's nonblocking mode. The protocol
            // below uses blocking exact reads guarded by socket timeouts.
            u_long blocking = 0;
            const DWORD timeout_ms = 500;
            int no_delay = 1;
            if (ioctlsocket(client, FIONBIO, &blocking) != 0 ||
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                           reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms)) != 0 ||
                setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                           reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms)) != 0 ||
                setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                           reinterpret_cast<const char*>(&no_delay), sizeof(no_delay)) != 0) {
                disconnect();
                continue;
            }
            g_client.store(client, std::memory_order_release);
            epoch = next_epoch();
            sequence = 0;
            {
                std::lock_guard<std::mutex> lock(g_state_mu);
                g_connected = true;
                g_connection_epoch = epoch;
            }
            LOG("[visibility-bridge] guest connected epoch=%llu",
                static_cast<unsigned long long>(epoch));
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            LOG("[visibility-bridge] accept failed: %d", WSAGetLastError());
            break;
        }
        if (client == INVALID_SOCKET) {
            Sleep(20);
            continue;
        }

        Publication published;
        {
            std::lock_guard<std::mutex> lock(g_state_mu);
            published = g_latest;
        }
        const auto now = GetTickCount64();
        if (!published.valid || !published.published_ms || now < published.published_ms ||
            now - published.published_ms > k_fresh_ms) {
            Sleep(20);
            continue;
        }
        auto request = published.packet;
        request.epoch = epoch;
        request.sequence = ++sequence;
        so2_visibility_response response{};
        if (!send_exact(client, &request, sizeof(request)) ||
            !recv_exact(client, &response, sizeof(response)) ||
            !valid_response(request, response)) {
            if (now >= next_error_log) {
                next_error_log = now + 3000;
                LOG("[visibility-bridge] request/response failed seq=%llu wsa=%d",
                    static_cast<unsigned long long>(sequence), WSAGetLastError());
            }
            disconnect();
            continue;
        }
        const auto received_ms = GetTickCount64();
        const auto latency_ms = received_ms >= published.published_ms ?
            received_ms - published.published_ms : 0;
        ++rtt_count;
        rtt_sum += latency_ms;
        rtt_max = (std::max)(rtt_max, latency_ms);
        rtt_over_32 += latency_ms > 32;
        rtt_over_75 += latency_ms > 75;
        rtt_over_100 += latency_ms > 100;
        ++exact_response_count;
        for (std::size_t i = 0; i < request.target_count; ++i) {
            if (request.targets[i].hitbox_point_index ==
                SO2_VISIBILITY_NO_HITBOX) continue;
            ++exact_requested;
            if (response.targets[i].hitbox_status ==
                SO2_VISIBILITY_HITBOX_CONFIRMED) {
                ++exact_confirmed;
            } else {
                ++exact_failures[response.targets[i].reserved];
            }
        }
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(g_state_mu);
            if (g_latest.valid && g_connection_epoch == epoch &&
                g_latest.mode_generation == published.mode_generation &&
                g_latest.packet.guest_pid == request.guest_pid &&
                g_latest.packet.local_owner == request.local_owner &&
                g_latest.packet.reserved == request.reserved &&
                same_wall_request(g_latest.packet, request) &&
                g_latest.host_muzzle == published.host_muzzle &&
                received_ms >= published.published_ms &&
                received_ms - published.published_ms <= k_fresh_ms) {
                g_answer = {request, response, published.published_ms, received_ms,
                            published.mode_generation, published.host_muzzle, true};
                accepted = true;
            }
        }
        unpublished += !accepted;
        if (received_ms >= next_status_log) {
            next_status_log = received_ms + 3000;
            unsigned checked = 0, blocked = 0, frame_exact_requested = 0,
                     frame_exact_confirmed = 0;
            for (std::size_t i = 0; i < response.target_count; ++i) {
                auto mask = response.targets[i].checked_mask;
                auto walls = response.targets[i].blocked_mask;
                for (; mask; mask >>= 1) checked += mask & 1u;
                for (; walls; walls >>= 1) blocked += walls & 1u;
                if (request.targets[i].hitbox_point_index != SO2_VISIBILITY_NO_HITBOX) {
                    ++frame_exact_requested;
                    frame_exact_confirmed += response.targets[i].hitbox_status ==
                        SO2_VISIBILITY_HITBOX_CONFIRMED;
                }
            }
            LOG("[visibility-bridge] pid=%u seq=%llu targets=%u checked=%u blocked=%u exact=%u/%u muzzle=%u latency=%llums",
                response.guest_pid, static_cast<unsigned long long>(sequence),
                response.target_count, checked, blocked, frame_exact_confirmed,
                frame_exact_requested,
                static_cast<unsigned>((response.reserved & SO2_VISIBILITY_USED_MUZZLE) != 0),
                static_cast<unsigned long long>(received_ms - published.published_ms));
            std::array<std::uint64_t, static_cast<std::size_t>(HitboxResult::count)> counts{};
            for (std::size_t i = 0; i < counts.size(); ++i)
                counts[i] = g_hitbox_results[i].exchange(0, std::memory_order_relaxed);
            LOG("[visibility-diagnostics] rtt_n=%llu avg=%llums max=%llums over32=%llu over75=%llu over100=%llu unpublished=%llu hitbox(no_answer=%llu stale=%llu scope=%llu muzzle=%llu no_target=%llu pose=%llu no_exact=%llu blocked=%llu bad_geometry=%llu accepted=%llu)",
                static_cast<unsigned long long>(rtt_count),
                static_cast<unsigned long long>(rtt_count ? rtt_sum / rtt_count : 0),
                static_cast<unsigned long long>(rtt_max),
                static_cast<unsigned long long>(rtt_over_32),
                static_cast<unsigned long long>(rtt_over_75),
                static_cast<unsigned long long>(rtt_over_100),
                static_cast<unsigned long long>(unpublished),
                static_cast<unsigned long long>(counts[0]),
                static_cast<unsigned long long>(counts[1]),
                static_cast<unsigned long long>(counts[2]),
                static_cast<unsigned long long>(counts[3]),
                static_cast<unsigned long long>(counts[4]),
                static_cast<unsigned long long>(counts[5]),
                static_cast<unsigned long long>(counts[6]),
                static_cast<unsigned long long>(counts[7]),
                static_cast<unsigned long long>(counts[8]),
                static_cast<unsigned long long>(counts[9]));
            LOG("[visibility-exact] responses=%llu requested=%llu confirmed=%llu",
                static_cast<unsigned long long>(exact_response_count),
                static_cast<unsigned long long>(exact_requested),
                static_cast<unsigned long long>(exact_confirmed));
            for (std::size_t stage = 0; stage < exact_failures.size(); ++stage)
                if (exact_failures[stage])
                    LOG("[visibility-exact-stage] stage=%zu name=%s replies=%llu",
                        stage, exact_stage_names[stage],
                        static_cast<unsigned long long>(exact_failures[stage]));
            rtt_count = rtt_sum = rtt_max = 0;
            rtt_over_32 = rtt_over_75 = rtt_over_100 = unpublished = 0;
            exact_response_count = exact_requested = exact_confirmed = 0;
            exact_failures.fill(0);
        }
        bool exact_query = false;
        for (std::size_t i = 0; i < request.target_count; ++i) {
            if (request.targets[i].hitbox_point_index !=
                SO2_VISIBILITY_NO_HITBOX) {
                exact_query = true;
                break;
            }
        }
        // One request is in flight and Unity can answer at most once per
        // game tick. A shorter exact-query cooldown removes avoidable idle
        // time while retaining a bounded request rate on fast render loops.
        Sleep(exact_query ? 8 : 30);
    }
    disconnect();
    g_listener.store(INVALID_SOCKET, std::memory_order_release);
    closesocket(listener);
    WSACleanup();
    g_started.store(false, std::memory_order_release);
}

} // namespace

void start() {
    std::lock_guard<std::mutex> lifecycle(g_lifecycle_mu);
    if (g_started.exchange(true, std::memory_order_acq_rel)) return;
    if (g_thread.joinable()) g_thread.join();
    g_stop.store(false, std::memory_order_release);
    g_thread = std::thread(server);
}

void stop() {
    std::lock_guard<std::mutex> lifecycle(g_lifecycle_mu);
    g_stop.store(true, std::memory_order_release);
    const SOCKET client = g_client.load(std::memory_order_acquire);
    if (client != INVALID_SOCKET) shutdown(client, SD_BOTH);
    if (g_thread.joinable()) g_thread.join();
    clear_connection();
}

bool connected() {
    std::lock_guard<std::mutex> lock(g_state_mu);
    return g_connected;
}

void publish(std::uint32_t guest_pid, std::uint8_t local_owner, Vector3 origin,
             const Candidate* targets, std::size_t count,
             bool require_muzzle, bool host_muzzle, const WallScope* wall) {
    Publication next;
    next.host_muzzle = host_muzzle;
    bool valid = guest_pid > 0 && local_owner > 0 && local_owner < 64 &&
        finite(origin) && targets && count > 0 && count <= SO2_VISIBILITY_MAX_TARGETS;
    if (wall && wall->enabled &&
        (!wall_scope_valid(*wall) || !require_muzzle || !host_muzzle))
        valid = false;
    if (valid) {
        auto& packet = next.packet;
        packet.magic = SO2_VISIBILITY_REQUEST_MAGIC;
        packet.version = SO2_VISIBILITY_VERSION;
        packet.size = static_cast<std::uint16_t>(sizeof(packet));
        packet.guest_pid = guest_pid;
        packet.local_owner = local_owner;
        packet.target_count = static_cast<std::uint8_t>(count);
        packet.reserved = require_muzzle ? SO2_VISIBILITY_REQUIRE_MUZZLE : 0;
        packet.origin[0] = origin.x;
        packet.origin[1] = origin.y;
        packet.origin[2] = origin.z;
        if (wall && wall->enabled) {
            packet.local_actor_key = wall->local_actor_key;
            packet.weapon_object = wall->weapon_object;
            packet.weapon_part = wall->weapon_part;
            packet.damage_object = wall->damage_object;
            packet.penetration_power = wall->penetration_power;
            packet.weapon_instance = wall->weapon_instance;
            packet.weapon_id = wall->weapon_id;
            packet.auto_wall = 1;
        }
        std::uint64_t seen_owners = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto& source = targets[i];
            if (!source.actor_key || source.owner == 0 || source.owner >= 64 ||
                source.owner == local_owner || source.point_count == 0 ||
                source.point_count > SO2_VISIBILITY_MAX_POINTS ||
                (seen_owners & (std::uint64_t{1} << source.owner))) {
                valid = false;
                break;
            }
            seen_owners |= std::uint64_t{1} << source.owner;
            auto& target = packet.targets[i];
            target.actor_key = source.actor_key;
            target.owner = source.owner;
            target.point_count = source.point_count;
            if (source.geometry_requested) {
                if (source.hitbox_point_index >= source.point_count ||
                    source.human_bone >= 55) {
                    valid = false;
                    break;
                }
                target.instance = source.instance;
                target.hitbox_point_index = source.hitbox_point_index;
                target.human_bone = source.human_bone;
            } else {
                target.instance = 0;
                target.hitbox_point_index = UINT8_MAX;
                target.human_bone = UINT8_MAX;
            }
            for (std::size_t j = 0; j < source.point_count; ++j) {
                const auto& point = source.points[j];
                if (!finite(point) || distance_squared(origin, point) > 1000.f*1000.f) {
                    valid = false;
                    break;
                }
                target.points[j][0] = point.x;
                target.points[j][1] = point.y;
                target.points[j][2] = point.z;
            }
            if (!valid) break;
        }
    }
    next.valid = valid;
    next.published_ms = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_state_mu);
    if (!next.valid || !g_latest.valid ||
        g_latest.packet.guest_pid != next.packet.guest_pid ||
        g_latest.packet.local_owner != next.packet.local_owner ||
        g_latest.packet.reserved != next.packet.reserved ||
        !same_wall_request(g_latest.packet, next.packet) ||
        g_latest.host_muzzle != next.host_muzzle) {
        g_answer = {};
        g_wall_proof_leases = {};
        ++g_mode_generation;
    }
    next.mode_generation = g_mode_generation;
    g_latest = next;
}

static SceneVisibility lookup_with_limits(std::uint32_t guest_pid,
                       std::uint64_t actor_key, std::uint8_t owner,
                       Vector3 current_point, std::uint64_t fresh_ms,
                       float point_tolerance_squared,
                       float origin_tolerance_squared,
                       bool preserve_point_index, bool require_muzzle) {
    if (!guest_pid || !actor_key || owner == 0 || owner >= 64 || !finite(current_point))
        return SceneVisibility::unknown;
    std::lock_guard<std::mutex> lock(g_state_mu);
    const auto now = GetTickCount64();
    if (!g_connected || !g_connection_epoch || !g_latest.valid || !g_answer.valid ||
        now < g_latest.published_ms || now - g_latest.published_ms > fresh_ms ||
        now < g_answer.received_ms || now - g_answer.received_ms > fresh_ms ||
        g_latest.packet.guest_pid != guest_pid ||
        g_answer.request.guest_pid != guest_pid ||
        g_answer.response.guest_pid != guest_pid ||
        g_answer.request.epoch != g_connection_epoch ||
        g_answer.response.epoch != g_connection_epoch ||
        g_answer.request.sequence != g_answer.response.sequence ||
        g_answer.request.local_owner != g_latest.packet.local_owner ||
        g_answer.request.reserved != g_latest.packet.reserved ||
        !same_wall_request(g_answer.request, g_latest.packet) ||
        g_answer.mode_generation != g_latest.mode_generation ||
        g_answer.host_muzzle != g_latest.host_muzzle ||
        (require_muzzle &&
         !((g_latest.host_muzzle && g_answer.host_muzzle &&
            !(g_latest.packet.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE) &&
            !(g_answer.request.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE)) ||
           ((g_latest.packet.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE) &&
            (g_answer.request.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE) &&
            (g_answer.response.reserved & SO2_VISIBILITY_USED_MUZZLE)))))
        return SceneVisibility::unknown;

    const bool guest_muzzle = require_muzzle &&
        (g_latest.packet.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE) &&
        (g_answer.request.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE) &&
        (g_answer.response.reserved & SO2_VISIBILITY_USED_MUZZLE);
    if (guest_muzzle) {
        const Vector3 exact_origin = point_at(g_answer.response.muzzle_origin);
        if (!finite(exact_origin) ||
            distance_squared(exact_origin,
                             point_at(g_latest.packet.origin)) >
                k_exact_muzzle_tolerance_squared ||
            distance_squared(exact_origin,
                             point_at(g_answer.request.origin)) >
                k_request_muzzle_tolerance_squared)
            return SceneVisibility::unknown;
    } else if (distance_squared(point_at(g_answer.request.origin),
                                point_at(g_latest.packet.origin)) >
                   origin_tolerance_squared) {
        return SceneVisibility::unknown;
    }

    const so2_visibility_target* current = nullptr;
    for (std::size_t i = 0; i < g_latest.packet.target_count; ++i) {
        const auto& target = g_latest.packet.targets[i];
        if (target.actor_key == actor_key && target.owner == owner) {
            current = &target;
            break;
        }
    }
    if (!current) return SceneVisibility::unknown;
    std::size_t current_index = current->point_count;
    float current_distance = point_tolerance_squared;
    for (std::size_t j = 0; j < current->point_count; ++j) {
        const float distance = distance_squared(current_point,
                                                point_at(current->points[j]));
        if (distance <= current_distance) {
            current_distance = distance;
            current_index = j;
        }
    }
    if (current_index == current->point_count) return SceneVisibility::unknown;

    for (std::size_t i = 0; i < g_answer.request.target_count; ++i) {
        const auto& target = g_answer.request.targets[i];
        const auto& result = g_answer.response.targets[i];
        if (target.actor_key != actor_key || target.owner != owner ||
            result.actor_key != actor_key || result.owner != owner) continue;
        std::size_t nearest = target.point_count;
        if (preserve_point_index) {
            if (target.point_count != current->point_count ||
                distance_squared(current_point, point_at(target.points[current_index])) >
                    point_tolerance_squared) return SceneVisibility::unknown;
            nearest = current_index;
        } else {
            float distance = point_tolerance_squared;
            for (std::size_t j = 0; j < target.point_count; ++j) {
                const float candidate = distance_squared(current_point,
                                                         point_at(target.points[j]));
                if (candidate <= distance) {
                    distance = candidate;
                    nearest = j;
                }
            }
        }
        if (nearest == target.point_count) return SceneVisibility::unknown;
        const std::uint32_t bit = std::uint32_t{1} << nearest;
        if (!(result.checked_mask & bit)) return SceneVisibility::unknown;
        return (result.blocked_mask & bit) ? SceneVisibility::invisible : SceneVisibility::visible;
    }
    return SceneVisibility::unknown;
}

SceneVisibility lookup(std::uint32_t guest_pid, std::uint64_t actor_key,
                       std::uint8_t owner, Vector3 current_point) {
    return lookup_with_limits(guest_pid, actor_key, owner, current_point,
                              k_fresh_ms, k_point_tolerance_squared,
                              k_origin_tolerance_squared, false, false);
}

SceneVisibility lookup_muzzle(std::uint32_t guest_pid,
                              std::uint64_t actor_key, std::uint8_t owner,
                              Vector3 current_point) {
    return lookup_with_limits(guest_pid, actor_key, owner, current_point,
                              k_fresh_ms, k_point_tolerance_squared,
                              k_origin_tolerance_squared, false, true);
}

SceneVisibility lookup_esp(std::uint32_t guest_pid, std::uint64_t actor_key,
                           std::uint8_t owner, Vector3 current_point) {
    return lookup_with_limits(guest_pid, actor_key, owner, current_point,
                              k_esp_fresh_ms, k_esp_point_tolerance_squared,
                              k_esp_origin_tolerance_squared, true, false);
}

std::optional<HitboxGeometry> lookup_hitbox(std::uint32_t guest_pid,
    std::uint64_t actor_key, std::uint8_t owner, std::uint16_t instance,
    std::uint8_t human_bone, Vector3 current_hint, Vector3 current_origin,
    const WallScope* wall) {
    if (!guest_pid || !actor_key || !owner || owner >= 64 ||
        human_bone >= 55 || !finite(current_hint) || !finite(current_origin))
        return hitbox_reject(HitboxResult::no_target);
    if (wall && !wall_scope_valid(*wall))
        return hitbox_reject(HitboxResult::scope);
    std::lock_guard<std::mutex> lock(g_state_mu);
    const auto now = GetTickCount64();
    if (!g_connected || !g_connection_epoch || !g_latest.valid || !g_answer.valid)
        return hitbox_reject(HitboxResult::no_answer);
    if (now < g_latest.published_ms ||
        now - g_latest.published_ms > k_hitbox_fresh_ms ||
        now < g_answer.received_ms ||
        now - g_answer.received_ms > k_hitbox_fresh_ms)
        return hitbox_reject(HitboxResult::stale);
    if (!g_latest.host_muzzle || !g_answer.host_muzzle ||
        !(g_latest.packet.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE) ||
        !(g_answer.request.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE) ||
        !(g_answer.response.reserved & SO2_VISIBILITY_USED_MUZZLE))
        return hitbox_reject(HitboxResult::muzzle);
    if (
        g_latest.packet.guest_pid != guest_pid ||
        g_answer.request.guest_pid != guest_pid ||
        g_answer.response.guest_pid != guest_pid ||
        g_answer.request.epoch != g_connection_epoch ||
        g_answer.response.epoch != g_connection_epoch ||
        g_answer.request.sequence != g_answer.response.sequence ||
        g_answer.mode_generation != g_latest.mode_generation ||
        g_answer.request.local_owner != g_latest.packet.local_owner ||
        g_answer.request.reserved != g_latest.packet.reserved ||
        !same_wall_request(g_answer.request, g_latest.packet) ||
        (wall && (!same_wall_scope(g_latest.packet, *wall) ||
                  !same_wall_scope(g_answer.request, *wall))))
        return hitbox_reject(HitboxResult::scope);
    if (
        distance_squared(current_origin,
                         point_at(g_latest.packet.origin)) >
            k_origin_tolerance_squared ||
        !finite(point_at(g_answer.response.muzzle_origin)) ||
        distance_squared(point_at(g_answer.request.origin),
                         point_at(g_answer.response.muzzle_origin)) >
            k_request_muzzle_tolerance_squared ||
        distance_squared(current_origin,
                         point_at(g_answer.response.muzzle_origin)) >
            k_exact_muzzle_tolerance_squared)
        return hitbox_reject(HitboxResult::muzzle);

    const so2_visibility_target* latest = nullptr;
    for (std::size_t i = 0; i < g_latest.packet.target_count; ++i) {
        const auto& target = g_latest.packet.targets[i];
        if (target.actor_key == actor_key && target.owner == owner) {
            latest = &target;
            break;
        }
    }
    if (!latest || latest->instance != instance ||
        latest->human_bone != human_bone ||
        latest->hitbox_point_index >= latest->point_count)
        return hitbox_reject(HitboxResult::no_target);
    if (distance_squared(current_hint,
            point_at(latest->points[latest->hitbox_point_index])) >
            k_point_tolerance_squared)
        return hitbox_reject(HitboxResult::pose);

    for (std::size_t i = 0; i < g_answer.request.target_count; ++i) {
        const auto& sent = g_answer.request.targets[i];
        const auto& received = g_answer.response.targets[i];
        if (sent.actor_key != actor_key || sent.owner != owner) continue;
        // The host can reorder nearby FOV probe points before the next guest
        // reply. The indices belong to their own packets; actor incarnation,
        // named collider and both independently checked pose hints establish
        // whether this exact answer still applies.
        if (sent.instance != instance || sent.human_bone != human_bone ||
            sent.hitbox_point_index >= sent.point_count ||
            received.hitbox_point_index != sent.hitbox_point_index)
            return hitbox_reject(HitboxResult::no_target);
        const auto bit = std::uint32_t{1} << sent.hitbox_point_index;
        if (!(received.checked_mask & bit))
            return hitbox_reject(HitboxResult::no_exact);
        const bool blocked = (received.blocked_mask & bit) != 0;
        if (blocked) {
            if (!wall ||
                received.hitbox_status != SO2_VISIBILITY_HITBOX_GEOMETRY ||
                received.penetration_state != SO2_VISIBILITY_PEN_PENETRABLE ||
                received.penetration_reason != SO2_VISIBILITY_PEN_DIAG_NONE ||
                !std::isfinite(received.damage_mult) ||
                received.damage_mult <= 0.f || received.damage_mult > 1.f)
                return hitbox_reject(HitboxResult::blocked);
            if (!g_answer.published_ms || now < g_answer.published_ms ||
                now - g_answer.published_ms > k_wall_hitbox_fresh_ms ||
                now - g_latest.published_ms > k_wall_hitbox_fresh_ms ||
                now - g_answer.received_ms > k_wall_hitbox_fresh_ms)
                return hitbox_reject(HitboxResult::stale);
            const Vector3 latest_origin = point_at(g_latest.packet.origin);
            const Vector3 proof_origin = point_at(g_answer.response.muzzle_origin);
            if (distance_squared(current_origin, latest_origin) >
                    k_wall_muzzle_tolerance_squared ||
                distance_squared(current_origin, proof_origin) >
                    k_wall_muzzle_tolerance_squared ||
                distance_squared(latest_origin, proof_origin) >
                    k_wall_muzzle_tolerance_squared)
                return hitbox_reject(HitboxResult::muzzle);
        } else if (received.hitbox_status != SO2_VISIBILITY_HITBOX_CONFIRMED) {
            return hitbox_reject(HitboxResult::no_exact);
        }
        if (distance_squared(current_hint,
                point_at(sent.points[sent.hitbox_point_index])) >
                k_point_tolerance_squared)
            return hitbox_reject(HitboxResult::pose);
        const Vector3 center = point_at(received.hitbox_center);
        const Vector3 impact = point_at(received.hitbox_impact);
        if (!finite(center) || !finite(impact) ||
            distance_squared(center, current_hint) > .85f * .85f ||
            distance_squared(center, impact) > .85f * .85f ||
            distance_squared(center, point_at(g_latest.packet.origin)) >
                1000.f * 1000.f)
            return hitbox_reject(HitboxResult::bad_geometry);
        Vector3 output_center = center;
        Vector3 output_impact = impact;
        Vector3 output_origin = point_at(g_answer.response.muzzle_origin);
        float output_ratio = blocked ? received.damage_mult : 1.f;
        std::uint64_t output_epoch = blocked ? g_answer.response.epoch : 0;
        std::uint64_t output_sequence = blocked ? g_answer.response.sequence : 0;
        auto& lease = g_wall_proof_leases[owner];
        if (blocked) {
            const bool reuse = lease.epoch == g_connection_epoch &&
                lease.sequence && lease.guest_pid == guest_pid &&
                lease.local_owner == g_answer.request.local_owner &&
                lease.actor_key == actor_key && lease.owner == owner &&
                lease.instance == instance && lease.human_bone == human_bone &&
                same_wall_scope(g_answer.request, lease.scope) &&
                now >= lease.received_ms && now >= lease.request_ms &&
                now - lease.received_ms <= k_wall_proof_receipt_lease_ms &&
                now - lease.request_ms <= k_wall_proof_request_lease_ms &&
                distance_squared(center, lease.center) <=
                    k_wall_proof_geometry_tolerance_squared &&
                distance_squared(impact, lease.impact) <=
                    k_wall_proof_geometry_tolerance_squared &&
                distance_squared(output_origin, lease.origin) <=
                    k_wall_muzzle_tolerance_squared &&
                distance_squared(current_origin, lease.origin) <=
                    k_wall_muzzle_tolerance_squared &&
                distance_squared(point_at(g_latest.packet.origin), lease.origin) <=
                    k_wall_muzzle_tolerance_squared &&
                received.damage_mult == lease.damage_ratio;
            if (reuse) {
                // A stable packet keeps silent_bridge's already applied ACK.
                // Its identifier still names the original guest proof, which
                // is re-cast from the actual shot ray before any rewrite.
                output_center = lease.center;
                output_impact = lease.impact;
                output_origin = lease.origin;
                output_ratio = lease.damage_ratio;
                output_epoch = lease.epoch;
                output_sequence = lease.sequence;
            } else {
                lease = {wall_scope_from(g_answer.request), center, impact,
                         output_origin, actor_key, output_epoch,
                         output_sequence, g_answer.published_ms,
                         g_answer.received_ms, guest_pid, instance,
                         g_answer.request.local_owner, owner, human_bone,
                         output_ratio};
            }
        } else if (lease.actor_key == actor_key && lease.owner == owner &&
                   lease.instance == instance && lease.human_bone == human_bone) {
            lease = {};
        }
        hitbox_accepted();
        return HitboxGeometry{output_center, output_impact, output_origin,
                               blocked ? SceneVisibility::invisible :
                                         SceneVisibility::visible,
                               blocked, output_ratio,
                               output_epoch, output_sequence};
    }
    return hitbox_reject(HitboxResult::no_target);
}

} // namespace so2::visibility_bridge
