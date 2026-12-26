// scanner.hpp — обход памяти процесса HD-Player.exe и поиск гостевых ELF-модулей
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "core/elf.hpp"
#include <vector>
#include <functional>

namespace so2 {

struct Region {
    uintptr_t base, size;
    DWORD protect, type, state;
};

// Обход всех коммит-регионов адресного пространства текущего процесса.
std::vector<Region> scan_regions();

// Ищет все in-memory ELF64 shared objects. Фильтр по machine: 0x3E=x86_64,
// 0xB7=aarch64, 0=любой. callback вызывается на каждый найденный модуль,
// вернуть true чтобы остановить поиск.
bool scan_elf_modules(uint16_t machine_filter,
                      const std::function<bool(const GuestModule&)>& callback);

// Находит libil2cpp.so: ELF64 ET_DYN c экспортом il2cpp_domain_get.
// Возвращает GuestModule (valid=false если не найден).
GuestModule find_libil2cpp();

// AOB-поиск внутри диапазона (маска: '?' — любой байт)
uintptr_t find_pattern(uintptr_t start, size_t size, const char* pattern, const char* mask);

} // namespace so2
