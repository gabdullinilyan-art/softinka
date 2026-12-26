#include "core/elf.hpp"
#include "core/common.hpp"
#include <cstring>

namespace so2 {

// ---- минимальные структуры ELF64 ----
#pragma pack(push, 1)
// Читаем поля Ehdr фиксированными оффсетами:
// e_type @0x10 (u16), e_machine @0x12 (u16), e_phoff @0x20 (u64),
// e_phentsize @0x36 (u16), e_phnum @0x38 (u16)
constexpr size_t E_TYPE = 0x10, E_MACHINE = 0x12, E_PHOFF = 0x20, E_PHENTSIZE = 0x36, E_PHNUM = 0x38;

struct Elf64_Phdr {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};
struct Elf64_Dyn {
    uint64_t d_tag;
    union { uint64_t d_val; uint64_t d_ptr; };
};
#pragma pack(pop)

constexpr uint32_t PT_LOAD = 1, PT_DYNAMIC = 2;
constexpr uint32_t DT_NULL = 0, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6,
                   DT_STRSZ = 10, DT_SYMENT = 11, DT_GNU_HASH = 0x6ffffef5;
constexpr uint16_t ET_DYN = 3;

// sizeof(Elf64_Sym) = 24: st_name u32, st_info u8, st_other u8, st_shndx u16, st_value u64, st_size u64
struct Elf64_Sym_Min {
    uint32_t st_name;
    uint8_t  st_info, st_other;
    uint16_t st_shndx;
    uint64_t st_value, st_size;
};
constexpr size_t SYM_SIZE = 24;

static uint32_t read_u16(uintptr_t a) { return *(uint16_t*)a; }
static uint64_t read_u64(uintptr_t a) { return *(uint64_t*)a; }

// Диагностика: на какой проверке парсер отвергает модули
uint64_t g_fail_hdr = 0, g_fail_class = 0, g_fail_type = 0, g_fail_phnum = 0,
         g_fail_phdrread = 0, g_fail_dyn = 0, g_fail_dynread = 0, g_fail_sym = 0,
         g_fail_nsyms = 0, g_ok_symbols = 0, g_ok_nosym = 0;

void elf_parse_into(uintptr_t base, GuestModule& m) {
    m = GuestModule{};
    m.base = base;
    if (!ptr_readable((void*)base, 0x40)) { g_fail_hdr++; return; }
    if (memcmp((void*)base, "\x7f" "ELF", 4) != 0) { g_fail_hdr++; return; }
    // EI_CLASS = байт @4. НЕ read_u16: байт @5 (EI_DATA=1, LSB) даёт 0x0102 != 2
    // и проверка отбрасывала каждый валидный little-endian ELF64.
    if (*(const uint8_t*)(base + 0x04) != 2 /*ELFCLASS64*/) { g_fail_class++; return; } // только 64-бит
    m.machine = (uint16_t)read_u16(base + E_MACHINE);
    if (read_u16(base + E_TYPE) != ET_DYN) { g_fail_type++; return; }

    uint64_t phoff = read_u64(base + E_PHOFF);
    uint16_t phentsize = (uint16_t)read_u16(base + E_PHENTSIZE);
    uint16_t phnum = (uint16_t)read_u16(base + E_PHNUM);
    if (phnum == 0 || phnum > 256 || phentsize < sizeof(Elf64_Phdr)) { g_fail_phnum++; return; }
    uintptr_t phdr_addr = base + phoff;
    if (!ptr_readable((void*)phdr_addr, (size_t)phnum * phentsize)) { g_fail_phdrread++; return; }

    uintptr_t dyn_vaddr = 0;
    for (int i = 0; i < phnum; i++) {
        Elf64_Phdr* ph = (Elf64_Phdr*)(phdr_addr + (size_t)i * phentsize);
        if (ph->p_type == PT_LOAD) {
            uint64_t end = ph->p_vaddr + ph->p_memsz;
            if (end > m.mem_size) m.mem_size = end;
        } else if (ph->p_type == PT_DYNAMIC) {
            dyn_vaddr = base + ph->p_vaddr;
        }
    }
    if (!dyn_vaddr) { g_fail_dyn++; return; }
    if (!ptr_readable((void*)dyn_vaddr, sizeof(Elf64_Dyn))) { g_fail_dynread++; return; }

    // DT_ записи: в памяти лоадер уже релоцировал d_ptr в абсолютные адреса.
    // Лимит 128 записей и проверка читаемости ДО разыменования:
    // у модулей под протектором .dynamic замусорен и уходит в свободные страницы.
    uintptr_t symtab = 0, strtab = 0, gnu_hash = 0, hash = 0;
    uint64_t syment = SYM_SIZE, strsz = 0;
    int dyn_entries = 0;
    for (Elf64_Dyn* d = (Elf64_Dyn*)dyn_vaddr; dyn_entries < 128; ++d, ++dyn_entries) {
        if (!ptr_readable(d, sizeof(Elf64_Dyn))) break;
        if (d->d_tag == DT_NULL) break;
        switch (d->d_tag) {
        case DT_SYMTAB:  symtab = (uintptr_t)d->d_ptr; break;
        case DT_STRTAB:  strtab = (uintptr_t)d->d_ptr; break;
        case DT_STRSZ:   strsz = d->d_val; break;
        case DT_HASH:    hash = (uintptr_t)d->d_ptr; break;
        case DT_GNU_HASH:gnu_hash = (uintptr_t)d->d_ptr; break;
        case DT_SYMENT:  syment = d->d_val; break;
        }
    }
    if (!symtab || !strtab || syment < SYM_SIZE) {
        // Структура модуля валидна, но .dynsym недоступен (протектор вычистил):
        // модуль пригоден для data-only работы по RVA, экспортов нет.
        g_ok_nosym++;
        m.valid = true;
        return;
    }

    // количество символов: prefer DT_HASH (nbucket+nchain+...), иначе GNU_HASH chains
    size_t nsyms = 0;
    if (hash && ptr_readable((void*)hash, 8)) {
        uint32_t nchain = *(uint32_t*)(hash + 4);
        nsyms = nchain;
    } else if (gnu_hash && ptr_readable((void*)gnu_hash, 16)) {
        // classik: nbuckets, symoffset, bloom_size, bloom_shift
        uint32_t nbuckets = *(uint32_t*)(gnu_hash + 0);
        uint32_t symoffset = *(uint32_t*)(gnu_hash + 4);
        uint32_t bloom_size = *(uint32_t*)(gnu_hash + 8);

        uintptr_t buckets = gnu_hash + 16 + (uintptr_t)bloom_size * 8;
        uintptr_t chain = buckets + (uintptr_t)nbuckets * 4;
        if (nbuckets > 0x100000) nbuckets = 0x100000; // мусорный gnu_hash
        // страницы могут быть декоммичены VM на лету — читаем только проверенные диапазоны
        if (!ptr_readable((void*)buckets, (size_t)nbuckets * 4)) {
            nsyms = symoffset; // таблица недоступна — считаем минимум
        } else {
            uint32_t last = 0;
            for (uint32_t b = 0; b < nbuckets; b++) {
                uint32_t v = *(uint32_t*)(buckets + (size_t)b * 4);
                if (v > last) last = v;
            }
            if (last < symoffset) { nsyms = symoffset; }
            else {
                // идём по цепочке последнего bucket до терминального бита (1<<31)
                uintptr_t c = chain + (size_t)(last - symoffset) * 4;
                uint32_t val = 0;
                int guard = 0;
                while (ptr_readable((void*)c, 4) && guard++ < 0x400000) {
                    val = *(uint32_t*)c;
                    if (val & 0x80000000) break;
                    c += 4;
                }
                nsyms = last + 1 + 0; // последний индекс + 1
            }
        }
    }
    if (nsyms == 0 || nsyms > 0x400000) {
        g_fail_nsyms++;
        m.valid = true; // структура валидна, таблица символов не разбирается
        return;
    }

    m.exports.reserve(2048);
    // Одна bounds-проверка диапазона вместо VirtualQuery на каждый символ:
    // мусорные symtab у протекторных модулей иначе дают миллионы запросов.
    if (strsz == 0 || strsz > 0x4000000) strsz = 0x4000000;
    uintptr_t sym_span = (uintptr_t)nsyms * (uintptr_t)syment;
    if (sym_span && !ptr_readable((void*)symtab, (size_t)sym_span)) nsyms = 0;
    for (size_t i = 0; i < nsyms; i++) {
        Elf64_Sym_Min* s = (Elf64_Sym_Min*)(symtab + i * syment);
        if (!s->st_name || !s->st_value) continue;
        if ((s->st_info & 0xF) != 2 /*STB_GLOBAL*/ && (s->st_info & 0xF) != 1 /*STB_WEAK*/) continue;
        if (s->st_name >= strsz) continue; // имя вне .dynstr — мусор
        const char* name = (const char*)(strtab + s->st_name);
        size_t nl = strnlen(name, 256); // дикие указатели гасит SEH-обёртка парсера
        if (nl == 0 || nl >= 256) continue;
        // st_value у PIE .so = RVA от базы
        m.exports.emplace(std::string(name, nl), base + s->st_value);
    }
    m.has_symbols = true;
    m.valid = true;
    g_ok_symbols++;
}

// SEH-обёртка: без C++ локалей, чтобы MSVC допустил __try.
// VM BlueStacks декоммитит страницы гостя на лету — любой AV гасим.
#ifdef _MSC_VER
uint64_t g_seh_count = 0;
DWORD g_seh_code = 0;
uintptr_t g_seh_addr = 0, g_seh_base = 0;
static int seh_filter(EXCEPTION_POINTERS* ep) {
    g_seh_count++;
    g_seh_code = ep->ExceptionRecord->ExceptionCode;
    g_seh_addr = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    if (ep->ExceptionRecord->NumberParameters >= 2)
        g_seh_base = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    return EXCEPTION_EXECUTE_HANDLER;
}
bool elf_parse_seh(uintptr_t base, GuestModule& out) {
    __try {
        elf_parse_into(base, out);
    } __except (seh_filter(GetExceptionInformation())) {
        out.valid = false;
        out.has_symbols = false;
        return false;
    }
    return out.valid;
}
#else
bool elf_parse_seh(uintptr_t base, GuestModule& out) {
    elf_parse_into(base, out); // mingw: SEH недоступен, полагаемся на ptr_readable
    return out.valid;
}
#endif

uintptr_t elf_export(const GuestModule& mod, const char* name) {
    auto it = mod.exports.find(name);
    return it == mod.exports.end() ? 0 : it->second;
}

} // namespace so2
