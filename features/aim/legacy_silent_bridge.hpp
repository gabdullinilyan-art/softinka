#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>

#include <cstdint>
#include <cstring>

#pragma comment(lib, "advapi32.lib")

namespace so2::legacy_silent_bridge {

using Publish = void (*)(bool, std::uint32_t, float, float, float);

inline bool connected_socket_on_port(SOCKET socket, std::uint16_t port) {
    if (socket == INVALID_SOCKET) return false;
    sockaddr_in local{}, peer{};
    int local_size = sizeof(local), peer_size = sizeof(peer);
    int type = 0, type_size = sizeof(type);
    return getsockopt(socket, SOL_SOCKET, SO_TYPE,
                      reinterpret_cast<char *>(&type), &type_size) == 0 &&
        type == SOCK_STREAM &&
        getsockname(socket, reinterpret_cast<sockaddr *>(&local), &local_size) == 0 &&
        getpeername(socket, reinterpret_cast<sockaddr *>(&peer), &peer_size) == 0 &&
        local.sin_family == AF_INET && peer.sin_family == AF_INET &&
        ntohs(local.sin_port) == port;
}

inline bool file_sha256_matches(const wchar_t *path, const std::uint8_t expected[32]) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                             FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    bool ok = CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES,
                                   CRYPT_VERIFYCONTEXT) != 0 &&
              CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash) != 0;
    std::uint8_t buffer[65536];
    DWORD received = 0;
    while (ok) {
        if (!ReadFile(file, buffer, sizeof(buffer), &received, nullptr)) {
            ok = false;
            break;
        }
        if (!received) break;
        ok = CryptHashData(hash, buffer, received, 0) != 0;
    }
    std::uint8_t digest[32]{};
    DWORD digest_size = sizeof(digest);
    if (ok) ok = CryptGetHashParam(hash, HP_HASHVAL, digest, &digest_size, 0) != 0 &&
                 digest_size == sizeof(digest) &&
                 std::memcmp(digest, expected, sizeof(digest)) == 0;
    if (hash) CryptDestroyHash(hash);
    if (provider) CryptReleaseContext(provider, 0);
    CloseHandle(file);
    return ok;
}

// Exact build/Release/so2_cheat_v70.dll: SHA-256 and in-memory PE/code checks
// gate the private function RVA. The old function uses its own socket/mutex.
inline Publish resolve_exact_v70() {
    static constexpr std::uint8_t kFileHash[32] = {
        0xbf,0xe3,0x4b,0x18,0x24,0x17,0x80,0x17,
        0xcf,0xb9,0xe2,0x3f,0x43,0x50,0xf4,0xa7,
        0xfe,0x0f,0x44,0x08,0x93,0x8a,0x42,0xed,
        0x27,0x72,0x31,0xf4,0x30,0xec,0x99,0xd7
    };
    static constexpr std::uintptr_t kPublishRva = 0xCEC0;
    static constexpr std::uintptr_t kSocketRva = 0x1282D0;
    static constexpr std::uintptr_t kMagicRva = 0xCF18;
    static constexpr std::uint8_t kPrologue[] = {
        0x40,0x56,0x48,0x83,0xec,0x50,0x48,0x8b,
        0x05,0x73,0x20,0x1c,0x00,0x48,0x33,0xc4
    };
    static constexpr std::uint8_t kMagicInstruction[] = {
        0xc7,0x44,0x24,0x20,0x93,0x70,0x16,0x3e
    };
    static HMODULE verified = []() -> HMODULE {
        HMODULE module = GetModuleHandleW(L"so2_cheat_v70.dll");
        if (!module) return nullptr;
        wchar_t path[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
        if (!length || length >= MAX_PATH ||
            !file_sha256_matches(path, kFileHash)) return nullptr;
        const auto *base = reinterpret_cast<const std::uint8_t *>(module);
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
            dos->e_lfanew > 0x1000) return nullptr;
        const auto *pe = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
        if (pe->Signature != IMAGE_NT_SIGNATURE ||
            pe->FileHeader.TimeDateStamp != 0x6ADA741B ||
            pe->OptionalHeader.SizeOfImage != 0x697000 ||
            kSocketRva + sizeof(SOCKET) > pe->OptionalHeader.SizeOfImage ||
            std::memcmp(base + kPublishRva, kPrologue, sizeof(kPrologue)) != 0 ||
            std::memcmp(base + kMagicRva, kMagicInstruction,
                        sizeof(kMagicInstruction)) != 0) return nullptr;
        return module;
    }();
    if (!verified || GetModuleHandleW(L"so2_cheat_v70.dll") != verified)
        return nullptr;
    const auto *base = reinterpret_cast<const std::uint8_t *>(verified);
    SOCKET client = INVALID_SOCKET;
    std::memcpy(&client, base + kSocketRva, sizeof(client));
    if (!connected_socket_on_port(client, 4443)) return nullptr;
    return reinterpret_cast<Publish>(
        reinterpret_cast<std::uintptr_t>(verified) + kPublishRva);
}

} // namespace so2::legacy_silent_bridge
