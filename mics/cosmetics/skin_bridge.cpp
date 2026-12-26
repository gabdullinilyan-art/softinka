#include <winsock2.h>
#include <ws2tcpip.h>
#include "mics/cosmetics/skin_bridge.hpp"
#include "core/common.hpp"

#include <atomic>
#include <mutex>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace so2::skin_bridge {
namespace {

struct Snapshot {
    std::uint32_t guest_pid = 0;
    std::uint64_t generation = 0;
    bool enabled = false;
    std::array<std::int32_t, SO2_SKIN_WEAPON_COUNT> skin_ids{};
};

std::mutex g_snapshot_mu;
Snapshot g_latest;
std::mutex g_lifecycle_mu;
std::thread g_thread;
std::atomic<bool> g_started{false};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_connected{false};
std::atomic<SOCKET> g_client{INVALID_SOCKET};
std::atomic<SOCKET> g_listener{INVALID_SOCKET};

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

void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        LOG("[skin-bridge] WSAStartup failed");
        g_started.store(false, std::memory_order_release);
        return;
    }
    SOCKET listener = INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(SO2_SKIN_PORT);
    // BlueStacks' 10.0.2.2 NAT reaches the host loopback interface. Keep the
    // config/PID stream private to this machine and reject unrelated peers.
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (unsigned attempt = 0; attempt < 50 && !g_stop.load(); ++attempt) {
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) break;
        int exclusive = 1;
        if (setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == 0 &&
            bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
            listen(listener, 1) == 0) break;
        closesocket(listener);
        listener = INVALID_SOCKET;
        Sleep(100);
    }
    if (listener == INVALID_SOCKET) {
        if (!g_stop.load()) LOG("[skin-bridge] port %d unavailable", SO2_SKIN_PORT);
        WSACleanup();
        g_started.store(false, std::memory_order_release);
        return;
    }
    g_listener.store(listener, std::memory_order_release);
    u_long nonblocking = 1;
    if (ioctlsocket(listener, FIONBIO, &nonblocking) != 0) {
        LOG("[skin-bridge] listener nonblocking setup failed: %d", WSAGetLastError());
        closesocket(listener);
        g_listener.store(INVALID_SOCKET, std::memory_order_release);
        WSACleanup();
        g_started.store(false, std::memory_order_release);
        return;
    }
    LOG("[skin-bridge] listening on port %d", SO2_SKIN_PORT);

    SOCKET client = INVALID_SOCKET;
    std::uint64_t sent_generation = UINT64_MAX;
    std::uint64_t last_send_ms = 0;
    std::uint32_t sequence = 0;
    auto disconnect = [&] {
        if (client != INVALID_SOCKET) {
            g_client.store(INVALID_SOCKET, std::memory_order_release);
            shutdown(client, SD_BOTH);
            closesocket(client);
            client = INVALID_SOCKET;
        }
        g_connected.store(false, std::memory_order_release);
        sent_generation = UINT64_MAX;
        last_send_ms = 0;
        sequence = 0;
    };

    while (!g_stop.load(std::memory_order_acquire)) {
        const SOCKET incoming = accept(listener, nullptr, nullptr);
        if (incoming != INVALID_SOCKET) {
            disconnect();
            client = incoming;
            u_long blocking = 0;
            const DWORD timeout_ms = 500;
            if (ioctlsocket(client, FIONBIO, &blocking) != 0 ||
                setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                           reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms)) != 0) {
                disconnect();
                continue;
            }
            g_client.store(client, std::memory_order_release);
            g_connected.store(true, std::memory_order_release);
            LOG("[skin-bridge] guest connected");
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            LOG("[skin-bridge] accept failed: %d", WSAGetLastError());
            break;
        }
        if (client != INVALID_SOCKET) {
            Snapshot snapshot;
            {
                std::lock_guard<std::mutex> lock(g_snapshot_mu);
                snapshot = g_latest;
            }
            const auto now = GetTickCount64();
            if (snapshot.guest_pid &&
                (snapshot.generation != sent_generation ||
                 !last_send_ms || now - last_send_ms >= 1000)) {
                so2_skin_config packet{};
                packet.magic = SO2_SKIN_MAGIC;
                packet.version = SO2_SKIN_VERSION;
                packet.size = static_cast<std::uint16_t>(sizeof(packet));
                packet.guest_pid = snapshot.guest_pid;
                packet.sequence = ++sequence;
                packet.enabled = snapshot.enabled ? 1 : 0;
                for (std::size_t i = 0; i < snapshot.skin_ids.size(); ++i)
                    packet.skin_ids[i] = snapshot.skin_ids[i];
                if (!send_exact(client, &packet, sizeof(packet))) {
                    LOG("[skin-bridge] send failed: %d", WSAGetLastError());
                    disconnect();
                } else {
                    sent_generation = snapshot.generation;
                    last_send_ms = now;
                }
            }
        }
        Sleep(20);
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
    g_connected.store(false, std::memory_order_release);
}

bool connected() {
    return g_connected.load(std::memory_order_acquire);
}

void publish(std::uint32_t guest_pid, bool enabled,
             const std::array<std::int32_t, SO2_SKIN_WEAPON_COUNT>& skin_ids) {
    std::lock_guard<std::mutex> lock(g_snapshot_mu);
    if (g_latest.guest_pid != guest_pid || g_latest.enabled != enabled ||
        g_latest.skin_ids != skin_ids) {
        g_latest.guest_pid = guest_pid;
        g_latest.enabled = enabled;
        g_latest.skin_ids = skin_ids;
        ++g_latest.generation;
    }
}

} // namespace so2::skin_bridge
