#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "mics/cosmetics/local_model.hpp"
#include "game/nerest_engine.hpp"
#include "core/common.hpp"
#define SO2_BUNDLE_PORT 4445
#include "guest/assets/bundle_protocol.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace so2::local_model {
namespace {
std::atomic<bool> running{false};
std::thread worker;
std::mutex state_mutex;
SOCKET active_socket = INVALID_SOCKET;
std::string state_text = "Waiting for the guest model helper";
char module_anchor;

void state(const char* message) {
    std::lock_guard<std::mutex> guard(state_mutex);
    if (state_text == message) return;
    state_text = message;
    std::string line = "[so2 local model] " + state_text + "\n";
    OutputDebugStringA(line.c_str());
    LOG("[local-model] %s", state_text.c_str());
}

std::wstring model_path() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_anchor), &module)) return {};
    wchar_t name[32768]{};
    DWORD n = GetModuleFileNameW(module, name, static_cast<DWORD>(std::size(name)));
    if (!n || n >= std::size(name)) return {};
    std::wstring path(name, n);
    auto slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    path.resize(slash + 1);
    path += L"model.bundle";
    return path;
}

struct FileStamp {
    uint64_t size = 0;
    uint64_t modified = 0;
    bool exists = false;
};

FileStamp file_stamp(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return {};
    return {(uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow,
            (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) |
                data.ftLastWriteTime.dwLowDateTime, true};
}

bool same_file(FileStamp a, FileStamp b) {
    return a.exists == b.exists && a.size == b.size && a.modified == b.modified;
}

bool permanent_import_error(const char* message) {
    return strstr(message, "AssetBundle load failed") ||
           strstr(message, "prefab not found") ||
           strstr(message, "Invalid bundle path") ||
           strstr(message, "Prefab name must be valid UTF-8") ||
           strstr(message, "Unity profile mismatch") ||
           strstr(message, "requires Unity 6000.3.13f1");
}

bool read_bundle(const std::wstring& path, std::vector<unsigned char>& bytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER length{};
    bool valid = GetFileSizeEx(file, &length) && length.QuadPart >= 32 &&
                 length.QuadPart <= 64 * 1024 * 1024;
    if (valid) {
        bytes.resize(static_cast<size_t>(length.QuadPart));
        DWORD read = 0;
        valid = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) &&
                read == bytes.size() && !memcmp(bytes.data(), "UnityFS\0", 8);
    }
    CloseHandle(file);
    if (!valid) { bytes.clear(); return false; }
    size_t pos = 12;
    for (int field = 0; field < 2; ++field) {
        size_t begin = pos;
        while (pos < bytes.size() && pos < 256 && bytes[pos]) ++pos;
        if (pos >= bytes.size() || pos >= 256) return false;
        if (field == 1 && std::string(reinterpret_cast<char*>(bytes.data()) + begin,
                                      pos - begin) != "6000.3.13f1") return false;
        ++pos;
    }
    if (pos + 8 > bytes.size()) return false;
    uint64_t declared = 0;
    for (int i = 0; i < 8; ++i) declared = declared << 8 | bytes[pos + i];
    return declared == bytes.size();
}

bool transfer(SOCKET socket, void* data, size_t length, bool sending) {
    char* cursor = static_cast<char*>(data);
    while (length && running.load()) {
        int n = sending ? send(socket, cursor, static_cast<int>(std::min(length, size_t(65536))), 0)
                        : recv(socket, cursor, static_cast<int>(std::min(length, size_t(65536))), 0);
        if (n <= 0) return false;
        cursor += n;
        length -= n;
    }
    return length == 0;
}

struct Actor {
    uint32_t pid = 0, owner = 0, instance = 0;
    uint64_t address = 0, model = 0, bindings = 0, body_view = 0;
};

// ThirdPersonView already verifies that both of the local actor's camera/body
// systems refer to the same jgi and CharacterBindings. Keep that verified pair
// for a short interval instead of searching a different GameObject hierarchy in
// the guest (dwc.nzpj is not the CharacterBindings owner).
struct ModelBinding {
    uint32_t pid = 0, instance = 0;
    uint64_t actor = 0, model = 0, bindings = 0, body_view = 0, next_probe_ms = 0;
};

ModelBinding verified_binding(const Actor& actor) {
    static ModelBinding cached{};
    if (!actor.address || !actor.pid ||
        cached.pid != actor.pid || cached.instance != actor.instance ||
        cached.actor != actor.address) {
        cached = {};
        cached.pid = actor.pid;
        cached.instance = actor.instance;
        cached.actor = actor.address;
    }
    auto& engine = nerest::g_engine;
    if (!engine.ready() || engine.game_pid() != actor.pid) return {};
    const uint64_t now = GetTickCount64();
    if (now >= cached.next_probe_ms) {
        cached.next_probe_ms = now + 350;
        const nerest::PatchContext context{
            engine.dbg_ucr3(), engine.libunity_base(),
            reinterpret_cast<uint64_t>(vmm::g_vmm.pVM)};
        const auto read = [&engine](const nerest::PatchContext& source,
                                    uint64_t address, void* output, size_t length) {
            return source.cr3 == engine.dbg_ucr3() &&
                source.identity == reinterpret_cast<uint64_t>(vmm::g_vmm.pVM) &&
                length <= UINT32_MAX &&
                engine.dbg_read(address, output, static_cast<uint32_t>(length));
        };
        std::array<nerest::ThirdPersonViewTarget, 2> views{};
        if (nerest::resolve_third_person_view(context, actor.address, views, read)) {
            cached.model = views[0].model;
            cached.bindings = views[0].bindings;
            cached.body_view = views[0].object;
        } else {
            cached.model = cached.bindings = cached.body_view = 0;
        }
    }
    return cached;
}

Actor local_actor() {
    Actor actor{};
    uint64_t published_ms = 0;
    bool in_match = false;
    const auto players = nerest::cached_players(&published_ms, &in_match);
    if (!published_ms || !in_match) return actor;
    for (const auto& p : players) {
        if (!p.local || !p.alive || !p.health_valid || !p.hp ||
            !p.owner || !p.guest_pid || !p.inst || !p.ake_ptr) continue;
        if (actor.address) return {}; // Ambiguous local identity: attach to nobody.
        actor.pid = p.guest_pid;
        actor.owner = p.owner;
        actor.instance = p.inst;
        actor.address = p.ake_ptr;
    }
    if (actor.address) {
        const ModelBinding binding = verified_binding(actor);
        actor.model = binding.model;
        actor.bindings = binding.bindings;
        actor.body_view = binding.body_view;
    }
    return actor;
}

void serve(SOCKET client) {
    DWORD timeout = 15000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
    so2_bundle_reply reply{};
    bool uploaded = false;
    bool retry_on_error = false;
    bool blocked = false;
    bool blocked_permanent = false;
    FileStamp blocked_file{};
    unsigned failures = 0;
    ULONGLONG retry_at = 0;
    std::string last_failure;
    uint32_t sequence = 0;
    const std::wstring path = model_path();
    while (running.load()) {
        // Keep publishing identity on POLL even in first-person: the feedback
        // helper uses the same verified local owner to attribute damage. The
        // guest hides its instance when the camera is close to the actor.
        const bool third_person_view =
            nerest::g_engine.third_person_state() == nerest::PatchState::active &&
            nerest::g_engine.camera_setback() >= 0.75f;
        const Actor actor = local_actor();
        if (blocked && !same_file(blocked_file, file_stamp(path))) {
            blocked = false;
            blocked_permanent = false;
            failures = 0;
            retry_on_error = true;
            retry_at = 0;
        }
        so2_bundle_request request{};
        request.magic = SO2_BUNDLE_MAGIC;
        request.operation = SO2_BUNDLE_POLL;
        if (actor.address && actor.pid) {
            std::snprintf(request.asset, sizeof(request.asset), "%u:%u:%u:%llx:%llx:%llx:%llx",
                          actor.pid, actor.owner, actor.instance,
                          static_cast<unsigned long long>(actor.address),
                          static_cast<unsigned long long>(actor.model),
                          static_cast<unsigned long long>(actor.bindings),
                          static_cast<unsigned long long>(actor.body_view));
        } else {
            // PID check in the guest rejects the zero tuple as an attachment.
            std::snprintf(request.asset, sizeof(request.asset), "0:0:0:0:0:0:0");
        }
        std::vector<unsigned char> payload;
        if (third_person_view && actor.address && !uploaded && !blocked &&
                   GetTickCount64() >= retry_at &&
                   (reply.state == SO2_BUNDLE_IDLE ||
                    (reply.state == SO2_BUNDLE_ERROR && retry_on_error))) {
            if (read_bundle(path, payload)) {
                request.operation = SO2_BUNDLE_LOAD;
                request.sequence = ++sequence;
                request.size = static_cast<uint32_t>(payload.size());
                std::snprintf(request.asset, sizeof(request.asset),
                              "assets/charactermodels/miami.prefab");
                uploaded = true;
                retry_on_error = false;
                state("Uploading the local character model");
            } else {
                blocked = true;
                blocked_permanent = true;
                blocked_file = file_stamp(path);
                last_failure = "model.bundle is missing or invalid beside the DLL";
            }
        }
        if (!transfer(client, &request, sizeof(request), true) ||
            (!payload.empty() && !transfer(client, payload.data(), payload.size(), true)) ||
            !transfer(client, &reply, sizeof(reply), false) ||
            reply.magic != SO2_BUNDLE_MAGIC || reply.state > SO2_BUNDLE_ERROR ||
            !memchr(reply.message, 0, sizeof(reply.message))) break;
        if (reply.state == SO2_BUNDLE_IDLE && !reply.loaded) uploaded = false;
        if (uploaded && reply.state == SO2_BUNDLE_ERROR) {
            uploaded = false;
            last_failure = reply.message;
            const bool permanent = permanent_import_error(reply.message);
            if (permanent || ++failures >= 5) {
                blocked = true;
                blocked_permanent = permanent;
                blocked_file = file_stamp(path);
                retry_on_error = false;
            } else {
                retry_on_error = true;
                retry_at = GetTickCount64() + (1000ull << (failures - 1));
            }
        }
        if (blocked && !blocked_permanent && reply.state == SO2_BUNDLE_IDLE) {
            blocked = false;
            failures = 0;
            retry_on_error = false;
            retry_at = 0;
        }
        if (reply.state == SO2_BUNDLE_IDLE &&
            strstr(reply.message, "Scene changed") && !blocked_permanent) {
            uploaded = false;
            retry_on_error = false;
            blocked = false;
            blocked_permanent = false;
            failures = 0;
            retry_at = 0;
        }
        if (blocked) {
            const std::string message = last_failure + "; waiting for model.bundle change";
            state(message.c_str());
        } else if (retry_on_error && GetTickCount64() < retry_at) {
            const ULONGLONG seconds = (retry_at - GetTickCount64() + 999) / 1000;
            const std::string message = last_failure + "; retry in " +
                                        std::to_string(seconds) + "s";
            state(message.c_str());
        } else if (!third_person_view && reply.state == SO2_BUNDLE_IDLE)
            state("Model hidden in first-person view");
        else if (reply.state == SO2_BUNDLE_IDLE && !actor.address)
            state("Waiting for one verified local player in a match");
        else state(reply.message);
        for (int i = 0; i < 4 && running.load(); ++i) Sleep(25);
    }
    state("Guest model helper disconnected");
}

void server() {
    while (running.load()) {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data)) {
            state("Winsock failed for local model; retrying");
            Sleep(1000);
            continue;
        }
        SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        BOOL exclusive = TRUE;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(SO2_BUNDLE_PORT);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (listener == INVALID_SOCKET ||
            setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<char*>(&exclusive), sizeof(exclusive)) ||
            bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
            listen(listener, 1)) {
            state("Cannot open local model bridge on port 4445; retrying");
            if (listener != INVALID_SOCKET) closesocket(listener);
            WSACleanup();
            Sleep(1000);
            continue;
        }
        state("Waiting for the guest model helper");
        while (running.load()) {
            fd_set sockets; FD_ZERO(&sockets); FD_SET(listener, &sockets);
            timeval wait{0, 250000};
            int count = select(0, &sockets, nullptr, nullptr, &wait);
            if (count < 0) break;
            if (!count) continue;
            SOCKET client = accept(listener, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                { std::lock_guard<std::mutex> guard(state_mutex); active_socket = client; }
                serve(client);
                {
                    std::lock_guard<std::mutex> guard(state_mutex);
                    if (active_socket == client) { active_socket = INVALID_SOCKET; closesocket(client); }
                }
            }
        }
        closesocket(listener);
        WSACleanup();
        if (running.load()) {
            state("Local model bridge stopped; retrying port 4445");
            Sleep(1000);
        }
    }
}
} // namespace

void start() {
    if (!running.exchange(true)) worker = std::thread(server);
}

void stop() {
    running.store(false);
    {
        std::lock_guard<std::mutex> guard(state_mutex);
        if (active_socket != INVALID_SOCKET) {
            SOCKET socket = active_socket;
            active_socket = INVALID_SOCKET;
            shutdown(socket, SD_BOTH);
            closesocket(socket);
        }
    }
    if (worker.joinable()) worker.join();
}

std::string status() {
    std::lock_guard<std::mutex> guard(state_mutex);
    return state_text;
}
} // namespace so2::local_model
