#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define SO2_FOG_RUNTIME 1
#include "guest/assets/bundle_protocol.h"
#include "visuals/world/fog_bundles.hpp"
#include "visuals/ui/plutonium_ui.hpp"
#include "imgui.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace so2::fog_bundles {
namespace {
std::atomic<bool> running{false};
std::thread worker;
std::mutex mutex;
SOCKET active_client = INVALID_SOCKET;
bool enabled = false;
float intensity = 0.35f;
float distance = 24.0f;
unsigned controls_epoch = 0;
std::string message = "Waiting for the fog helper";
bool connected = false, loaded = false;
char module_anchor;

void set_state(const std::string& value, bool active = false) {
    std::lock_guard<std::mutex> guard(mutex);
    message = value;
    if (active) connected = true;
}

std::wstring bundle_path() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_anchor), &module)) return {};
    wchar_t path[32768]{};
    const DWORD count = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    if (!count || count >= std::size(path)) return {};
    std::wstring result(path, count);
    const auto slash = result.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    result.resize(slash + 1);
    result += L"fog.bundle";
    return result;
}

bool read_bundle(std::vector<unsigned char>& bytes) {
    const std::wstring path = bundle_path();
    if (path.empty()) return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER length{};
    bool ok = GetFileSizeEx(file, &length) && length.QuadPart >= 32 &&
              length.QuadPart <= 16 * 1024 * 1024;
    if (ok) {
        bytes.resize(static_cast<size_t>(length.QuadPart));
        DWORD count = 0;
        ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) &&
             count == bytes.size() && !std::memcmp(bytes.data(), "UnityFS\0", 8);
    }
    CloseHandle(file);
    if (!ok) { bytes.clear(); return false; }
    size_t pos = 12;
    for (int field = 0; field < 2; ++field) {
        const size_t begin = pos;
        while (pos < bytes.size() && pos < 256 && bytes[pos]) ++pos;
        if (pos >= bytes.size() || pos >= 256) return false;
        if (field == 1 && std::string(reinterpret_cast<const char*>(bytes.data()) + begin,
                                      pos - begin) != "6000.3.13f1") return false;
        ++pos;
    }
    if (pos + 8 > bytes.size()) return false;
    uint64_t declared = 0;
    for (int i = 0; i < 8; ++i) declared = (declared << 8) | bytes[pos + i];
    return declared == bytes.size();
}

bool transfer(SOCKET socket, void* data, size_t length, bool sending) {
    char* cursor = static_cast<char*>(data);
    while (length && running.load()) {
        const int chunk = static_cast<int>(std::min(length, size_t(65536)));
        const int count = sending ? send(socket, cursor, chunk, 0) : recv(socket, cursor, chunk, 0);
        if (count <= 0) return false;
        cursor += count;
        length -= count;
    }
    return length == 0;
}

void serve(SOCKET client) {
    DWORD timeout = 15000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
    so2_bundle_reply reply{};
    uint32_t sequence = 0;
    bool uploaded = false, failed = false;
    unsigned seen_epoch = 0;
    float sent_intensity = -1.0f, sent_distance = -1.0f;
    {
        std::lock_guard<std::mutex> guard(mutex);
        connected = true;
        message = "Fog helper connected; waiting for Unity";
    }
    while (running.load()) {
        bool wanted;
        float level, far_distance;
        unsigned epoch;
        {
            std::lock_guard<std::mutex> guard(mutex);
            wanted = enabled;
            level = intensity;
            far_distance = distance;
            epoch = controls_epoch;
        }
        if (epoch != seen_epoch) {
            failed = false;
            seen_epoch = epoch;
        }
        so2_bundle_request request{};
        request.magic = SO2_BUNDLE_MAGIC;
        std::vector<unsigned char> payload;
        if (!wanted && reply.loaded && reply.state != SO2_BUNDLE_LOADING) {
            request.operation = SO2_BUNDLE_CLEAR;
            request.sequence = ++sequence;
        } else if (wanted && !uploaded && !failed && reply.state == SO2_BUNDLE_IDLE) {
            if (!read_bundle(payload)) {
                failed = true;
                set_state("fog.bundle is missing or has an invalid UnityFS header");
            } else {
                request.operation = SO2_BUNDLE_LOAD;
                request.sequence = ++sequence;
                request.size = static_cast<uint32_t>(payload.size());
                request.follow_camera = 1;
                std::snprintf(request.asset, sizeof(request.asset),
                              "assets/so2fog/fog.prefab");
                uploaded = true;
                set_state("Uploading fog.bundle to Unity");
            }
        } else if (wanted && reply.state == SO2_BUNDLE_ACTIVE && reply.loaded &&
                   (std::fabs(level - sent_intensity) >= 0.001f ||
                    std::fabs(far_distance - sent_distance) >= 0.05f)) {
            request.operation = SO2_BUNDLE_FOG_SETTINGS;
            request.sequence = ++sequence;
            std::snprintf(request.asset, sizeof(request.asset),
                          "intensity=%.3f;distance=%.1f", level, far_distance);
        }
        if (!transfer(client, &request, sizeof(request), true) ||
            (!payload.empty() && !transfer(client, payload.data(), payload.size(), true)) ||
            !transfer(client, &reply, sizeof(reply), false) ||
            reply.magic != SO2_BUNDLE_MAGIC || reply.state > SO2_BUNDLE_ERROR ||
            reply.loaded > 1 || !std::memchr(reply.message, 0, sizeof(reply.message))) break;
        if (request.operation == SO2_BUNDLE_FOG_SETTINGS && reply.state != SO2_BUNDLE_ERROR) {
            sent_intensity = level;
            sent_distance = far_distance;
        }
        if (reply.state == SO2_BUNDLE_ERROR) failed = true;
        if (reply.state == SO2_BUNDLE_IDLE && !reply.loaded) {
            uploaded = false;
            // A scene change can destroy the prefab while retaining the
            // socket. The next upload needs the user's fog settings again.
            sent_intensity = sent_distance = -1.0f;
        }
        if (request.operation == SO2_BUNDLE_LOAD && reply.state != SO2_BUNDLE_ERROR)
            sent_intensity = sent_distance = -1.0f;
        if (request.operation == SO2_BUNDLE_CLEAR && reply.state != SO2_BUNDLE_ERROR)
            sent_intensity = sent_distance = -1.0f;
        {
            std::lock_guard<std::mutex> guard(mutex);
            loaded = reply.loaded != 0;
            if (!failed || reply.state == SO2_BUNDLE_ERROR)
                message = reply.message;
        }
        for (int i = 0; i < 4 && running.load(); ++i) Sleep(50);
    }
    std::lock_guard<std::mutex> guard(mutex);
    connected = false;
    loaded = false;
    message = "Fog helper disconnected";
}

void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) {
        set_state("Winsock initialization failed for fog");
        return;
    }
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(4448);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL exclusive = TRUE;
    if (listener == INVALID_SOCKET ||
        setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<char*>(&exclusive), sizeof(exclusive)) ||
        bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
        listen(listener, 1)) {
        set_state("Cannot open fog bridge on port 4448");
        if (listener != INVALID_SOCKET) closesocket(listener);
        WSACleanup();
        return;
    }
    while (running.load()) {
        fd_set sockets;
        FD_ZERO(&sockets);
        FD_SET(listener, &sockets);
        timeval wait{0, 250000};
        const int count = select(0, &sockets, nullptr, nullptr, &wait);
        if (count < 0) break;
        if (!count) continue;
        SOCKET client = accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        {
            std::lock_guard<std::mutex> guard(mutex);
            active_client = client;
        }
        serve(client);
        {
            std::lock_guard<std::mutex> guard(mutex);
            if (active_client == client) {
                active_client = INVALID_SOCKET;
                closesocket(client);
            }
        }
    }
    closesocket(listener);
    WSACleanup();
}
} // namespace

void start() {
    if (!running.exchange(true)) worker = std::thread(server);
}

void stop() {
    running.store(false);
    {
        std::lock_guard<std::mutex> guard(mutex);
        if (active_client != INVALID_SOCKET) {
            SOCKET client = active_client;
            active_client = INVALID_SOCKET;
            shutdown(client, SD_BOTH);
            closesocket(client);
        }
    }
    if (worker.joinable()) worker.join();
}

void draw_menu() {
    bool current_enabled;
    float current_intensity, current_distance;
    std::string current_message;
    bool current_connected, current_loaded;
    {
        std::lock_guard<std::mutex> guard(mutex);
        current_enabled = enabled;
        current_intensity = intensity;
        current_distance = distance;
        current_message = message;
        current_connected = connected;
        current_loaded = loaded;
    }
    ImGui::Separator();
    ImGui::TextUnformatted("Unity fog / drifting wisps");
    bool changed = plutonium::toggle("Enable fog##unity_fog", &current_enabled);
    changed |= plutonium::slider_float("Intensity##unity_fog", &current_intensity, 0.0f, 1.0f, "%.2f");
    changed |= plutonium::slider_float("Distance##unity_fog", &current_distance, 5.0f, 60.0f, "%.0f m");
    if (changed) {
        std::lock_guard<std::mutex> guard(mutex);
        enabled = current_enabled;
        intensity = std::clamp(current_intensity, 0.0f, 1.0f);
        distance = std::clamp(current_distance, 5.0f, 60.0f);
        ++controls_epoch;
    }
    ImGui::TextWrapped("%s", current_message.c_str());
    if (!current_connected) ImGui::TextDisabled("Fog helper waits for live injection");
    else if (current_loaded) ImGui::TextDisabled("Fog prefab loaded independently of rain");
}
} // namespace so2::fog_bundles
