#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "mics/cosmetics/knife_bundle.hpp"
#include "core/common.hpp"
#define SO2_BUNDLE_PORT 4456
#include "guest/assets/bundle_protocol.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace so2::knife_bundle {
namespace {
constexpr const char* kPrefab = "assets/so2butterfly/butterfly.prefab";
constexpr const char* kUnityVersion = "6000.3.13f1";
constexpr size_t kMaxBundleSize = 128u * 1024u * 1024u;
constexpr size_t kMaxManifestSize = 16u * 1024u;

std::atomic<bool> running{false};
std::thread worker;
std::mutex state_mutex;
std::string state_text = "Waiting for the CS2 Butterfly helper";
char module_anchor;

void set_state(const char* message) {
    std::lock_guard<std::mutex> guard(state_mutex);
    if (state_text == message) return;
    state_text = message;
    const std::string line = "[so2 butterfly] " + state_text + "\n";
    OutputDebugStringA(line.c_str());
    LOG("[butterfly] %s", state_text.c_str());
}

std::wstring module_directory() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_anchor), &module)) return {};
    wchar_t name[32768]{};
    const DWORD n = GetModuleFileNameW(module, name, static_cast<DWORD>(std::size(name)));
    if (!n || n >= std::size(name)) return {};
    std::wstring path(name, n);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    path.resize(slash + 1);
    return path;
}

struct FileStamp {
    uint64_t size = 0;
    uint64_t modified = 0;
    bool exists = false;
};

FileStamp file_stamp(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) ||
        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return {(uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow,
            (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) |
                data.ftLastWriteTime.dwLowDateTime, true};
}

bool same_file(FileStamp a, FileStamp b) {
    return a.exists == b.exists && a.size == b.size && a.modified == b.modified;
}

bool read_file(const std::wstring& path, size_t max_size,
               std::vector<unsigned char>& output) {
    output.clear();
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER length{};
    bool ok = GetFileSizeEx(file, &length) && length.QuadPart > 0 &&
              static_cast<uint64_t>(length.QuadPart) <= max_size;
    if (ok) {
        output.resize(static_cast<size_t>(length.QuadPart));
        DWORD count = 0;
        ok = ReadFile(file, output.data(), static_cast<DWORD>(output.size()),
                      &count, nullptr) && count == output.size();
    }
    CloseHandle(file);
    if (!ok) output.clear();
    return ok;
}

// The build script emits a small flat JSON object. Reject duplicate keys,
// escapes, unknown fields, and trailing data so a stale sidecar cannot silently
// qualify a different bundle.
class ManifestReader {
public:
    explicit ManifestReader(const std::vector<unsigned char>& bytes)
        : text_(reinterpret_cast<const char*>(bytes.data()), bytes.size()) {}

    bool valid() {
        if (!take('{')) return false;
        unsigned fields = 0;
        while (true) {
            skip_space();
            if (take('}')) break;
            std::string key;
            if (!string(key) || !take(':')) return false;
            unsigned bit = 0;
            if (key == "unity") bit = 1u << 0;
            else if (key == "target") bit = 1u << 1;
            else if (key == "bundle") bit = 1u << 2;
            else if (key == "prefab") bit = 1u << 3;
            else if (key == "clip_count") bit = 1u << 4;
            else if (key == "crc") bit = 1u << 5;
            else return false;
            if (fields & bit) return false;
            fields |= bit;
            if (bit <= (1u << 3)) {
                std::string value;
                if (!string(value)) return false;
                const char* expected = bit == 1 ? kUnityVersion :
                    bit == 2 ? "Android" :
                    bit == 4 ? "butterfly.bundle" : kPrefab;
                if (value != expected) return false;
            } else {
                uint32_t value = 0;
                if (!number(value)) return false;
                if (bit == (1u << 4) && (value < 16 || value > 1024)) return false;
                if (bit == (1u << 5) && !value) return false;
            }
            skip_space();
            if (take('}')) break;
            if (!take(',')) return false;
        }
        skip_space();
        return fields == 0x3fu && position_ == text_.size();
    }

private:
    void skip_space() {
        while (position_ < text_.size() &&
               (text_[position_] == ' ' || text_[position_] == '\n' ||
                text_[position_] == '\r' || text_[position_] == '\t')) ++position_;
    }
    bool take(char c) {
        skip_space();
        if (position_ == text_.size() || text_[position_] != c) return false;
        ++position_;
        return true;
    }
    bool string(std::string& value) {
        if (!take('"')) return false;
        const size_t begin = position_;
        while (position_ < text_.size() && text_[position_] != '"') {
            const unsigned char c = static_cast<unsigned char>(text_[position_]);
            if (c < 0x20 || c == '\\' || c > 0x7e) return false;
            ++position_;
        }
        if (position_ == text_.size()) return false;
        value = text_.substr(begin, position_ - begin);
        ++position_;
        return true;
    }
    bool number(uint32_t& value) {
        skip_space();
        if (position_ == text_.size() || !std::isdigit(
                static_cast<unsigned char>(text_[position_]))) return false;
        const size_t begin = position_;
        uint64_t result = 0;
        while (position_ < text_.size() && std::isdigit(
                   static_cast<unsigned char>(text_[position_]))) {
            result = result * 10 + static_cast<unsigned>(text_[position_] - '0');
            if (result > std::numeric_limits<uint32_t>::max()) return false;
            ++position_;
        }
        if (position_ - begin > 1 && text_[begin] == '0') return false;
        value = static_cast<uint32_t>(result);
        return true;
    }
    std::string text_;
    size_t position_ = 0;
};

bool unityfs_valid(const std::vector<unsigned char>& bytes) {
    if (bytes.size() < 40 || memcmp(bytes.data(), "UnityFS\0", 8)) return false;
    const uint32_t format = uint32_t(bytes[8]) << 24 | uint32_t(bytes[9]) << 16 |
                            uint32_t(bytes[10]) << 8 | uint32_t(bytes[11]);
    if (format != 8) return false;
    size_t position = 12;
    for (unsigned field = 0; field < 2; ++field) {
        const size_t begin = position;
        while (position < bytes.size() && position < 256 && bytes[position])
            ++position;
        if (position == bytes.size() || position >= 256) return false;
        if (field == 1 &&
            std::string(reinterpret_cast<const char*>(bytes.data() + begin),
                        position - begin) != kUnityVersion) return false;
        ++position;
    }
    if (position + 8 > bytes.size()) return false;
    uint64_t declared_size = 0;
    for (unsigned i = 0; i < 8; ++i)
        declared_size = declared_size << 8 | bytes[position + i];
    return declared_size == bytes.size();
}

struct Artifact {
    FileStamp bundle_stamp{}, manifest_stamp{};
    bool checked = false, valid = false;
    std::vector<unsigned char> bytes;
};

bool refresh_artifact(Artifact& artifact, const std::wstring& directory) {
    const std::wstring bundle = directory + L"butterfly.bundle";
    const std::wstring manifest = directory + L"butterfly.json";
    const FileStamp bundle_stamp = file_stamp(bundle);
    const FileStamp manifest_stamp = file_stamp(manifest);
    if (artifact.checked && same_file(artifact.bundle_stamp, bundle_stamp) &&
        same_file(artifact.manifest_stamp, manifest_stamp)) return false;
    artifact = {};
    artifact.checked = true;
    artifact.bundle_stamp = bundle_stamp;
    artifact.manifest_stamp = manifest_stamp;
    if (!bundle_stamp.exists || !manifest_stamp.exists ||
        bundle_stamp.size < 40 || bundle_stamp.size > kMaxBundleSize ||
        manifest_stamp.size > kMaxManifestSize) return true;
    std::vector<unsigned char> manifest_bytes;
    if (!read_file(manifest, kMaxManifestSize, manifest_bytes) ||
        !ManifestReader(manifest_bytes).valid() ||
        !read_file(bundle, kMaxBundleSize, artifact.bytes) ||
        !unityfs_valid(artifact.bytes) ||
        !same_file(bundle_stamp, file_stamp(bundle)) ||
        !same_file(manifest_stamp, file_stamp(manifest))) {
        artifact.bytes.clear();
        return true;
    }
    artifact.valid = true;
    return true;
}

bool transfer(SOCKET socket, void* data, size_t length, bool sending) {
    auto* cursor = static_cast<char*>(data);
    while (length) {
        const int n = sending ? send(socket, cursor,
                         static_cast<int>(std::min(length, size_t(65536))), 0) :
            recv(socket, cursor,
                 static_cast<int>(std::min(length, size_t(65536))), 0);
        if (n <= 0) return false;
        cursor += n;
        length -= n;
    }
    return true;
}

so2_bundle_request request_for(uint32_t operation, uint32_t sequence = 0,
                               uint32_t size = 0) {
    so2_bundle_request request{};
    request.magic = SO2_BUNDLE_MAGIC;
    request.operation = operation;
    request.sequence = sequence;
    request.size = size;
    if (operation == SO2_BUNDLE_LOAD)
        std::strncpy(request.asset, kPrefab, sizeof(request.asset) - 1);
    return request;
}

void serve(SOCKET client, const std::wstring& directory) {
    DWORD timeout = 1500;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<char*>(&timeout), sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<char*>(&timeout), sizeof(timeout));
    Artifact artifact;
    bool uploaded = false;
    FileStamp uploaded_bundle{}, uploaded_manifest{};
    uint32_t sequence = 0;
    ULONGLONG retry_at = 0;
    unsigned failures = 0;
    bool blocked = false;
    so2_bundle_reply reply{};
    reply.state = SO2_BUNDLE_IDLE;

    while (running.load()) {
        if (refresh_artifact(artifact, directory)) {
            blocked = false;
            failures = 0;
            retry_at = 0;
        }
        const bool artifact_changed = uploaded &&
            (!same_file(uploaded_bundle, artifact.bundle_stamp) ||
             !same_file(uploaded_manifest, artifact.manifest_stamp));
        uint32_t operation = SO2_BUNDLE_POLL;
        if (artifact_changed || (uploaded && !artifact.valid) ||
            (reply.loaded && !uploaded))
            operation = SO2_BUNDLE_CLEAR;
        else if (artifact.valid && !uploaded && !blocked &&
                 GetTickCount64() >= retry_at &&
                 (reply.state == SO2_BUNDLE_IDLE || reply.state == SO2_BUNDLE_ERROR))
            operation = SO2_BUNDLE_LOAD;

        so2_bundle_request request = request_for(
            operation, operation == SO2_BUNDLE_LOAD ? ++sequence : 0,
            operation == SO2_BUNDLE_LOAD ? static_cast<uint32_t>(artifact.bytes.size()) : 0);
        if (!transfer(client, &request, sizeof(request), true) ||
            (operation == SO2_BUNDLE_LOAD &&
             !transfer(client, artifact.bytes.data(), artifact.bytes.size(), true)) ||
            !transfer(client, &reply, sizeof(reply), false) ||
            reply.magic != SO2_BUNDLE_MAGIC || reply.state > SO2_BUNDLE_ERROR ||
            !memchr(reply.message, 0, sizeof(reply.message))) break;

        if (operation == SO2_BUNDLE_LOAD) {
            uploaded = true;
            uploaded_bundle = artifact.bundle_stamp;
            uploaded_manifest = artifact.manifest_stamp;
        } else if (operation == SO2_BUNDLE_CLEAR) {
            uploaded = false;
            failures = 0;
            retry_at = 0;
        }
        if (reply.state == SO2_BUNDLE_ERROR) {
            const bool new_error = operation == SO2_BUNDLE_LOAD || uploaded;
            uploaded = false;
            if (new_error) {
                ++failures;
                const unsigned backoff = std::min(failures, 5u);
                retry_at = GetTickCount64() + (1000ull << (backoff - 1));
                blocked = failures >= 5 ||
                          strstr(reply.message, "AssetBundle load failed") ||
                          strstr(reply.message, "prefab not found") ||
                          strstr(reply.message, "Unity profile mismatch");
            }
            set_state(reply.message);
        } else if (reply.state == SO2_BUNDLE_IDLE &&
                   strstr(reply.message, "Scene changed")) {
            uploaded = false;
            failures = 0;
            retry_at = 0;
            set_state(reply.message);
        } else if (!artifact.valid) {
            set_state("butterfly.bundle and butterfly.json are missing or invalid beside the DLL");
        } else if (operation == SO2_BUNDLE_LOAD) {
            set_state("CS2 Butterfly bundle sent to guest helper");
        } else if (blocked) {
            set_state("CS2 Butterfly import failed; waiting for bundle file change");
        } else {
            set_state(reply.message);
        }
        for (int i = 0; i < 4 && running.load(); ++i) Sleep(25);
    }
    // Give the helper a normal CLEAR during orderly shutdown. A transport
    // failure is handled by the guest disconnect path.
    if (!running.load()) {
        so2_bundle_request clear = request_for(SO2_BUNDLE_CLEAR);
        transfer(client, &clear, sizeof(clear), true);
    }
    set_state("CS2 Butterfly guest helper disconnected");
}

void server() {
    const std::wstring directory = module_directory();
    if (directory.empty()) {
        set_state("Cannot resolve DLL directory for CS2 Butterfly bundle");
        return;
    }
    while (running.load()) {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data)) {
            set_state("Winsock initialization failed for CS2 Butterfly bridge");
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
            set_state("Cannot open CS2 Butterfly bridge on port 4456");
            if (listener != INVALID_SOCKET) closesocket(listener);
            WSACleanup();
            Sleep(1000);
            continue;
        }
        set_state("Waiting for the CS2 Butterfly guest helper");
        while (running.load()) {
            fd_set sockets;
            FD_ZERO(&sockets);
            FD_SET(listener, &sockets);
            timeval wait{0, 250000};
            const int count = select(0, &sockets, nullptr, nullptr, &wait);
            if (count < 0) break;
            if (!count) continue;
            SOCKET client = accept(listener, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                serve(client, directory);
                closesocket(client);
            }
        }
        closesocket(listener);
        WSACleanup();
    }
}
} // namespace

void start() {
    if (!running.exchange(true)) worker = std::thread(server);
}

void stop() {
    running.store(false);
    if (worker.joinable()) worker.join();
}

std::string status() {
    std::lock_guard<std::mutex> guard(state_mutex);
    return state_text;
}
} // namespace so2::knife_bundle
