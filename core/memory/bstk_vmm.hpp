#pragma once
// bstk_vmm.hpp — прямой доступ к памяти гостя через BstkVMM.dll (VirtualBox VMM)
// Даёт: guest CR3 → 4-уровневый page walk → PGMR3PhysGCPhys2CCPtrReadOnlyExternal
// = чтение любого гостевого VA как host-памяти, нулевой копией.
#include <cstdint>
#include <windows.h>

namespace so2 {
namespace vmm {

// Типы экспортов BstkVMM.dll (VirtualBox VMM API)
typedef void* (*FN_VMMGetCpuById)(void* pVM, uint32_t cpuId);
typedef uint64_t (*FN_CPUMGetGuestCR3)(void* pVCpu);
typedef int (*FN_CPUMQueryGuestMsr)(void* pVCpu, uint32_t msr, uint64_t* value);
typedef void* (*FN_VMR3GetVM)(void* uvm);
typedef int (*FN_VMR3GetState)(void* pVM);
typedef int (*FN_PGMR3PhysReadExternal)(void* pVM, uint64_t GCPhys, void* pvDst, size_t cb, uint32_t flags);
typedef int (*FN_PGMR3PhysWriteExternal)(void* pVM, uint64_t GCPhys, const void* pvSrc, size_t cb, uint32_t flags);
typedef int (*FN_PGMR3PhysGCPhys2CCPtrReadOnlyExternal)(void* pVM, uint64_t GCPhys, void** ppv, void** ppLock);
typedef void (*FN_PGMPhysReleasePageMappingLock)(void* pVM, void* pLock);

struct VMMCtx {
    HMODULE mod = nullptr;
    void* pVM = nullptr;
    void* pVCpu = nullptr;
    uint64_t cr3 = 0;

    FN_VMMGetCpuById GetCpuById = nullptr;
    FN_CPUMGetGuestCR3 GetGuestCR3 = nullptr;
    FN_CPUMQueryGuestMsr QueryGuestMsr = nullptr;
    FN_VMR3GetVM GetVM = nullptr;
    FN_VMR3GetState GetState = nullptr;
    FN_PGMR3PhysReadExternal PhysRead = nullptr;
    FN_PGMR3PhysWriteExternal PhysWrite = nullptr;   // no-recoil код-патч
    FN_PGMR3PhysGCPhys2CCPtrReadOnlyExternal GCPhys2CCPtrRO = nullptr;
    FN_PGMPhysReleasePageMappingLock ReleaseLock = nullptr;

    bool ready() const { return mod && pVM && pVCpu && cr3; }
};

extern VMMCtx g_vmm;

// Инициализация: находим BstkVMM.dll, резолвим экспорты, находим pVM/pVCpu
bool init();
// Чтение гостевого VA (4-уровневый walk через CR3 → физ → хост)
bool read_guest(uint64_t guest_va, void* out, uint32_t len);
// Быстрое чтение: маппинг страницы через GCPhys2CCPtr (нулевой копией)
bool read_guest_fast(uint64_t guest_va, void* out, uint32_t len);
// Трансляция VA → PA (без чтения)
uint64_t guest_va_to_pa(uint64_t va);

} // namespace vmm
} // namespace so2
