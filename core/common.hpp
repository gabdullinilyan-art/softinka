// common.hpp — базовые утилиты DLL
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>

namespace so2 {

// ---- лог в %APPDATA%\SO2Cheat\cheat.log ----
void log_open();
void log_write(const char* fmt, ...);
#define LOG(...) so2::log_write(__VA_ARGS__)

// ---- безопасное чтение гостевой памяти ----
// Кэш VirtualQuery по страницам: перед каждым разыменованием указателя
// проверяем, что страница закоммичена и читаема. Указатели гостея —
// прямые хостовые VA (BlueStacks маппит модули гостея в своё АП),
// но мусорные указатели в несинхронизированных полях стоит фильтровать.
bool ptr_readable(const void* p, size_t size = 8);
void*  safe_ptr(uintptr_t addr, size_t size = 8);
void  page_cache_flush();   // сброс кэша читаемости страниц

template <typename T>
inline bool read_mem(uintptr_t addr, T& out) {
    if (!ptr_readable((void*)addr, sizeof(T))) return false;
    memcpy(&out, (void*)addr, sizeof(T));
    return true;
}
template <typename T>
inline T read_or(uintptr_t addr, const T& def) {
    T v;
    if (!read_mem(addr, v)) return def;
    return v;
}

// ---- строка il2cpp (UTF-16) -> utf8 ----
std::string il2cpp_string_to_utf8(uintptr_t str_obj);

// файл конфига
std::string config_dir();
std::string config_path();

} // namespace so2
