// il2cpp_api.hpp — резолв и обёртки экспортов libil2cpp.so (вызовы через SysV-шим)
#pragma once
#include "core/elf.hpp"
#include "core/sysv_shim.hpp"
#include <string>
#include <vector>

namespace so2 {

// Минимальные managed-типы (layout стабильный для Unity 2021/2022 il2cpp x64)
struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct Il2CppType;
struct MethodInfo;
struct Il2CppReflectionType;
struct Il2CppException;
struct Il2CppString;
struct Il2CppArray;
struct FieldInfo;

class Il2CppApi {
public:
    bool init(const GuestModule& mod);

    bool ready() const { return f_domain_get != 0; }
    bool is_x64_native() const { return machine_x86_64; }

    // ---- базовое ----
    Il2CppDomain* domain_get();
    void           thread_attach(Il2CppDomain* domain);
    Il2CppAssembly** domain_get_assemblies(Il2CppDomain* d, size_t* count);
    Il2CppImage*   assembly_get_image(Il2CppAssembly* a);
    const char*    image_get_name(Il2CppImage* img);
    Il2CppClass*   class_from_name(Il2CppImage* img, const char* ns, const char* name);
    const char*    class_get_name(Il2CppClass* klass);
    const MethodInfo* class_get_method_from_name(Il2CppClass* klass, const char* name, int param_count);
    const Il2CppType* class_get_type(Il2CppClass* klass);
    Il2CppReflectionType* type_get_object(const Il2CppType* type);
    void*          runtime_invoke(const MethodInfo* m, void* obj, void** params, Il2CppException** exc);
    Il2CppString*  object_get_name(void* unity_object); // Object::get_name -> Il2CppString*
    FieldInfo*     class_get_field(Il2CppClass* k, const char* name);
    void           field_static_get_value(FieldInfo* f, void* out);

    // поиск образа по имени ("Assembly-CSharp.dll", "UnityEngine.CoreModule", ...)
    Il2CppImage* find_image(const char* name);

    // гостье: база libil2cpp
    uintptr_t base = 0;

private:
    bool machine_x86_64 = false;
    uintptr_t f_domain_get = 0, f_thread_attach = 0, f_domain_get_assemblies = 0,
              f_assembly_get_image = 0, f_image_get_name = 0, f_class_from_name = 0,
              f_class_get_name = 0, f_class_get_method_from_name = 0, f_class_get_type = 0,
              f_type_get_object = 0, f_runtime_invoke = 0, f_object_get_name = 0,
              f_class_get_field = 0, f_field_static_get_value = 0;
    std::vector<std::pair<std::string, Il2CppImage*>> image_cache;
};

extern Il2CppApi g_il2cpp;

// Прямой вызов статического гостевого метода по RVA (без runtime_invoke).
// Используется для _Injected-методов UnityEngine с указательными аргументами.
inline void* guest_static2(uintptr_t rva, void* a1, void* a2) {
    return sysv_call2((void*)(g_il2cpp.base + rva), a1, a2);
}
inline void* guest_static3(uintptr_t rva, void* a1, void* a2, void* a3) {
    return sysv_call3((void*)(g_il2cpp.base + rva), a1, a2, a3);
}
inline void* guest_static4(uintptr_t rva, void* a1, void* a2, void* a3, void* a4) {
    return sysv_call4((void*)(g_il2cpp.base + rva), a1, a2, a3, a4);
}
inline void* guest_static0(uintptr_t rva) {
    return sysv_call0((void*)(g_il2cpp.base + rva));
}
inline int32_t guest_static0_i32(uintptr_t rva) {
    return sysv_call0_i32((void*)(g_il2cpp.base + rva));
}
inline float guest_instance1_f(uintptr_t rva, void* this_ptr) {
    return sysv_call1_f((void*)(g_il2cpp.base + rva), this_ptr);
}
// Vector3-возврат из instance-метода (xmm0/xmm1 -> out)
inline void guest_instance_v3(uintptr_t rva, void* this_ptr, void* out16) {
    sysv_call1_v3((void*)(g_il2cpp.base + rva), this_ptr, out16);
}

} // namespace so2
