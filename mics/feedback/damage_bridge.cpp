#include <winsock2.h>
#include <ws2tcpip.h>

#include "mics/feedback/damage_bridge.hpp"
#include "guest/damage/damage_protocol.h"
#include "core/common.hpp"

#include <atomic>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace so2::damage_bridge {
namespace {

constexpr std::uint64_t kFreshMs = 120;
constexpr float kDistanceTolerance = 0.005f;
constexpr float kMaximumDistance = 8.f;
constexpr float kMaximumMultiplier = 10.f;
constexpr std::uint64_t kMinimumRequestSpacingMs = 8;
constexpr std::uint64_t kHeartbeatMs = 35;
/* The curve input is distance in hundreds of metres. A quarter-metre
 * displacement prompts a new evaluation before the existing half-metre
 * lookup tolerance is exceeded. */
constexpr float kMaterialDistanceChange = 0.0025f;

enum class LookupResult : std::size_t {
    invalid, no_answer, stale, scope, no_target, distance,
    guest_invalid, accepted, count
};
std::array<std::atomic<std::uint64_t>,
           static_cast<std::size_t>(LookupResult::count)> g_lookup_results{};
bool lookup_fail(LookupResult reason) {
    g_lookup_results[static_cast<std::size_t>(reason)].fetch_add(
        1, std::memory_order_relaxed);
    return false;
}

struct Publication {
    so2_damage_request packet{};
    std::uint64_t published_ms = 0;
    std::uint64_t identity_generation = 0;
    bool valid = false;
};

struct Answer {
    so2_damage_request request{};
    so2_damage_response response{};
    std::uint64_t received_ms = 0;
    bool valid = false;
};

std::mutex g_state_mu;
std::condition_variable g_publication_cv;
Publication g_latest;
Answer g_answer;
so2_damage_request g_last_sent_packet{};
std::uint64_t g_last_sent_ms = 0;
bool g_last_sent_valid = false;
std::uint64_t g_identity_generation = 0;
bool g_connected = false;
std::uint64_t g_connection_epoch = 0;

std::mutex g_lifecycle_mu;
std::thread g_thread;
std::atomic<bool> g_started{false};
std::atomic<bool> g_stop{false};
std::atomic<SOCKET> g_client{INVALID_SOCKET};
std::atomic<SOCKET> g_listener{INVALID_SOCKET};
std::atomic<std::uint64_t> g_epoch_serial{0};

bool pointer_ok(std::uint64_t value) {
    return value >= UINT64_C(0x100000000) &&
           value < UINT64_C(0x7FFFFFFFFFFF) && !(value & 7);
}

bool curve_pointer_ok(std::uint64_t value) {
    return value == 0 || pointer_ok(value);
}

bool distance_ok(float distance) {
    return std::isfinite(distance) && distance >= 0.f &&
           distance <= kMaximumDistance;
}

bool multipliers_ok(const so2_damage_result& result) {
    return std::isfinite(result.damage_multiplier) &&
        std::isfinite(result.armor_multiplier) &&
        result.damage_multiplier > 0.f &&
        result.damage_multiplier <= kMaximumMultiplier &&
        result.armor_multiplier >= 0.f &&
        result.armor_multiplier <= kMaximumMultiplier;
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

bool send_exact(SOCKET socket_fd, const void* bytes, std::size_t size) {
    auto* cursor = static_cast<const char*>(bytes);
    while (size && !g_stop.load(std::memory_order_acquire)) {
        const int sent = send(socket_fd, cursor, static_cast<int>(size), 0);
        if (sent <= 0) return false;
        cursor += sent;
        size -= static_cast<std::size_t>(sent);
    }
    return size == 0;
}

bool recv_exact(SOCKET socket_fd, void* bytes, std::size_t size) {
    auto* cursor = static_cast<char*>(bytes);
    while (size && !g_stop.load(std::memory_order_acquire)) {
        const int received = recv(socket_fd, cursor, static_cast<int>(size), 0);
        if (received <= 0) return false;
        cursor += received;
        size -= static_cast<std::size_t>(received);
    }
    return size == 0;
}

bool identity_matches(const so2_damage_request& a,
                      const so2_damage_request& b) {
    return a.guest_pid == b.guest_pid &&
        a.damage_object == b.damage_object &&
        a.damage_curve == b.damage_curve &&
        a.armor_curve == b.armor_curve;
}

bool materially_new(const so2_damage_request& current,
                    const so2_damage_request& sent) {
    if (!identity_matches(current, sent) ||
        current.target_count != sent.target_count) return true;
    for (std::size_t i = 0; i < current.target_count; ++i) {
        const auto& point = current.targets[i];
        bool found = false;
        for (std::size_t j = 0; j < sent.target_count; ++j) {
            const auto& prior = sent.targets[j];
            if (point.actor_key != prior.actor_key ||
                point.owner != prior.owner ||
                point.point_id != prior.point_id) continue;
            found = true;
            if (std::fabs(point.distance - prior.distance) >
                kMaterialDistanceChange) return true;
            break;
        }
        if (!found) return true;
    }
    return false;
}

bool valid_response(const so2_damage_request& request,
                    const so2_damage_response& response) {
    if (response.magic != SO2_DAMAGE_RESPONSE_MAGIC ||
        response.version != SO2_DAMAGE_VERSION ||
        response.size != sizeof(response) ||
        response.epoch != request.epoch ||
        response.sequence != request.sequence ||
        response.guest_pid != request.guest_pid ||
        response.reserved[0] != 0 || response.reserved[1] != 0 ||
        response.reserved[2] != 0 ||
        response.target_count != request.target_count) return false;
    for (std::size_t i = 0; i < request.target_count; ++i) {
        const auto& sent = request.targets[i];
        const auto& received = response.targets[i];
        if (received.actor_key != sent.actor_key ||
            received.owner != sent.owner ||
            received.point_id != sent.point_id ||
            received.reserved != 0 ||
            received.state > SO2_DAMAGE_VALID ||
            (received.state == SO2_DAMAGE_VALID && !multipliers_ok(received)))
            return false;
    }
    return true;
}

void clear_connection() {
    std::lock_guard<std::mutex> lock(g_state_mu);
    g_connected = false;
    g_connection_epoch = 0;
    g_answer = {};
    g_last_sent_valid = false;
    g_last_sent_ms = 0;
}

void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        LOG("[damage-bridge] WSAStartup failed");
        g_started.store(false, std::memory_order_release);
        return;
    }

    SOCKET listener = INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(SO2_DAMAGE_PORT);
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
        if (!g_stop.load())
            LOG("[damage-bridge] port %u unavailable", SO2_DAMAGE_PORT);
        WSACleanup();
        g_started.store(false, std::memory_order_release);
        return;
    }
    g_listener.store(listener, std::memory_order_release);
    u_long nonblocking = 1;
    if (ioctlsocket(listener, FIONBIO, &nonblocking) != 0) {
        LOG("[damage-bridge] listener nonblocking setup failed: %d", WSAGetLastError());
        g_listener.store(INVALID_SOCKET, std::memory_order_release);
        closesocket(listener);
        WSACleanup();
        g_started.store(false, std::memory_order_release);
        return;
    }
    LOG("[damage-bridge] listening on port %u", SO2_DAMAGE_PORT);

    SOCKET client = INVALID_SOCKET;
    std::uint64_t epoch = 0, sequence = 0, next_error_log = 0,
                  next_status_log = 0;
    std::uint64_t rtt_count = 0, rtt_sum = 0, rtt_max = 0,
                  rtt_over_75 = 0, rtt_over_120 = 0, unpublished = 0;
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
            LOG("[damage-bridge] guest connected epoch=%llu",
                static_cast<unsigned long long>(epoch));
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            LOG("[damage-bridge] accept failed: %d", WSAGetLastError());
            break;
        }
        if (client == INVALID_SOCKET) {
            Sleep(20);
            continue;
        }

        Publication published;
        std::uint64_t sent_ms = 0;
        {
            std::unique_lock<std::mutex> lock(g_state_mu);
            while (!g_stop.load(std::memory_order_acquire)) {
                const auto now = GetTickCount64();
                const bool fresh = g_latest.valid && g_latest.published_ms &&
                    now >= g_latest.published_ms &&
                    now - g_latest.published_ms <= kFreshMs;
                std::uint64_t wait_ms = 100;
                if (fresh) {
                    const auto elapsed = g_last_sent_valid && now >= g_last_sent_ms
                        ? now - g_last_sent_ms : kHeartbeatMs;
                    const bool changed = !g_last_sent_valid ||
                        materially_new(g_latest.packet, g_last_sent_packet);
                    if (!g_last_sent_valid ||
                        (elapsed >= kMinimumRequestSpacingMs &&
                         (changed || elapsed >= kHeartbeatMs))) {
                        published = g_latest;
                        sent_ms = now;
                        g_last_sent_packet = published.packet;
                        g_last_sent_ms = sent_ms;
                        g_last_sent_valid = true;
                        break;
                    }
                    const auto due = changed ? kMinimumRequestSpacingMs : kHeartbeatMs;
                    wait_ms = elapsed < due ? due - elapsed : 1;
                }
                g_publication_cv.wait_for(lock,
                    std::chrono::milliseconds(wait_ms));
            }
        }
        if (g_stop.load(std::memory_order_acquire)) break;

        auto request = published.packet;
        request.epoch = epoch;
        request.sequence = ++sequence;
        so2_damage_response response{};
        const bool exchanged = send_exact(client, &request, sizeof(request)) &&
            recv_exact(client, &response, sizeof(response));
        if (!exchanged || !valid_response(request, response)) {
            const auto now = GetTickCount64();
            if (now >= next_error_log) {
                next_error_log = now + 3000;
                LOG("[damage-bridge] request/response failed seq=%llu wsa=%d",
                    static_cast<unsigned long long>(sequence), WSAGetLastError());
            }
            disconnect();
            continue;
        }
        const auto received_ms = GetTickCount64();
        const auto rtt_ms = received_ms >= sent_ms ? received_ms - sent_ms : 0;
        ++rtt_count;
        rtt_sum += rtt_ms;
        if (rtt_ms > rtt_max) rtt_max = rtt_ms;
        rtt_over_75 += rtt_ms > 75;
        rtt_over_120 += rtt_ms > 120;
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(g_state_mu);
            if (g_latest.valid && g_connection_epoch == epoch &&
                g_latest.identity_generation == published.identity_generation &&
                identity_matches(g_latest.packet, request) &&
                received_ms >= published.published_ms &&
                received_ms - published.published_ms <= kFreshMs) {
                g_answer = {request, response, received_ms, true};
                accepted = true;
            }
        }
        unpublished += !accepted;
        if (received_ms >= next_status_log) {
            next_status_log = received_ms + 3000;
            std::array<std::uint64_t,
                static_cast<std::size_t>(LookupResult::count)> counts{};
            for (std::size_t i = 0; i < counts.size(); ++i)
                counts[i] = g_lookup_results[i].exchange(0,
                    std::memory_order_relaxed);
            LOG("[damage-diagnostics] rtt_n=%llu avg=%llums max=%llums over75=%llu over120=%llu unpublished=%llu lookup(invalid=%llu no_answer=%llu stale=%llu scope=%llu no_target=%llu distance=%llu guest_invalid=%llu accepted=%llu)",
                static_cast<unsigned long long>(rtt_count),
                static_cast<unsigned long long>(rtt_count ? rtt_sum / rtt_count : 0),
                static_cast<unsigned long long>(rtt_max),
                static_cast<unsigned long long>(rtt_over_75),
                static_cast<unsigned long long>(rtt_over_120),
                static_cast<unsigned long long>(unpublished),
                static_cast<unsigned long long>(counts[0]),
                static_cast<unsigned long long>(counts[1]),
                static_cast<unsigned long long>(counts[2]),
                static_cast<unsigned long long>(counts[3]),
                static_cast<unsigned long long>(counts[4]),
                static_cast<unsigned long long>(counts[5]),
                static_cast<unsigned long long>(counts[6]),
                static_cast<unsigned long long>(counts[7]));
            rtt_count = rtt_sum = rtt_max = 0;
            rtt_over_75 = rtt_over_120 = unpublished = 0;
        }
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
    g_publication_cv.notify_all();
    const SOCKET client = g_client.load(std::memory_order_acquire);
    if (client != INVALID_SOCKET) shutdown(client, SD_BOTH);
    if (g_thread.joinable()) g_thread.join();
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        g_latest = {};
        g_answer = {};
    }
    clear_connection();
}

bool connected() {
    std::lock_guard<std::mutex> lock(g_state_mu);
    return g_connected;
}

void publish(std::uint32_t guest_pid, std::uint64_t damage_object,
             std::uint64_t damage_curve, std::uint64_t armor_curve,
             const Sample* samples, std::size_t count) {
    Publication next{};
    bool valid = guest_pid != 0 && pointer_ok(damage_object) &&
        curve_pointer_ok(damage_curve) && curve_pointer_ok(armor_curve) &&
        samples && count > 0 && count <= SO2_DAMAGE_MAX_TARGETS;
    if (valid) {
        auto& packet = next.packet;
        packet.magic = SO2_DAMAGE_REQUEST_MAGIC;
        packet.version = SO2_DAMAGE_VERSION;
        packet.size = static_cast<std::uint16_t>(sizeof(packet));
        packet.guest_pid = guest_pid;
        packet.damage_object = damage_object;
        packet.damage_curve = damage_curve;
        packet.armor_curve = armor_curve;
        packet.target_count = static_cast<std::uint8_t>(count);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& source = samples[i];
            if (!source.actor_key || !source.owner || source.owner >= 64 ||
                source.point_id > 20 ||
                !distance_ok(source.distance)) {
                valid = false;
                break;
            }
            for (std::size_t prior = 0; prior < i; ++prior) {
                if (samples[prior].actor_key == source.actor_key &&
                    samples[prior].owner == source.owner &&
                    samples[prior].point_id == source.point_id) {
                    valid = false;
                    break;
                }
            }
            if (!valid) break;
            packet.targets[i].actor_key = source.actor_key;
            packet.targets[i].owner = source.owner;
            packet.targets[i].point_id = source.point_id;
            packet.targets[i].distance = source.distance;
        }
    }
    next.valid = valid;
    next.published_ms = GetTickCount64();
    bool wake_server = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        wake_server = valid != g_latest.valid ||
            (valid && (!g_last_sent_valid ||
                materially_new(next.packet, g_last_sent_packet) ||
                (next.published_ms >= g_last_sent_ms &&
                 next.published_ms - g_last_sent_ms >= kHeartbeatMs)));
        if (!valid || !g_latest.valid ||
            !identity_matches(g_latest.packet, next.packet)) {
            g_answer = {};
            ++g_identity_generation;
        }
        next.identity_generation = g_identity_generation;
        g_latest = next;
    }
    if (wake_server) g_publication_cv.notify_one();
}

bool lookup(std::uint32_t guest_pid, std::uint64_t damage_object,
            std::uint64_t damage_curve, std::uint64_t armor_curve,
            std::uint64_t actor_key, std::uint8_t owner,
            std::uint8_t point_id, float distance,
            Multipliers& output) {
    output = {};
    if (!guest_pid || !pointer_ok(damage_object) ||
        !curve_pointer_ok(damage_curve) || !curve_pointer_ok(armor_curve) ||
        !actor_key || !owner || owner >= 64 || point_id > 20 ||
        !distance_ok(distance))
        return lookup_fail(LookupResult::invalid);
    std::lock_guard<std::mutex> lock(g_state_mu);
    const auto now = GetTickCount64();
    if (!g_connected || !g_connection_epoch || !g_latest.valid ||
        !g_answer.valid) return lookup_fail(LookupResult::no_answer);
    if (now < g_latest.published_ms ||
        now - g_latest.published_ms > kFreshMs ||
        now < g_answer.received_ms ||
        now - g_answer.received_ms > kFreshMs)
        return lookup_fail(LookupResult::stale);
    if (
        g_answer.request.epoch != g_connection_epoch ||
        g_answer.response.epoch != g_connection_epoch ||
        g_answer.request.sequence != g_answer.response.sequence ||
        g_latest.packet.guest_pid != guest_pid ||
        g_latest.packet.damage_object != damage_object ||
        g_latest.packet.damage_curve != damage_curve ||
        g_latest.packet.armor_curve != armor_curve ||
        !identity_matches(g_latest.packet, g_answer.request))
        return lookup_fail(LookupResult::scope);

    const float tolerance = kDistanceTolerance;
    // Publication order is a screen-distance ranking and changes while the
    // camera or bones move. Match the stable actor/owner/body-part key instead
    // of a rank slot, while retaining exact weapon identity and ratio limits.
    const so2_damage_target* current = nullptr;
    for (std::size_t i = 0; i < g_latest.packet.target_count; ++i) {
        const auto& sample = g_latest.packet.targets[i];
        if (sample.actor_key != actor_key || sample.owner != owner ||
            sample.point_id != point_id) continue;
        if (std::fabs(sample.distance - distance) > tolerance)
            return lookup_fail(LookupResult::distance);
        current = &sample;
        break;
    }
    if (!current) return lookup_fail(LookupResult::no_target);
    for (std::size_t i = 0; i < g_answer.request.target_count; ++i) {
        const auto& prior = g_answer.request.targets[i];
        if (prior.actor_key != actor_key || prior.owner != owner ||
            prior.point_id != point_id) continue;
        if (std::fabs(prior.distance - distance) > tolerance ||
            std::fabs(prior.distance - current->distance) > tolerance)
            return lookup_fail(LookupResult::distance);
        const auto& result = g_answer.response.targets[i];
        if (result.actor_key != actor_key || result.owner != owner ||
            result.point_id != point_id || result.state != SO2_DAMAGE_VALID ||
            !multipliers_ok(result))
            return lookup_fail(LookupResult::guest_invalid);
        output.damage = result.damage_multiplier;
        output.armor = result.armor_multiplier;
        g_lookup_results[static_cast<std::size_t>(LookupResult::accepted)].fetch_add(
            1, std::memory_order_relaxed);
        return true;
    }
    return lookup_fail(LookupResult::no_target);
}

} // namespace so2::damage_bridge
