#pragma once

#include <cstdint>
#include <string>

namespace loader {

// The UI only reads process state. Implementations of these functions live in
// backend.cpp so that rendering and installation remain independent.
struct Status {
    bool host_running = false;
    bool game_running = false;
    bool helper_present = false;
    bool module_loaded = false;
    bool ready = false;
    std::uint32_t host_pid = 0;
    std::wstring host_label;
    std::wstring game_label;
    std::wstring helper_label;
    std::wstring module_label;
    std::wstring blocker_label;
    std::wstring dll_path;
    std::wstring helper_path;
    std::wstring version;
};

struct Result {
    bool ok = false;
    std::wstring message;
};

Status refresh_status();
Result build();
Result install(const std::wstring& dll_path, const std::wstring& helper_path);

} // namespace loader
