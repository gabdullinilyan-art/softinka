// bstk_vmm.cpp — прямой доступ к памяти гостя через BstkVMM.dll
// Nerest-подход: GetModuleHandleW("BstkVMM.dll") + GetProcAddress × 8.
// PVM находим сканом writable-данных BstkVMM на валидный указатель,
// CR3 берём из vCPU напрямую, чтение — через page walk + GCPhys2CCPtr.
#include "core/memory/bstk_vmm.hpp"
#include "core/common.hpp"
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#include <cstring>
#include "third_party/minhook/include/MinHook.h"

namespace so2 {
namespace vmm {

VMMCtx g_vmm;

// ---- хук PGMR3PhysReadExternal для захвата pVM из аргумента ----
typedef int (*orig_PhysRead_t)(void*, uint64_t, void*, size_t, uint32_t);
static orig_PhysRead_t orig_PhysRead = nullptr;

static int hook_PhysRead(void* pVM, uint64_t GCPhys, void* pvDst, size_t cb, uint32_t flags) {
    if (!g_vmm.pVM && pVM) {
        __try {
            if (g_vmm.GetCpuById) {
                void* vcpu = g_vmm.GetCpuById(pVM, 0);
                if (vcpu && g_vmm.GetGuestCR3) {
                    uint64_t cr3 = g_vmm.GetGuestCR3(vcpu) & ~0xFFFull;
                    if (cr3 > 0x1000 && cr3 < 0x400000000) {
                        g_vmm.pVM = pVM;
                        g_vmm.pVCpu = vcpu;
                        g_vmm.cr3 = cr3;
                        LOG("[vmm] PVM ЗАХВАЧЕН ЧЕРЕЗ ХУК: pVM=%p CR3=0x%llX",
                            pVM, (unsigned long long)cr3);
                        MH_DisableHook((LPVOID)g_vmm.PhysRead);
                    }
                }
            }
        } __except (1) {}
    }
    if (orig_PhysRead)
        return orig_PhysRead(pVM, GCPhys, pvDst, cb, flags);
    return -1;
}

// 4-уровневый walk: guest VA → guest PA через CR3
// Возвращает физический адрес или 0 при ошибке
static uint64_t walk_page_table(uint64_t va) {
    if (!g_vmm.cr3) return 0;
    uint64_t table = g_vmm.cr3 & ~0xFFFull;

    for (int level = 3; level >= 0; level--) {
        uint32_t idx = (uint32_t)((va >> (12 + 9 * level)) & 0x1FF);
        uint64_t entry_addr = table + idx * 8;

        // читаем PTE через PGMR3PhysReadExternal (1-в-1 с подходом Nerest)
        uint64_t entry = 0;
        if (g_vmm.PhysRead) {
            if (g_vmm.PhysRead(g_vmm.pVM, entry_addr, &entry, 8, 0) != 0)
                return 0;
        } else {
            return 0;
        }

        if (!(entry & 1)) return 0;   // not present

        if (level > 0 && (entry & 0x80)) {   // large page (2MB or 1GB)
            uint32_t shift = 12 + 9 * level;
            uint64_t base = (entry & 0x000FFFFFFFFFF000) & ~((1ULL << shift) - 1);
            return base | (va & ((1ULL << shift) - 1));
        }
        table = entry & 0x000FFFFFFFFFF000;
    }
    return table | (va & 0xFFF);
}

uint64_t guest_va_to_pa(uint64_t va) {
    return walk_page_table(va);
}

bool read_guest(uint64_t guest_va, void* out, uint32_t len) {
    if (!g_vmm.ready()) return false;
    // побайтово через VA→PA→PGMR3PhysReadExternal
    uint8_t* dst = (uint8_t*)out;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pa = walk_page_table(guest_va + done);
        if (!pa) return false;
        uint32_t chunk = 0x1000 - (uint32_t)(pa & 0xFFF);
        if (chunk > len - done) chunk = len - done;
        if (g_vmm.PhysRead(g_vmm.pVM, pa, dst + done, chunk, 0) != 0)
            return false;
        done += chunk;
    }
    return true;
}

bool read_guest_fast(uint64_t guest_va, void* out, uint32_t len) {
    if (!g_vmm.ready() || !g_vmm.GCPhys2CCPtrRO) return false;
    uint8_t* dst = (uint8_t*)out;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pa = walk_page_table(guest_va + done);
        if (!pa) return false;
        uint64_t page = pa & ~0xFFFull;
        uint32_t off = (uint32_t)(pa & 0xFFF);
        void* host_ptr = nullptr;
        void* lock = nullptr;
        if (g_vmm.GCPhys2CCPtrRO(g_vmm.pVM, page, &host_ptr, &lock) != 0)
            return false;
        uint32_t chunk = 0x1000 - off;
        if (chunk > len - done) chunk = len - done;
        memcpy(dst + done, (uint8_t*)host_ptr + off, chunk);
        if (g_vmm.ReleaseLock && lock)
            g_vmm.ReleaseLock(g_vmm.pVM, lock);
        done += chunk;
    }
    return true;
}

bool init() {
    if (g_vmm.mod) return g_vmm.ready();

    g_vmm.mod = GetModuleHandleW(L"BstkVMM.dll");
    // BstkVMM может грузиться ПОЗЖЕ нашего инжекта — пробуем LoadLibrary
    g_vmm.mod = GetModuleHandleW(L"BstkVMM.dll");
    if (!g_vmm.mod) {
        g_vmm.mod = LoadLibraryW(L"BstkVMM.dll");
        if (g_vmm.mod)
            LOG("[vmm] BstkVMM.dll дозагружен LoadLibrary @ %p", (void*)g_vmm.mod);
    }
    if (!g_vmm.mod) {
        // полный путь
        g_vmm.mod = LoadLibraryW(L"C:\\Program Files\\BlueStacks_nxt\\BstkVMM.dll");
        if (g_vmm.mod)
            LOG("[vmm] BstkVMM.dll загружен по полному пути @ %p", (void*)g_vmm.mod);
    }
    if (!g_vmm.mod) {
        LOG("[vmm] BstkVMM.dll не загружен (попробуем позже)");
        // фоновый retry-поток
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            for (int i = 0; i < 300; i++) {   // до 5 минут
                Sleep(1000);
                HMODULE m = GetModuleHandleW(L"BstkVMM.dll");
                if (!m) m = LoadLibraryW(L"BstkVMM.dll");
                if (m) {
                    LOG("[vmm] BstkVMM.dll появился на попытке %d @ %p", i, (void*)m);
                    init();   // рекурсивный вызов init
                    return 0;
                }
            }
            return 0;
        }, nullptr, 0, nullptr);
        return false;
    }
    LOG("[vmm] BstkVMM.dll @ %p", (void*)g_vmm.mod);

    // резолв экспортов
    g_vmm.GetCpuById = (FN_VMMGetCpuById)GetProcAddress(g_vmm.mod, "VMMGetCpuById");
    g_vmm.GetGuestCR3 = (FN_CPUMGetGuestCR3)GetProcAddress(g_vmm.mod, "CPUMGetGuestCR3");
    g_vmm.QueryGuestMsr = (FN_CPUMQueryGuestMsr)GetProcAddress(g_vmm.mod, "CPUMQueryGuestMsr");
    g_vmm.GetVM = (FN_VMR3GetVM)GetProcAddress(g_vmm.mod, "VMR3GetVM");
    g_vmm.GetState = (FN_VMR3GetState)GetProcAddress(g_vmm.mod, "VMR3GetState");
    g_vmm.PhysRead = (FN_PGMR3PhysReadExternal)GetProcAddress(g_vmm.mod, "PGMR3PhysReadExternal");
    g_vmm.PhysWrite = (FN_PGMR3PhysWriteExternal)GetProcAddress(g_vmm.mod, "PGMR3PhysWriteExternal");
    g_vmm.GCPhys2CCPtrRO = (FN_PGMR3PhysGCPhys2CCPtrReadOnlyExternal)GetProcAddress(g_vmm.mod, "PGMR3PhysGCPhys2CCPtrReadOnlyExternal");
    g_vmm.ReleaseLock = (FN_PGMPhysReleasePageMappingLock)GetProcAddress(g_vmm.mod, "PGMPhysReleasePageMappingLock");

    LOG("[vmm] экспорты: cpu=%p cr3=%p rd=%p map=%p rel=%p",
        (void*)g_vmm.GetCpuById, (void*)g_vmm.GetGuestCR3,
        (void*)g_vmm.PhysRead, (void*)g_vmm.GCPhys2CCPtrRO,
        (void*)g_vmm.ReleaseLock);

    if (!g_vmm.GetCpuById || !g_vmm.GetGuestCR3 || !g_vmm.PhysRead) {
        LOG("[vmm] критические экспорты не найдены");
        return false;
    }

    // ---- ПРИОРИТЕТ: хук PhysRead для захвата pVM (Nerest-подход) ----
    if (!g_vmm.pVM) {
        MH_STATUS mh = MH_CreateHook((LPVOID)g_vmm.PhysRead, (LPVOID)hook_PhysRead,
                                      (LPVOID*)&orig_PhysRead);
        if (mh == MH_OK) {
            mh = MH_EnableHook((LPVOID)g_vmm.PhysRead);
            if (mh == MH_OK) {
                LOG("[vmm] хук PhysRead установлен — ждём pVM из первого вызова");
                // ждём до 10 сек (VM активно работает)
                for (int w = 0; w < 100 && !g_vmm.pVM; w++) Sleep(100);
                if (g_vmm.pVM) {
                    LOG("[vmm] PVM захвачен через хук");
                    return g_vmm.cr3 != 0;
                }
                MH_DisableHook((LPVOID)g_vmm.PhysRead);
                LOG("[vmm] хук не сработал за 10с — переходим к скану");
            }
        }
    }

    // ---- поиск pVM: два прохода ----
    // 1) весь образ BstkVMM.dll (не только вторая половина)
    // 2) RW-куча HD-Player.exe (PVM — heap-аллокация)
    if (!g_vmm.pVM) {
        // --- проход 1: весь BstkVMM.dll ---
        MODULEINFO mi = {};
        GetModuleInformation(GetCurrentProcess(), g_vmm.mod, &mi, sizeof(mi));
        LOG("[vmm] скан BstkVMM весь образ (%lu байт)", mi.SizeOfImage);
        uint8_t* base = (uint8_t*)mi.lpBaseOfDll;
        uint32_t size = mi.SizeOfImage;
        for (uint32_t off = 0; off + 8 <= size; off += 8) {
            uint64_t val;
            __try { memcpy(&val, base + off, 8); } __except (1) { continue; }
            if (val < 0x10000 || val > 0x7FFFFFFFFFFFull) continue;
            if (val >= (uint64_t)base && val < (uint64_t)(base + size)) continue;
            if (val & 7) continue;
            __try {
                int state = g_vmm.GetState((void*)val);
                if (state >= 1 && state <= 7) {   // RUNNING=2..DESTROYING=7
                    void* vcpu = g_vmm.GetCpuById((void*)val, 0);
                    if (vcpu) {
                        uint64_t cr3 = g_vmm.GetGuestCR3(vcpu) & ~0xFFFull;
                        if (cr3 > 0x1000 && cr3 < 0x400000000) {
                            g_vmm.pVM = (void*)val;
                            g_vmm.pVCpu = vcpu;
                            g_vmm.cr3 = cr3;
                            LOG("[vmm] PVM найден (BstkVMM+0x%X): state=%d CR3=0x%llX",
                                off, state, (unsigned long long)cr3);
                        }
                    }
                }
            } __except (1) { continue; }
            if (g_vmm.pVM) break;
        }
    }

    // --- проход 2: RW-регионы кучи HD-Player (если в BstkVMM не нашли) ---
    if (!g_vmm.pVM) {
        LOG("[vmm] скан кучи HD-Player на PVM...");
        // перечисление регионов
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        uint8_t* scan = (uint8_t*)si.lpMinimumApplicationAddress;
        MEMORY_BASIC_INFORMATION mbi;
        uint64_t candidates_checked = 0;
        while (VirtualQuery(scan, &mbi, sizeof(mbi)) == sizeof(mbi)) {
            if (mbi.State == MEM_COMMIT &&
                (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_EXECUTE_READWRITE) &&
                mbi.RegionSize >= 0x10000 && mbi.RegionSize <= 0x10000000) {
                // скан региона
                for (uint8_t* p = (uint8_t*)mbi.BaseAddress;
                     p + 8 <= (uint8_t*)mbi.BaseAddress + mbi.RegionSize; p += 8) {
                    uint64_t val;
                    __try { memcpy(&val, p, 8); } __except (1) { break; }
                    if (val < 0x10000 || val > 0x7FFFFFFFFFFFull) continue;
                    if (val & 7) continue;
                    // не указывает на самого себя (не ссылка в куче на кучу рядом)
                    if (val >= (uint64_t)mbi.BaseAddress &&
                        val < (uint64_t)mbi.BaseAddress + mbi.RegionSize) continue;
                    __try {
                        int state = g_vmm.GetState((void*)val);
                        if (state >= 1 && state <= 7) {
                            void* vcpu = g_vmm.GetCpuById((void*)val, 0);
                            if (vcpu) {
                                uint64_t cr3 = g_vmm.GetGuestCR3(vcpu) & ~0xFFFull;
                                if (cr3 > 0x1000 && cr3 < 0x400000000) {
                                    g_vmm.pVM = (void*)val;
                                    g_vmm.pVCpu = vcpu;
                                    g_vmm.cr3 = cr3;
                                    LOG("[vmm] PVM найден (heap 0x%llX): state=%d CR3=0x%llX",
                                        (unsigned long long)val, state, (unsigned long long)cr3);
                                }
                            }
                        }
                    } __except (1) { continue; }
                    candidates_checked++;
                    if (g_vmm.pVM) break;
                }
            }
            if (g_vmm.pVM) break;
            scan += mbi.RegionSize;
            if ((uint64_t)scan >= (uint64_t)si.lpMaximumApplicationAddress) break;
        }
        if (!g_vmm.pVM)
            LOG("[vmm] PVM не найден (%llu кандидатов)", (unsigned long long)candidates_checked);
    }

    if (!g_vmm.pVM) {
        LOG("[vmm] PVM не найден сканом — пробуем CPU-подход (GetCpuById от любого валидного)");
        // Альтернатива: перебор CPU ID через GetCpuById с базой из .data
        // (заглушка: если не нашли pVM — пробуем перебрать возможные значения)
        return false;
    }

    // CR3
    if (g_vmm.pVCpu && g_vmm.GetGuestCR3) {
        g_vmm.cr3 = g_vmm.GetGuestCR3(g_vmm.pVCpu) & ~0xFFFull;
        LOG("[vmm] CR3 = 0x%llX", (unsigned long long)g_vmm.cr3);
    }

    if (g_vmm.cr3) {
        LOG("[vmm] ГОТОВ: pVM=%p vcpu=%p CR3=0x%llX",
            g_vmm.pVM, g_vmm.pVCpu, (unsigned long long)g_vmm.cr3);
        return true;
    }
    return false;
}

} // namespace vmm
} // namespace so2
