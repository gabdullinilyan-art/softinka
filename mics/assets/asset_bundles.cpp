#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commdlg.h>
#include "mics/assets/asset_bundles.hpp"
#include "mics/assets/rain_reload_policy.hpp"
#include "visuals/world/fog_bundles.hpp"
#include "visuals/world/world_lighting.hpp"
#include "visuals/grenades/grenade_prediction.hpp"
#include "visuals/world/sky_bundles.hpp"
#include "mics/cosmetics/local_model.hpp"
#include "mics/cosmetics/knife_bundle.hpp"
#include "visuals/ui/plutonium_ui.hpp"
#include "guest/assets/bundle_protocol.h"
#include "imgui.h"
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <cstring>
#include <algorithm>
#include <cstdio>
#include <iterator>

namespace so2::asset_bundles {
static std::atomic<bool> running{false}, choosing{false};
static std::thread server_thread;
static std::thread control_thread;
static HANDLE control_stop_event = nullptr;
static std::mutex mutex;
static std::wstring selected_file, job_file;
static std::string selected_label;
static so2_bundle_request job{};
static so2_bundle_reply reply{};
static bool pending = false, connected = false, guest_ready = false;
static std::string message = "Guest helper is not connected";
static uint32_t sequence = 0;
static bool transferring = false;
static SOCKET active_client = INVALID_SOCKET;
static uint32_t local_error_sequence = 0;
static std::string local_error_message;
static RainReloadPolicy rain_reload;
static char module_anchor;

static std::wstring bundled_rain_path() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_anchor), &module)) return {};
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    const auto slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    path.resize(slash + 1);
    path += L"rain.bundle";
    return path;
}

static bool available_locked() {
    return connected && guest_ready && reply.state != SO2_BUNDLE_LOADING && !pending && !transferring;
}
static uint32_t queue_locked(uint32_t operation, const std::wstring& path, const char* asset, bool follow,
                             bool scene_reload = false) {
    if (!scene_reload) rain_reload.explicit_intent(operation, path, asset, follow);
    if (!connected || !guest_ready) return control::not_ready;
    if (!available_locked()) return control::operation_pending;
    job = {}; job.magic = SO2_BUNDLE_MAGIC; job.operation = operation;
    job.sequence = ++sequence;
    if (!job.sequence) job.sequence = ++sequence;
    job.follow_camera = follow ? 1 : 0;
    if (asset) std::memcpy(job.asset, asset, std::strlen(asset) + 1);
    job_file = path;
    if (scene_reload) rain_reload.reloading(job.sequence);
    else if (operation == SO2_BUNDLE_LOAD)
        rain_reload.expect_explicit_load(job.sequence, path, asset, follow);
    pending = true;
    local_error_sequence = 0; local_error_message.clear();
    message = operation == SO2_BUNDLE_LOAD ? "Uploading bundle..." : "Waiting for Unity to unload the prefab";
    return control::ok;
}
static control::response snapshot_locked(uint32_t result = control::ok) {
    control::response response{};
    response.magic = control::magic; response.version = control::version; response.result = result;
    response.connected = connected ? 1 : 0; response.ready = connected && guest_ready ? 1 : 0;
    response.state = reply.state; response.loaded = reply.loaded; response.sequence = reply.sequence;
    if (pending || transferring) { response.state = SO2_BUNDLE_LOADING; response.sequence = job.sequence; }
    if (local_error_sequence) { response.state = SO2_BUNDLE_ERROR; response.sequence = local_error_sequence; }
    const std::string& text = local_error_sequence ? local_error_message : message;
    std::snprintf(response.message, sizeof(response.message), "%s", text.c_str());
    return response;
}
static control::response control_request(const control::request& request) {
    const auto* path_end = std::find(std::begin(request.path), std::end(request.path), uint16_t(0));
    const auto* asset_end = (const char*)std::memchr(request.asset, 0, sizeof(request.asset));
    uint32_t result = control::ok;
    if (request.magic != control::magic || request.version != control::version || request.operation > control::unload ||
        request.follow_camera > 1 || path_end == std::end(request.path) || !asset_end) result = control::invalid_request;
    if (!result && request.operation == control::load &&
        (path_end == request.path || asset_end == request.asset ||
         !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, request.asset, (int)(asset_end - request.asset), nullptr, 0)))
        result = control::invalid_request;
    std::lock_guard<std::mutex> guard(mutex);
    if (!result && request.operation != control::status) {
        static_assert(sizeof(wchar_t) == sizeof(uint16_t), "Windows UTF-16 path");
        const auto* wide = reinterpret_cast<const wchar_t*>(request.path);
        result = queue_locked(request.operation == control::load ? SO2_BUNDLE_LOAD : SO2_BUNDLE_CLEAR,
            request.operation == control::load ? std::wstring(wide, (size_t)(path_end - request.path)) : std::wstring(),
            request.operation == control::load ? request.asset : nullptr, request.follow_camera != 0);
    }
    control::response response = snapshot_locked(result);
    if (result) {
        const char* error = result == control::invalid_request ? "Invalid local control request" :
            result == control::not_ready ? "Guest importer is not ready" : "An AssetBundle operation is pending";
        std::snprintf(response.message, sizeof(response.message), "%s", error);
    }
    return response;
}
static bool finish_pipe_io(HANDLE pipe, OVERLAPPED& io, DWORD timeout) {
    HANDLE events[] = {control_stop_event, io.hEvent};
    const DWORD result = WaitForMultipleObjects(2, events, FALSE, timeout);
    if (result == WAIT_OBJECT_0 + 1) return true;
    CancelIoEx(pipe, &io);
    DWORD ignored = 0;
    GetOverlappedResult(pipe, &io, &ignored, TRUE);
    return false;
}
static bool pipe_transfer(HANDLE pipe, void* buffer, DWORD size, bool sending) {
    char* cursor = static_cast<char*>(buffer);
    while (size && WaitForSingleObject(control_stop_event, 0) != WAIT_OBJECT_0) {
        OVERLAPPED io{}; io.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!io.hEvent) return false;
        DWORD count = 0;
        bool success = sending ? WriteFile(pipe, cursor, size, &count, &io) != FALSE : ReadFile(pipe, cursor, size, &count, &io) != FALSE;
        if (!success && GetLastError() == ERROR_IO_PENDING)
            success = finish_pipe_io(pipe, io, 5000) && GetOverlappedResult(pipe, &io, &count, FALSE);
        CloseHandle(io.hEvent);
        if (!success || !count) return false;
        cursor += count; size -= count;
    }
    return size == 0;
}
static void control_server() {
    const std::wstring name = L"\\\\.\\pipe\\SO2AssetBundles-" + std::to_wstring(GetCurrentProcessId());
    while (WaitForSingleObject(control_stop_event, 0) != WAIT_OBJECT_0) {
        // A null SECURITY_ATTRIBUTES uses the process owner's default DACL.
        HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
            sizeof(control::response), sizeof(control::request), 5000, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) return;
        OVERLAPPED io{}; io.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!io.hEvent) { CloseHandle(pipe); return; }
        bool accepted = ConnectNamedPipe(pipe, &io) != FALSE;
        if (!accepted) {
            const DWORD error = GetLastError();
            accepted = error == ERROR_PIPE_CONNECTED ||
                (error == ERROR_IO_PENDING && finish_pipe_io(pipe, io, INFINITE));
        }
        CloseHandle(io.hEvent);
        if (accepted) {
            control::request request{};
            if (pipe_transfer(pipe, &request, sizeof(request), false)) {
                control::response response = control_request(request);
                if (pipe_transfer(pipe, &response, sizeof(response), true)) {
                    // Wait for the controller to close after reading. Disconnecting
                    // immediately can discard a reply still buffered in the pipe.
                    char ignored;
                    pipe_transfer(pipe, &ignored, 1, false);
                }
            }
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(pipe);
    }
}

static std::string utf8(const std::wstring& value) {
    int count = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), (int)value.size(), nullptr, 0, nullptr, nullptr);
    std::string result(count, '\0');
    if (count) WideCharToMultiByte(CP_UTF8, 0, value.c_str(), (int)value.size(), result.data(), count, nullptr, nullptr);
    return result;
}
static void set_message(const std::string& value) {
    std::lock_guard<std::mutex> guard(mutex); message = value;
}
static void choose_file() {
    if (choosing.exchange(true)) return;
    std::thread([] {
        wchar_t path[32768] = {};
        OPENFILENAMEW open{};
        open.lStructSize = sizeof(open);
        open.lpstrFilter = L"Unity AssetBundle\0*.bundle;*.assetbundle;*.unity3d\0All files\0*.*\0";
        open.lpstrFile = path;
        open.nMaxFile = (DWORD)std::size(path);
        open.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
        if (GetOpenFileNameW(&open)) {
            std::lock_guard<std::mutex> guard(mutex);
            selected_file = path;
            selected_label = utf8(selected_file);
        } else if (CommDlgExtendedError()) set_message("Cannot open file selection dialog");
        choosing.store(false);
    }).detach();
}
static bool transfer(SOCKET fd, void* data, size_t count, bool send_data) {
    auto* p = static_cast<char*>(data);
    while (count && running.load()) {
        int n = send_data ? send(fd, p, (int)std::min(count, size_t(65536)), 0)
                          : recv(fd, p, (int)std::min(count, size_t(65536)), 0);
        if (n <= 0) return false;
        p += n; count -= n;
    }
    return count == 0;
}
/* Check header before emitting a request; the open handle prevents replacement
 * of the source midway through a transfer. All lengths in UnityFS are big-endian. */
static HANDLE open_bundle(const std::wstring& path, uint32_t& size, std::string& error) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { error = "Cannot open selected bundle"; return file; }
    LARGE_INTEGER length{};
    unsigned char header[512]{}; DWORD read = 0;
    bool valid = GetFileSizeEx(file, &length) && length.QuadPart >= 32 && length.QuadPart <= SO2_BUNDLE_MAX_BYTES &&
        ReadFile(file, header, sizeof(header), &read, nullptr) && read >= 32 && !memcmp(header, "UnityFS\0", 8);
    size_t pos = 12;
    if (valid) {
        for (int s = 0; s < 2; ++s) {
            size_t begin = pos;
            while (pos < read && header[pos]) ++pos;
            if (pos == read) { valid = false; break; }
            if (s == 1 && std::string((char*)header + begin, pos - begin) != "6000.3.13f1") {
                error = "Bundle must be built with Unity 6000.3.13f1"; valid = false;
            }
            ++pos;
        }
        if (pos + 8 > read) valid = false;
        if (valid) {
            uint64_t declared = 0;
            for (size_t i = 0; i < 8; ++i) declared = (declared << 8) | header[pos + i];
            valid = declared == (uint64_t)length.QuadPart;
        }
    }
    if (!valid) {
        if (error.empty()) error = "Invalid/truncated UnityFS bundle (limit: 256 MiB)";
        CloseHandle(file); return INVALID_HANDLE_VALUE;
    }
    LARGE_INTEGER start{};
    if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN)) { CloseHandle(file); error = "Cannot seek bundle"; return INVALID_HANDLE_VALUE; }
    size = (uint32_t)length.QuadPart;
    return file;
}
static void serve(SOCKET client) {
    DWORD timeout = 15000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (char*)&timeout, sizeof(timeout));
    {
        std::lock_guard<std::mutex> guard(mutex);
        rain_reload.clear();
        connected = true;
    }
    while (running.load()) {
        so2_bundle_request request{};
        request.magic = SO2_BUNDLE_MAGIC;
        std::wstring path;
        {
            std::lock_guard<std::mutex> guard(mutex);
            if (pending) { request = job; path = job_file; pending = false; transferring = true; }
        }
        HANDLE file = INVALID_HANDLE_VALUE;
        if (request.operation == SO2_BUNDLE_LOAD) {
            std::string error;
            file = open_bundle(path, request.size, error);
            if (file == INVALID_HANDLE_VALUE) {
                std::lock_guard<std::mutex> guard(mutex); message = error; transferring = false;
                local_error_sequence = request.sequence; local_error_message = error;
                rain_reload.clear();
                /* Keep validation error visible until another explicit action. */
                request.operation = SO2_BUNDLE_POLL; request.size = 0;
            }
        }
        bool ok = transfer(client, &request, sizeof(request), true);
        if (file != INVALID_HANDLE_VALUE) {
            char buffer[65536];
            uint32_t left = request.size;
            while (ok && left) {
                DWORD n = 0, wanted = std::min(left, (uint32_t)sizeof(buffer));
                ok = ReadFile(file, buffer, wanted, &n, nullptr) && n == wanted && transfer(client, buffer, n, true);
                left -= n;
            }
            CloseHandle(file);
        }
        so2_bundle_reply received{};
        ok = ok && transfer(client, &received, sizeof(received), false) && received.magic == SO2_BUNDLE_MAGIC &&
             received.state <= SO2_BUNDLE_ERROR && received.loaded <= 1 && memchr(received.message, 0, sizeof(received.message));
        if (!ok) break;
        {
            std::lock_guard<std::mutex> guard(mutex);
            bool changed = reply.state != received.state || reply.sequence != received.sequence || strcmp(reply.message, received.message);
            reply = received;
            if (reply.state == SO2_BUNDLE_WAITING) guest_ready = false;
            else if (reply.state == SO2_BUNDLE_IDLE || reply.state == SO2_BUNDLE_LOADING || reply.state == SO2_BUNDLE_ACTIVE) guest_ready = true;
            if (changed || transferring) message = reply.message;
            transferring = false;
            const auto now = GetTickCount64();
            rain_reload.observe(reply, now);
            if (available_locked() && rain_reload.reload_due(now)) {
                const auto desired = rain_reload.desired();
                queue_locked(SO2_BUNDLE_LOAD, desired.path, desired.asset.c_str(),
                             desired.follow, true);
            }
        }
        for (int i = 0; i < 10 && running.load(); ++i) Sleep(25);
    }
    std::lock_guard<std::mutex> guard(mutex);
    connected = false; guest_ready = false; transferring = false; pending = false;
    rain_reload.clear();
    local_error_sequence = 0; local_error_message.clear();
    reply = {};
    message = "Guest disconnected; commands are not replayed. Check the helper and reconnect.";
}
static void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) { set_message("Winsock initialization failed"); return; }
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(SO2_BUNDLE_PORT);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL exclusive = TRUE;
    if (listener == INVALID_SOCKET || setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char*)&exclusive, sizeof(exclusive)) ||
        bind(listener, (sockaddr*)&address, sizeof(address)) || listen(listener, 1)) {
        set_message("Cannot open local AssetBundle bridge on port 4444");
        if (listener != INVALID_SOCKET) closesocket(listener);
        WSACleanup(); return;
    }
    while (running.load()) {
        fd_set sockets; FD_ZERO(&sockets); FD_SET(listener, &sockets);
        timeval wait{0, 250000};
        int count = select(0, &sockets, nullptr, nullptr, &wait);
        if (count < 0) break;
        if (!count) continue;
        SOCKET client = accept(listener, nullptr, nullptr);
        if (client != INVALID_SOCKET) {
            { std::lock_guard<std::mutex> guard(mutex); active_client = client; }
            serve(client);
            {
                std::lock_guard<std::mutex> guard(mutex);
                if (active_client == client) { active_client = INVALID_SOCKET; closesocket(client); }
            }
        }
    }
    closesocket(listener); WSACleanup();
}
void start() {
    fog_bundles::start();
    sky_bundles::start();
    world_lighting::start();
    grenade_prediction::start();
    if (!running.exchange(true)) {
        control_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (control_stop_event) control_thread = std::thread(control_server);
        server_thread = std::thread(server);
    }
}
void stop() {
    fog_bundles::stop();
    sky_bundles::stop();
    world_lighting::stop();
    grenade_prediction::stop();
    running.store(false);
    if (control_stop_event) SetEvent(control_stop_event);
    {
        std::lock_guard<std::mutex> guard(mutex);
        rain_reload.clear();
        if (active_client != INVALID_SOCKET) {
            const SOCKET client = active_client; active_client = INVALID_SOCKET;
            shutdown(client, SD_BOTH); closesocket(client);
        }
    }
    if (server_thread.joinable()) server_thread.join();
    if (control_thread.joinable()) control_thread.join();
    if (control_stop_event) { CloseHandle(control_stop_event); control_stop_event = nullptr; }
}
void draw_menu() {
    static char asset[SO2_BUNDLE_NAME_BYTES] = "assets/so2rain/rain.prefab";
    static bool follow = true;
    ImGui::TextUnformatted("Unity AssetBundle / Android");
    std::string label, info; bool available, loaded;
    {
        std::lock_guard<std::mutex> guard(mutex);
        label = selected_label; info = message;
        available = available_locked();
        loaded = reply.loaded != 0;
    }
    const std::wstring rain_path = bundled_rain_path();
    const DWORD rain_attributes = rain_path.empty() ? INVALID_FILE_ATTRIBUTES :
        GetFileAttributesW(rain_path.c_str());
    const bool rain_present = rain_attributes != INVALID_FILE_ATTRIBUTES &&
        !(rain_attributes & FILE_ATTRIBUTE_DIRECTORY);
    ImGui::BeginDisabled(!available || !rain_present);
    if (plutonium::button("Загрузить Unity-дождь")) {
        std::lock_guard<std::mutex> guard(mutex);
        queue_locked(SO2_BUNDLE_LOAD, rain_path, "assets/so2rain/rain.prefab", true);
    }
    ImGui::EndDisabled();
    if (!rain_present) ImGui::TextDisabled("rain.bundle не найден рядом с DLL");
    ImGui::Separator();
    if (plutonium::button(choosing.load() ? "Selecting..." : "Select bundle...")) choose_file();
    if (!label.empty()) ImGui::TextWrapped("%s", label.c_str());
    ImGui::TextUnformatted("Prefab path inside bundle");
    ImGui::InputText("##bundle_prefab_path", asset, sizeof(asset));
    plutonium::toggle("Follow camera position", &follow);
    ImGui::BeginDisabled(!available || label.empty() || !asset[0]);
    if (plutonium::button("Import prefab")) {
        std::lock_guard<std::mutex> guard(mutex);
        queue_locked(SO2_BUNDLE_LOAD, selected_file, asset, follow);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!available || !loaded);
    if (plutonium::button("Unload")) {
        std::lock_guard<std::mutex> guard(mutex);
        queue_locked(SO2_BUNDLE_CLEAR, {}, nullptr, false);
    }
    ImGui::EndDisabled();
    ImGui::TextWrapped("%s", info.c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Unity 6000.3.13f1; one self-contained prefab bundle.");
    ImGui::PopStyleColor();
    ImGui::TextWrapped("Unload before importing another prefab from the same bundle.");
    ImGui::TextWrapped("The updated guest helper registers its Unity main-thread callback automatically.");
    ImGui::Separator();
    ImGui::TextUnformatted("Local character model (Miami Unity prefab)");
    const auto model_status = local_model::status();
    ImGui::TextWrapped("%s", model_status.c_str());
    ImGui::TextUnformatted("CS2 Butterfly viewmodel");
    const auto knife_status = knife_bundle::status();
    ImGui::TextWrapped("%s", knife_status.c_str());
    fog_bundles::draw_menu();
    sky_bundles::draw_menu();
}
}
