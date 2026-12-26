#include "core/scanner.hpp"
#include "core/common.hpp"

namespace so2 {

std::vector<Region> scan_regions() {
    std::vector<Region> out;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t addr = (uintptr_t)si.lpMinimumApplicationAddress;
    uintptr_t max_addr = (uintptr_t)si.lpMaximumApplicationAddress;
    MEMORY_BASIC_INFORMATION mbi;
    while (addr < max_addr) {
        if (!VirtualQuery((void*)addr, &mbi, sizeof(mbi))) break;
        if (mbi.State == MEM_COMMIT) {
            Region r{ (uintptr_t)mbi.BaseAddress, mbi.RegionSize, mbi.Protect, mbi.Type, mbi.State };
            out.push_back(r);
        }
        addr = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (!mbi.RegionSize) break;
    }
    return out;
}

// Чтение первых 8 байт страницы под SEH: VM BlueStacks декоммитит страницы
// гостя на лету, прямой доступ может дать AV — гасим и считаем нечитаемой.
#ifdef _MSC_VER
static bool page_head(uintptr_t base, uint8_t out[8]) {
    __try {
        const uint8_t* h = (const uint8_t*)base;
        for (int i = 0; i < 8; i++) out[i] = h[i];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
#else
static bool page_head(uintptr_t base, uint8_t out[8]) {
    if (!ptr_readable((void*)base, 8)) return false;
    const uint8_t* h = (const uint8_t*)base;
    for (int i = 0; i < 8; i++) out[i] = h[i];
    return true;
}
#endif

// Диагностические счётчики прохода (сбрасываются в find_libil2cpp)
uint64_t g_diag_regions = 0, g_diag_pages = 0, g_diag_readable = 0, g_diag_magic = 0;
extern uint64_t g_seh_count; extern DWORD g_seh_code;
extern uintptr_t g_seh_addr, g_seh_base;
extern uint64_t g_fail_hdr, g_fail_class, g_fail_type, g_fail_phnum,
                g_fail_phdrread, g_fail_dyn, g_fail_dynread, g_fail_sym,
                g_fail_nsyms, g_ok_symbols, g_ok_nosym;

bool scan_elf_modules(uint16_t machine_filter, const std::function<bool(const GuestModule&)>& cb) {
    for (auto& r : scan_regions()) {
        g_diag_regions++;
        if (r.protect & (PAGE_NOACCESS | PAGE_GUARD)) continue;
        DWORD p = r.protect & 0xFF;
        if (p != PAGE_READONLY && p != PAGE_READWRITE && p != PAGE_WRITECOPY &&
            p != PAGE_EXECUTE_READ && p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY)
            continue;
        if (r.size < 0x1000) continue;

        // BlueStacks мапит гостевую RAM гигантскими слэбами (RWX, до 4+ ГБ):
        // лоадер гостя кладёт .so на произвольных границах страниц ВНУТРИ
        // слэба, поэтому ELF-магию ищем на каждой странице региона, а не
        // только в его начале. Чтения — под SEH.
        for (uintptr_t off = 0; off + 0x1000 <= r.size; off += 0x1000) {
            uintptr_t base = r.base + off;
            g_diag_pages++;
            uint8_t hdr[8];
            if (!page_head(base, hdr)) continue;
            g_diag_readable++;
            if (hdr[0] != 0x7F || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') continue;
            g_diag_magic++;
            if (hdr[4] != 2 /*ELFCLASS64*/) continue;
            GuestModule m;
            if (!elf_parse_seh(base, m)) continue;
            if (machine_filter && m.machine != machine_filter) continue;
            if (cb(m)) return true;
        }
    }
    return false;
}

GuestModule find_libil2cpp() {
    GuestModule found;

    // Диагностика прохода: что вообще видит сканер
    uint64_t n_elf = 0, n_valid = 0, n_x64 = 0, n_arm = 0;
    uint64_t max_x64 = 0, max_arm = 0;
    uintptr_t max_x64_base = 0, max_arm_base = 0;
    g_diag_regions = g_diag_pages = g_diag_readable = g_diag_magic = 0;
    g_fail_hdr = g_fail_class = g_fail_type = g_fail_phnum = 0;
    g_fail_phdrread = g_fail_dyn = g_fail_dynread = g_fail_sym = 0;
    g_fail_nsyms = g_ok_symbols = g_ok_nosym = 0;
    g_seh_count = 0; g_seh_code = 0; g_seh_addr = g_seh_base = 0;

    // Путь 1 — нативный x86_64 билд: экспорт il2cpp_domain_get в .dynsym.
    scan_elf_modules(0, [&](const GuestModule& m) {
        n_elf++;
        if (m.valid) {
            n_valid++;
            if (m.machine == 0x3E) { n_x64++; if (m.mem_size > max_x64) { max_x64 = m.mem_size; max_x64_base = m.base; } }
            if (m.machine == 0xB7) { n_arm++; if (m.mem_size > max_arm) { max_arm = m.mem_size; max_arm_base = m.base; } }
        }
        if (!m.has_symbols || m.mem_size < 0x2000000) return false;
        if (!elf_export(m, "il2cpp_domain_get")) return false;
        found = m;
        return true;
    });
    if (found.valid) return found;

    // Путь 2 — data-only. Axlebolt не кладёт libil2cpp.so на диск и вычищает
    // .dynsym/.dynstr из памяти после линковки, а билд игры arm64-only и крутится
    // под трансляцией. Идентификация по размеру: libil2cpp SO2 = ~199 МБ arm64
    // (text LOAD 0x535F940..0xB882F80 накрывает все RVA методов дампа до ~156 МБ).
    // Старый порог 144 МБ ошибочно резал его — берём крупнейший arm64 40..220 МБ.
    GuestModule arm_cand, x64_cand;
    scan_elf_modules(0, [&](const GuestModule& m) {
        if (m.mem_size < 0x2800000ull || m.mem_size > 0xDC00000ull) return false;
        if (m.machine == 0xB7) {
            if (m.mem_size > arm_cand.mem_size) arm_cand = m;
        } else if (m.machine == 0x3E) {
            if (m.mem_size > x64_cand.mem_size) x64_cand = m;
        }
        return false;
    });
    LOG("[scan] seh: count=%llu code=0x%08lX faultIP=%llx faultMEM=%llx",
        (unsigned long long)g_seh_count, (unsigned long)g_seh_code,
        (unsigned long long)g_seh_addr, (unsigned long long)g_seh_base);
    LOG("[scan] parse: hdr=%llu class=%llu type=%llu phnum=%llu phdrread=%llu dyn=%llu dynread=%llu sym=%llu nsyms=%llu ok_sym=%llu ok_nosym=%llu",
        (unsigned long long)g_fail_hdr, (unsigned long long)g_fail_class, (unsigned long long)g_fail_type,
        (unsigned long long)g_fail_phnum, (unsigned long long)g_fail_phdrread, (unsigned long long)g_fail_dyn,
        (unsigned long long)g_fail_dynread, (unsigned long long)g_fail_sym, (unsigned long long)g_fail_nsyms,
        (unsigned long long)g_ok_symbols, (unsigned long long)g_ok_nosym);
    LOG("[scan] проход: regions=%llu pages=%llu readable=%llu magic=%llu elf=%llu valid=%llu x64=%llu(max %lluM @%llx) arm=%llu(max %lluM @%llx) cand_arm=%d cand_x64=%d",
        (unsigned long long)g_diag_regions, (unsigned long long)g_diag_pages,
        (unsigned long long)g_diag_readable, (unsigned long long)g_diag_magic,
        (unsigned long long)n_elf, (unsigned long long)n_valid,
        (unsigned long long)n_x64, (unsigned long long)(max_x64 >> 20), (unsigned long long)max_x64_base,
        (unsigned long long)n_arm, (unsigned long long)(max_arm >> 20), (unsigned long long)max_arm_base,
        (int)arm_cand.valid, (int)x64_cand.valid);
    if (arm_cand.valid) {
        LOG("[scan] libil2cpp ARM data-only: base=0x%llx size=%lluM (экспорты вычищены)",
            (unsigned long long)arm_cand.base, (unsigned long long)(arm_cand.mem_size >> 20));
        return arm_cand;
    }
    if (x64_cand.valid) {
        LOG("[scan] libil2cpp x64 data-only: base=0x%llx size=%lluM (экспорты вычищены)",
            (unsigned long long)x64_cand.base, (unsigned long long)(x64_cand.mem_size >> 20));
        return x64_cand;
    }
    return found;
}

uintptr_t find_pattern(uintptr_t start, size_t size, const char* pattern, const char* mask) {
    size_t plen = strlen(mask);
    if (!ptr_readable((void*)start, size) || size < plen) return 0;
    const uint8_t* p = (const uint8_t*)start;
    for (size_t i = 0; i <= size - plen; i++) {
        bool ok = true;
        for (size_t j = 0; j < plen; j++) {
            if (mask[j] != '?' && p[i + j] != (uint8_t)pattern[j]) { ok = false; break; }
        }
        if (ok) return start + i;
    }
    return 0;
}

} // namespace so2
