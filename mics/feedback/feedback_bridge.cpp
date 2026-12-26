#include <winsock2.h>
#include <ws2tcpip.h>

#include "mics/feedback/feedback_bridge.hpp"
#include "mics/feedback/hit_hooks.hpp"
#include "features/aim/silent_bridge.hpp"
#include "guest/feedback/feedback_protocol.h"
#include "core/common.hpp"

#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace so2::feedback_bridge {

static std::atomic<bool> g_started{false};
static std::atomic<bool> g_stop{false};
static std::atomic<bool> g_connected{false};
static std::atomic<SOCKET> g_listener{INVALID_SOCKET};
static std::atomic<SOCKET> g_client{INVALID_SOCKET};
static std::thread g_thread;
static std::mutex g_lifecycle_mu;
static std::atomic<std::uint64_t> g_shots{0};
static std::atomic<std::uint64_t> g_hits{0};
static std::atomic<std::uint64_t> g_damages{0};
static std::atomic<std::uint64_t> g_last_event_ms{0};

static bool log_sample(std::uint64_t count) {
    return count <= 4 || (count & (count - 1)) == 0;
}

static bool recv_exact(SOCKET client, void* dst, size_t size) {
    auto* bytes = static_cast<char*>(dst);
    while (size && !g_stop.load(std::memory_order_acquire)) {
        const int received = recv(client, bytes, static_cast<int>(size), 0);
        if (received <= 0) {
            if (received == SOCKET_ERROR) {
                const int error = WSAGetLastError();
                if (error == WSAETIMEDOUT || error == WSAEWOULDBLOCK) continue;
            }
            return false;
        }
        bytes += received;
        size -= static_cast<size_t>(received);
    }
    return size == 0;
}

static bool finite_position(const float p[3]) {
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(p[i]) || std::fabs(p[i]) > 100000.f) return false;
    return true;
}

static bool valid_packet(const so2_feedback_packet& p) {
    if (p.magic != SO2_FEEDBACK_MAGIC ||
        p.version != SO2_FEEDBACK_VERSION ||
        p.size != sizeof(p) ||
        (p.flags & ~(SO2_FEEDBACK_KILL | SO2_FEEDBACK_HAS_POINT)) ||
        p.kind < SO2_FEEDBACK_SHOT || p.kind > SO2_FEEDBACK_DAMAGE ||
        p.producer_owner > 255 || p.victim_owner > 255 ||
        p.bone < -1 || p.bone > 255) return false;
    if (p.kind == SO2_FEEDBACK_DAMAGE && (p.damage < 0 || p.damage > 10000))
        return false;
    if (p.kind == SO2_FEEDBACK_DAMAGE && !(p.flags & SO2_FEEDBACK_HAS_POINT))
        return true;
    if (!finite_position(p.shot) || !finite_position(p.point)) return false;
    const double dx = static_cast<double>(p.point[0]) - p.shot[0];
    const double dy = static_cast<double>(p.point[1]) - p.shot[1];
    const double dz = static_cast<double>(p.point[2]) - p.shot[2];
    return dx * dx + dy * dy + dz * dz <= 2000.0 * 2000.0;
}

static void dispatch(const so2_feedback_packet& p) {
    const auto now = GetTickCount64();
    if (p.kind == SO2_FEEDBACK_SHOT) {
        silent_bridge::diagnose_shot(p.shot, p.point, p.sequence, p.guest_ms);
        hits::TracerEvent ev{};
        ev.ms = now;
        ev.start = {p.shot[0], p.shot[1], p.shot[2]};
        ev.finish = {p.point[0], p.point[1], p.point[2]};
        ev.producer_owner = static_cast<std::uint8_t>(p.producer_owner);
        ev.weapon_id = p.weapon_id;
        hits::submit(ev);
        const auto count = g_shots.fetch_add(1, std::memory_order_relaxed) + 1;
        if (log_sample(count))
            LOG("[feedback] SHOT count=%llu owner=%u seq=%u start=(%.2f,%.2f,%.2f) end=(%.2f,%.2f,%.2f)",
                static_cast<unsigned long long>(count), p.producer_owner, p.sequence,
                p.shot[0], p.shot[1], p.shot[2], p.point[0], p.point[1], p.point[2]);
    } else if (p.kind == SO2_FEEDBACK_HIT) {
        hits::HitEvent ev{};
        ev.ms = now;
        ev.victim_owner = static_cast<std::uint8_t>(p.victim_owner);
        ev.victim_inst = p.victim_inst;
        ev.producer_owner = static_cast<std::uint8_t>(p.producer_owner);
        ev.shot = {p.shot[0], p.shot[1], p.shot[2]};
        ev.point = {p.point[0], p.point[1], p.point[2]};
        ev.bone = p.bone;
        ev.weapon_id = p.weapon_id;
        hits::submit(ev);
        const auto count = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
        LOG("[feedback] HIT count=%llu owner=%u victim=%u seq=%u host_ms=%llu guest_ms=%llu",
            static_cast<unsigned long long>(count), p.producer_owner,
            p.victim_owner, p.sequence,
            static_cast<unsigned long long>(now),
            static_cast<unsigned long long>(p.guest_ms));
    } else {
        hits::DamageEvent ev{};
        ev.ms = now;
        ev.victim_slot = static_cast<std::uint8_t>(p.victim_owner);
        ev.producer_owner = static_cast<int>(p.producer_owner);
        ev.damage = p.damage;
        ev.bone = p.bone;
        ev.weapon_id = p.weapon_id;
        ev.killing = (p.flags & SO2_FEEDBACK_KILL) != 0;
        ev.has_points = (p.flags & SO2_FEEDBACK_HAS_POINT) != 0;
        if (ev.has_points) {
            ev.shot = {p.shot[0], p.shot[1], p.shot[2]};
            ev.point = {p.point[0], p.point[1], p.point[2]};
        }
        hits::submit(ev);
        const auto count = g_damages.fetch_add(1, std::memory_order_relaxed) + 1;
        LOG("[feedback] DAMAGE count=%llu owner=%u victim=%u amount=%d point=%d seq=%u host_ms=%llu guest_ms=%llu",
            static_cast<unsigned long long>(count), p.producer_owner,
            p.victim_owner, p.damage, ev.has_points, p.sequence,
            static_cast<unsigned long long>(now),
            static_cast<unsigned long long>(p.guest_ms));
    }
    g_last_event_ms.store(now, std::memory_order_relaxed);
}

static void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        LOG("[feedback] WSAStartup failed");
        g_started.store(false);
        return;
    }
    SOCKET listener = INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(SO2_FEEDBACK_PORT);
    address.sin_addr.s_addr = INADDR_ANY;
    // A retiring DLL may still be releasing the port. Retry within this
    // worker instead of leaving a joinable, failed thread for a later start.
    for (unsigned attempt = 0; attempt < 50 && !g_stop.load(); ++attempt) {
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) break;
        int yes = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&yes), sizeof(yes));
        if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
            listen(listener, 1) == 0) break;
        closesocket(listener);
        listener = INVALID_SOCKET;
        Sleep(100);
    }
    if (listener == INVALID_SOCKET) {
        if (!g_stop.load()) LOG("[feedback] port %d unavailable: %d",
                                SO2_FEEDBACK_PORT, WSAGetLastError());
        WSACleanup();
        g_started.store(false);
        return;
    }
    if (g_stop.load()) {
        closesocket(listener);
        WSACleanup();
        g_started.store(false);
        return;
    }
    g_listener.store(listener, std::memory_order_release);
    u_long nonblocking = 1;
    ioctlsocket(listener, FIONBIO, &nonblocking);
    LOG("[feedback] listening on port %d", SO2_FEEDBACK_PORT);
    while (!g_stop.load(std::memory_order_acquire)) {
        SOCKET client = accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (g_stop.load()) break;
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
                Sleep(20);
                continue;
            }
            break;
        }
        if (g_stop.load()) { closesocket(client); break; }
        g_client.store(client, std::memory_order_release);
        DWORD recv_timeout_ms = 200;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&recv_timeout_ms), sizeof(recv_timeout_ms));
        g_connected.store(true, std::memory_order_release);
        LOG("[feedback] guest connected");
        while (!g_stop.load(std::memory_order_acquire)) {
            so2_feedback_packet p{};
            if (!recv_exact(client, &p, sizeof(p))) break;
            if (!valid_packet(p)) {
                LOG("[feedback] invalid packet: kind=%u version=%u size=%u",
                    static_cast<unsigned>(p.kind), static_cast<unsigned>(p.version),
                    static_cast<unsigned>(p.size));
                break;
            }
            dispatch(p);
        }
        g_connected.store(false, std::memory_order_release);
        if (g_client.exchange(INVALID_SOCKET) != INVALID_SOCKET) closesocket(client);
        LOG("[feedback] guest disconnected");
    }
    if (g_listener.exchange(INVALID_SOCKET) != INVALID_SOCKET) closesocket(listener);
    WSACleanup();
    g_started.store(false);
}

void start() {
    std::lock_guard<std::mutex> lock(g_lifecycle_mu);
    if (g_started.exchange(true)) return;
    if (g_thread.joinable()) g_thread.join();
    g_stop.store(false);
    g_thread = std::thread(server);
}

void stop() {
    std::lock_guard<std::mutex> lock(g_lifecycle_mu);
    g_stop.store(true, std::memory_order_release);
    const SOCKET client = g_client.exchange(INVALID_SOCKET);
    if (client != INVALID_SOCKET) {
        shutdown(client, SD_BOTH);
        closesocket(client);
    }
    const SOCKET listener = g_listener.exchange(INVALID_SOCKET);
    if (listener != INVALID_SOCKET) closesocket(listener);
    if (g_thread.joinable()) g_thread.join();
    g_connected.store(false, std::memory_order_release);
}

Status status() {
    return {g_connected.load(std::memory_order_acquire),
            g_shots.load(std::memory_order_relaxed),
            g_hits.load(std::memory_order_relaxed),
            g_damages.load(std::memory_order_relaxed),
            g_last_event_ms.load(std::memory_order_relaxed)};
}

} // namespace so2::feedback_bridge
