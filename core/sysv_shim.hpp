// sysv_shim.hpp — мост Win64 (MS x64) -> SysV AMD64 для вызовов кода гостя.
//
// libil2cpp.so в BlueStacks 5 x64 собран NDK под android-x86_64 => SysV ABI:
// аргументы в rdi, rsi, rdx, rcx, r8, r9; наши функции DLL живут в Win64:
// rcx, rdx, r8, r9. Прямой вызов указателя на гостевую функцию из C
// положит аргументы не в те регистры. Шим ниже перекладывает регистры.
// Скалярные возвраты (rax / xmm0 для float) в обоих ABI совпадают.
#pragma once
#include <cstdint>

extern "C" {
void*   sysv_call0(const void* fn);                                        // f()
void*   sysv_call1(const void* fn, void* a1);                              // f(a1)
void*   sysv_call2(const void* fn, void* a1, void* a2);                    // f(a1,a2)
void*   sysv_call3(const void* fn, void* a1, void* a2, void* a3);          // f(a1,a2,a3)
void*   sysv_call4(const void* fn, void* a1, void* a2, void* a3, void* a4);// f(a1..a4)
int32_t sysv_call0_i32(const void* fn);                                    // int f()
float   sysv_call1_f(const void* fn, void* a1);                            // float f(a1) — instance 1-arg
float   sysv_call2_f(const void* fn, void* a1, void* a2);                  // float f(a1,a2)
// Vector3 f(this): SysV вернёт {x,y} в xmm0, {z} в xmm1 — shim складывает в out[2]
void    sysv_call1_v3(const void* fn, void* a1, void* out16); // out16 = uint64_t[2]
}
