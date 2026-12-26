// elf.hpp — парсинг in-memory ELF64 (гостевые .so модули BlueStacks)
#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>

namespace so2 {

// Модуль, загруженный кастомным лоадером гостя (не виден в PEB / EnumProcessModules!)
struct GuestModule {
    uintptr_t base = 0;
    uint64_t  mem_size = 0;      // суммарный p_memsz исполняемых сегментов
    uint16_t  machine = 0;       // EM_X86_64=0x3E, EM_AARCH64=0xB7
    bool      valid = false;
    bool      has_symbols = false; // .dynsym доступен (протектор Axlebolt вычищает его)
    std::unordered_map<std::string, uintptr_t> exports; // имя -> абсолютный адрес
};

// Парсит ELF по базовому адресу в готовый объект (сбрасывает его перед заполнением).
// Возвращает valid=true, если структура читается и это ET_DYN shared object.
// has_symbols=false, если .dynsym/.dynstr вычищены из памяти (data-only режим).
void elf_parse_into(uintptr_t base, GuestModule& out);

// SEH-защищённая обёртка: страницы гостя могут быть декоммичены VM на лету,
// любой AV внутри парсера гасится (модуль помечается невалидным).
bool elf_parse_seh(uintptr_t base, GuestModule& out);

// Адрес экспорта или 0.
uintptr_t elf_export(const GuestModule& mod, const char* name);

} // namespace so2
