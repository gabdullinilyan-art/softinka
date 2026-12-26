#include <winsock2.h>
#include <ws2tcpip.h>
#include "features/anti_aim/anti_aim.hpp"
#include "game/nerest_engine.hpp"
#include "visuals/render/renderer.hpp"
#include "core/common.hpp"
#include "guest/anti_aim/anti_aim_protocol.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <limits>

#pragma comment(lib, "ws2_32.lib")

namespace so2 {
namespace {
struct Request { bool enabled = false, permitted = false; nerest::anti_aim::Settings settings{}; ULONGLONG ms = 0; };
std::mutex request_mutex, lifecycle_mutex;
Request request;
HANDLE worker = nullptr;
std::atomic<bool> stopping{false};
std::atomic<nerest::anti_aim::State> status{nerest::anti_aim::State::off};
std::atomic<float> pitch{0};
std::atomic<bool> guest_connected{false};
std::atomic<std::uint32_t> guest_shadow_count{0};
std::atomic<ULONGLONG> guest_last_shadow_at{0};
std::atomic<float> guest_shadow_pitch{0};
std::atomic<float> guest_shadow_yaw{0};
std::atomic<std::uint32_t> guest_gate_reason{SO2_AA_GATE_NONE};
std::atomic<std::uint32_t> guest_gate_count{0};
std::atomic<std::uint32_t> guest_gate_tick{0};
std::atomic<ULONGLONG> guest_last_gate_at{0};

SOCKET open_listener() {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(SO2_ANTI_AIM_PORT);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(listener, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) == SOCKET_ERROR ||
        listen(listener, 1) == SOCKET_ERROR) {
        closesocket(listener);
        return INVALID_SOCKET;
    }
    u_long nonblocking = 1;
    if (ioctlsocket(listener, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        closesocket(listener);
        return INVALID_SOCKET;
    }
    return listener;
}

bool write_packet(SOCKET client, const so2_anti_aim_settings& packet) {
    const char* cursor = reinterpret_cast<const char*>(&packet);
    int left = static_cast<int>(sizeof(packet));
    while (left) {
        const int amount = send(client, cursor, left, 0);
        if (amount <= 0) return false;
        cursor += amount;
        left -= amount;
    }
    return true;
}

bool read_feedback(SOCKET client, ULONGLONG now) {
    u_long available = 0;
    if (ioctlsocket(client, FIONREAD, &available) == SOCKET_ERROR) return false;
    for (unsigned n = 0; available >= sizeof(so2_anti_aim_feedback) && n < 8; ++n) {
        so2_anti_aim_feedback feedback{};
        char* cursor = reinterpret_cast<char*>(&feedback);
        int left = static_cast<int>(sizeof(feedback));
        while (left) {
            const int amount = recv(client, cursor, left, 0);
            if (amount <= 0) return false;
            cursor += amount;
            left -= amount;
        }
        if (feedback.magic != SO2_ANTI_AIM_FEEDBACK_MAGIC ||
            feedback.last_gate_reason > SO2_AA_GATE_INVALID_ARGUMENT ||
            !std::isfinite(feedback.last_pitch) || !std::isfinite(feedback.last_yaw))
            return false;
        guest_shadow_count.store(feedback.shadow_count);
        guest_shadow_pitch.store(feedback.last_pitch);
        guest_shadow_yaw.store(feedback.last_yaw);
        guest_last_shadow_at.store(feedback.shadow_age_ms <= now ?
            now - feedback.shadow_age_ms : 0);
        guest_gate_reason.store(feedback.last_gate_reason);
        guest_gate_count.store(feedback.gate_count);
        guest_gate_tick.store(feedback.last_command_tick);
        guest_last_gate_at.store(feedback.gate_age_ms <= now ?
            now - feedback.gate_age_ms : 0);
        if (ioctlsocket(client, FIONREAD, &available) == SOCKET_ERROR) return false;
    }
    return true;
}

so2_anti_aim_settings packet_from(const Request& request, bool enabled,
                                  std::uint32_t sequence) {
    const auto& s = request.settings;
    const auto finite = [](float value, float fallback) {
        return std::isfinite(value) ? value : fallback;
    };
    so2_anti_aim_settings packet{};
    packet.magic = SO2_ANTI_AIM_MAGIC;
    packet.sequence = sequence;
    packet.enabled = enabled ? 1 : 0;
    packet.pitch_mode = static_cast<std::uint8_t>(std::clamp(s.mode, 0, 2));
    packet.yaw_mode = static_cast<std::uint8_t>(std::clamp(s.yaw_mode, 0, 3));
    packet.interval_ms = std::clamp(s.interval_ms, 50u, 1000u);
    packet.pitch_a = std::clamp(finite(s.pitch_a, -80.f), -89.f, 89.f);
    packet.pitch_b = std::clamp(finite(s.pitch_b, 80.f), -89.f, 89.f);
    packet.yaw_a = std::clamp(finite(s.yaw_a, -120.f), -180.f, 180.f);
    packet.yaw_b = std::clamp(finite(s.yaw_b, 120.f), -180.f, 180.f);
    packet.spin_dps = std::clamp(finite(s.spin_dps, 360.f), -1440.f, 1440.f);
    return packet;
}

DWORD WINAPI run(LPVOID) {
    ULONGLONG action_until = 0;
    WSADATA wsa{};
    const bool network = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    SOCKET listener = network ? open_listener() : INVALID_SOCKET;
    SOCKET client = INVALID_SOCKET;
    ULONGLONG last_send = 0;
    ULONGLONG last_listen_retry = 0;
    ULONGLONG next_diagnostic = 0;
    std::uint32_t sequence = 0;
    while (!stopping.load() && !nerest::g_stop) {
        const auto now = GetTickCount64();
        if (network && listener == INVALID_SOCKET &&
            (!last_listen_retry || now - last_listen_retry >= 1000)) {
            listener = open_listener();
            last_listen_retry = now;
        }
        if (listener != INVALID_SOCKET && client == INVALID_SOCKET) {
            client = accept(listener, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                u_long nonblocking = 0;
                const DWORD timeout_ms = 40;
                if (ioctlsocket(client, FIONBIO, &nonblocking) == SOCKET_ERROR ||
                    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                               reinterpret_cast<const char*>(&timeout_ms),
                               sizeof(timeout_ms)) == SOCKET_ERROR ||
                    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                               reinterpret_cast<const char*>(&timeout_ms),
                               sizeof(timeout_ms)) == SOCKET_ERROR) {
                    closesocket(client);
                    client = INVALID_SOCKET;
                } else {
                    guest_connected.store(true);
                    guest_shadow_count.store(0);
                    guest_last_shadow_at.store(0);
                    guest_shadow_pitch.store(0);
                    guest_shadow_yaw.store(0);
                    guest_gate_reason.store(SO2_AA_GATE_NONE);
                    guest_gate_count.store(0);
                    guest_gate_tick.store(0);
                    guest_last_gate_at.store(0);
                    last_send = 0;
                }
            }
        }
        Request current;
        { std::lock_guard<std::mutex> lock(request_mutex); current = request; }
        // The render publisher also gates aim-assist binds. Preserve ordinary
        // aiming/shooting; no mouse events are generated by this feature.
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) || (GetAsyncKeyState(VK_RBUTTON) & 0x8000))
            action_until = now + 200;
        const bool allowed = current.enabled && current.permitted && now >= current.ms &&
            now - current.ms <= 200 && now >= action_until;
        const auto result = nerest::g_engine.anti_aim_tick(allowed, current.settings);
        if (client != INVALID_SOCKET && (!last_send || now - last_send >= 50)) {
            const auto packet = packet_from(current,
                allowed && result.state == nerest::anti_aim::State::observing,
                ++sequence);
            if (!write_packet(client, packet)) {
                closesocket(client);
                client = INVALID_SOCKET;
                guest_connected.store(false);
            }
            last_send = now;
        }
        if (client != INVALID_SOCKET && !read_feedback(client, now)) {
            closesocket(client);
            client = INVALID_SOCKET;
            guest_connected.store(false);
            guest_last_shadow_at.store(0);
            guest_last_gate_at.store(0);
        }
        auto state = result.state;
        if (current.enabled && !allowed && state == nerest::anti_aim::State::off)
            state = nerest::anti_aim::State::suspended;
        else if (state == nerest::anti_aim::State::observing &&
                 guest_connected.load()) {
            const auto last = guest_last_shadow_at.load();
            state = last && now >= last && now - last <= 300 ?
                nerest::anti_aim::State::active : nerest::anti_aim::State::configured;
        }
        status.store(state);
        pitch.store(result.pitch);
        if (current.enabled && now >= next_diagnostic) {
            next_diagnostic = now + 3000;
            const auto shadow_at = guest_last_shadow_at.load();
            const auto gate_at = guest_last_gate_at.load();
            LOG("[anti-aim-diagnostics] state=%d connected=%d shadow_count=%u shadow_age_ms=%llu gate=%u gate_count=%u gate_tick=%u gate_age_ms=%llu",
                static_cast<int>(state), static_cast<int>(guest_connected.load()),
                guest_shadow_count.load(),
                static_cast<unsigned long long>(shadow_at && now >= shadow_at ? now - shadow_at : UINT64_MAX),
                guest_gate_reason.load(), guest_gate_count.load(), guest_gate_tick.load(),
                static_cast<unsigned long long>(gate_at && now >= gate_at ? now - gate_at : UINT64_MAX));
        }
        Sleep(4);
    }
    if (client != INVALID_SOCKET) closesocket(client);
    if (listener != INVALID_SOCKET) closesocket(listener);
    if (network) WSACleanup();
    guest_connected.store(false);
    guest_last_shadow_at.store(0);
    guest_last_gate_at.store(0);
    // Generation handover also calls restore_gameplay under the engine lock.
    nerest::g_engine.anti_aim_tick(false, {});
    status.store(nerest::anti_aim::State::off);
    return 0;
}
}
void publish_anti_aim(bool enabled, bool permitted, const nerest::anti_aim::Settings& settings) {
    if (nerest::g_stop || stopping.load()) return;
    { std::lock_guard<std::mutex> lock(request_mutex); request = {enabled, permitted, settings, GetTickCount64()}; }
    nerest::g_engine.set_anti_aim(enabled);
    if (enabled) {
        std::lock_guard<std::mutex> lock(lifecycle_mutex);
        if (!stopping.load() && !worker) {
            worker = CreateThread(nullptr, 0, run, nullptr, 0, nullptr);
            if (!worker) status.store(nerest::anti_aim::State::write_error);
        }
    }
}
void stop_anti_aim() {
    stopping.store(true);
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (worker) { WaitForSingleObject(worker, INFINITE); CloseHandle(worker); worker = nullptr; }
}
nerest::anti_aim::State anti_aim_status() { return status.load(); }
float anti_aim_pitch() { return pitch.load(); }
bool anti_aim_guest_connected() { return guest_connected.load(); }
std::uint32_t anti_aim_guest_shadow_count() { return guest_shadow_count.load(); }
unsigned anti_aim_guest_shadow_age_ms() {
    const auto last = guest_last_shadow_at.load();
    if (!last) return std::numeric_limits<unsigned>::max();
    const auto now = GetTickCount64();
    return now >= last ? static_cast<unsigned>(std::min<ULONGLONG>(
        now - last, std::numeric_limits<unsigned>::max())) :
        std::numeric_limits<unsigned>::max();
}
float anti_aim_guest_shadow_pitch() { return guest_shadow_pitch.load(); }
float anti_aim_guest_shadow_yaw() { return guest_shadow_yaw.load(); }
std::uint32_t anti_aim_guest_gate_reason() { return guest_gate_reason.load(); }
std::uint32_t anti_aim_guest_gate_count() { return guest_gate_count.load(); }
std::uint32_t anti_aim_guest_gate_tick() { return guest_gate_tick.load(); }
unsigned anti_aim_guest_gate_age_ms() {
    const auto last = guest_last_gate_at.load();
    if (!last) return std::numeric_limits<unsigned>::max();
    const auto now = GetTickCount64();
    return now >= last ? static_cast<unsigned>(std::min<ULONGLONG>(
        now - last, std::numeric_limits<unsigned>::max())) :
        std::numeric_limits<unsigned>::max();
}
} // namespace so2
