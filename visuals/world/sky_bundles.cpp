#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define SO2_SKY_RUNTIME 1
#include "guest/assets/bundle_protocol.h"
#include "visuals/world/sky_bundles.hpp"
#include "visuals/ui/plutonium_ui.hpp"
#include "features/features.hpp"
#include "imgui.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace so2::sky_bundles {
namespace {
std::atomic<bool> running{false};
std::thread worker;
std::mutex mutex;
SOCKET active_client = INVALID_SOCKET;
bool enabled = false, connected = false, loaded = false;
int selection = 0;
unsigned controls_epoch = 0;
std::string message = "Waiting for the sky helper";
char module_anchor;

void set_state(const std::string& value) {
    std::lock_guard<std::mutex> guard(mutex);
    message = value;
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
    result += L"sky.bundle";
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
              length.QuadPart <= 32 * 1024 * 1024;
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
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<char*>(&timeout), sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<char*>(&timeout), sizeof(timeout));
    so2_bundle_reply reply{};
    uint32_t sequence = 0;
    int uploaded_index = -1;
    bool failed = false;
    unsigned seen_epoch = 0;
    {
        std::lock_guard<std::mutex> guard(mutex);
        connected = true;
        message = "Sky helper connected; waiting for Unity";
    }
    while (running.load()) {
        bool wanted;
        int chosen;
        unsigned epoch;
        {
            std::lock_guard<std::mutex> guard(mutex);
            wanted = enabled;
            chosen = selection;
            epoch = controls_epoch;
        }
        if (epoch != seen_epoch) { failed = false; seen_epoch = epoch; }
        so2_bundle_request request{};
        request.magic = SO2_BUNDLE_MAGIC;
        std::vector<unsigned char> payload;
        if (reply.loaded && reply.state != SO2_BUNDLE_LOADING &&
            (!wanted || uploaded_index != chosen)) {
            request.operation = SO2_BUNDLE_CLEAR;
            request.sequence = ++sequence;
        } else if (wanted && uploaded_index < 0 && !failed &&
                   reply.state == SO2_BUNDLE_IDLE) {
            if (!read_bundle(payload)) {
                failed = true;
                set_state("sky.bundle is missing or has an invalid UnityFS header");
            } else {
                request.operation = SO2_BUNDLE_LOAD;
                request.sequence = ++sequence;
                request.size = static_cast<uint32_t>(payload.size());
                std::snprintf(request.asset, sizeof(request.asset),
                              "assets/visualskies/pinksky_%d.mat", chosen + 1);
                uploaded_index = chosen;
                set_state("Uploading Unity sky material");
            }
        }
        if (!transfer(client, &request, sizeof(request), true) ||
            (!payload.empty() && !transfer(client, payload.data(), payload.size(), true)) ||
            !transfer(client, &reply, sizeof(reply), false) ||
            reply.magic != SO2_BUNDLE_MAGIC || reply.state > SO2_BUNDLE_ERROR ||
            reply.loaded > 1 || !std::memchr(reply.message, 0, sizeof(reply.message))) break;
        if (reply.state == SO2_BUNDLE_ERROR) {
            failed = true;
            if (!reply.loaded) uploaded_index = -1;
        }
        if (reply.state == SO2_BUNDLE_IDLE && !reply.loaded) uploaded_index = -1;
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
    message = "Sky helper disconnected; original sky is restored on Unity tick";
}

void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) {
        set_state("Winsock initialization failed for sky");
        return;
    }
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(4449);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL exclusive = TRUE;
    if (listener == INVALID_SOCKET ||
        setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<char*>(&exclusive), sizeof(exclusive)) ||
        bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
        listen(listener, 1)) {
        set_state("Cannot open sky bridge on port 4449");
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
    g_cfg.sky_color_enabled = false;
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
    g_cfg.sky_color_enabled = false;
    bool current_enabled, current_connected, current_loaded;
    int current_selection;
    std::string current_message;
    {
        std::lock_guard<std::mutex> guard(mutex);
        current_enabled = enabled;
        current_selection = selection;
        current_connected = connected;
        current_loaded = loaded;
        current_message = message;
    }
    ImGui::Separator();
    ImGui::TextUnformatted("Unity sky material / PinkSky");
    bool changed = plutonium::toggle("Enable Unity sky##unity_sky", &current_enabled);
    const char* variants[] = {"PinkSky 1", "PinkSky 2", "PinkSky 3", "PinkSky 4", "PinkSky 5"};
    changed |= plutonium::combo("Material##unity_sky", &current_selection, variants, 5);
    if (changed) {
        std::lock_guard<std::mutex> guard(mutex);
        enabled = current_enabled;
        selection = std::clamp(current_selection, 0, 4);
        ++controls_epoch;
    }
    ImGui::TextWrapped("%s", current_message.c_str());
    if (!current_connected) ImGui::TextDisabled("Sky helper waits for live injection");
    else if (current_loaded) ImGui::TextDisabled("Original sky is restored when this option is disabled");
}
} // namespace so2::sky_bundles
