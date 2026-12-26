#include "core/il2cpp_api.hpp"
#include "core/common.hpp"

namespace so2 {

Il2CppApi g_il2cpp;

bool Il2CppApi::init(const GuestModule& mod) {
    base = mod.base;
    machine_x86_64 = (mod.machine == 0x3E);

    f_domain_get             = elf_export(mod, "il2cpp_domain_get");
    f_thread_attach          = elf_export(mod, "il2cpp_thread_attach");
    f_domain_get_assemblies  = elf_export(mod, "il2cpp_domain_get_assemblies");
    f_assembly_get_image     = elf_export(mod, "il2cpp_assembly_get_image");
    f_image_get_name         = elf_export(mod, "il2cpp_image_get_name");
    f_class_from_name        = elf_export(mod, "il2cpp_class_from_name");
    f_class_get_name         = elf_export(mod, "il2cpp_class_get_name");
    f_class_get_method_from_name = elf_export(mod, "il2cpp_class_get_method_from_name");
    f_class_get_type         = elf_export(mod, "il2cpp_class_get_type");
    f_type_get_object        = elf_export(mod, "il2cpp_type_get_object");
    f_runtime_invoke         = elf_export(mod, "il2cpp_runtime_invoke");
    f_object_get_name        = base + 0x6805E28; // Object::get_name (RVA из дампа)
    f_class_get_field        = elf_export(mod, "il2cpp_class_get_field_from_name");
    f_field_static_get_value = elf_export(mod, "il2cpp_field_static_get_value");

    if (f_domain_get && f_class_from_name && f_runtime_invoke) {
        if (!machine_x86_64) {
            LOG("[il2cpp] ВНИМАНИЕ: ELF machine=0x%x (не x86_64). "
                "Игра под ARM-трансляцией AST — прямые вызовы невозможны.",
                mod.machine);
        }
        LOG("[il2cpp] base=0x%llx size=0x%llx native=%d",
            (unsigned long long)base, (unsigned long long)mod.mem_size, (int)machine_x86_64);
        return true;
    }

    // Data-only: протектор Axlebolt вычистил .dynsym/.dynstr из памяти
    // (или билд игры arm64 под трансляцией). База и RVA дампа валидны для
    // чтения полей; вызовы il2cpp_*/_Injected недоступны. Рендер-хук,
    // меню и просмотр памяти работают.
    f_domain_get = f_class_from_name = f_runtime_invoke = 0;
    LOG("[il2cpp] data-only режим: экспорты недоступны "
        "(base=0x%llx size=0x%llx machine=0x%x). Меню/рендер работают; "
        "вызовы il2cpp и ESP-сущности требуют нативного x86_64 билда игры.",
        (unsigned long long)base, (unsigned long long)mod.mem_size, mod.machine);
    return true;
}

Il2CppDomain* Il2CppApi::domain_get() {
    return (Il2CppDomain*)sysv_call0((void*)f_domain_get);
}

void Il2CppApi::thread_attach(Il2CppDomain* d) {
    if (f_thread_attach) sysv_call1((void*)f_thread_attach, d);
}

Il2CppAssembly** Il2CppApi::domain_get_assemblies(Il2CppDomain* d, size_t* count) {
    return (Il2CppAssembly**)sysv_call2((void*)f_domain_get_assemblies, d, count);
}

Il2CppImage* Il2CppApi::assembly_get_image(Il2CppAssembly* a) {
    return (Il2CppImage*)sysv_call1((void*)f_assembly_get_image, a);
}

const char* Il2CppApi::image_get_name(Il2CppImage* img) {
    return (const char*)sysv_call1((void*)f_image_get_name, img);
}

Il2CppClass* Il2CppApi::class_from_name(Il2CppImage* img, const char* ns, const char* name) {
    return (Il2CppClass*)sysv_call3((void*)f_class_from_name, img, (void*)ns, (void*)name);
}

const char* Il2CppApi::class_get_name(Il2CppClass* k) {
    return (const char*)sysv_call1((void*)f_class_get_name, k);
}

const MethodInfo* Il2CppApi::class_get_method_from_name(Il2CppClass* k, const char* name, int pc) {
    // сигнатура: (Il2CppClass*, const char*, int) -> 3 аргумента + int в rdx
    return (const MethodInfo*)sysv_call4((void*)f_class_get_method_from_name,
                                         k, (void*)name, (void*)(intptr_t)pc, nullptr);
}

const Il2CppType* Il2CppApi::class_get_type(Il2CppClass* k) {
    return (const Il2CppType*)sysv_call1((void*)f_class_get_type, k);
}

Il2CppReflectionType* Il2CppApi::type_get_object(const Il2CppType* t) {
    return (Il2CppReflectionType*)sysv_call1((void*)f_type_get_object, (void*)t);
}

void* Il2CppApi::runtime_invoke(const MethodInfo* m, void* obj, void** params, Il2CppException** exc) {
    return sysv_call4((void*)f_runtime_invoke, (void*)m, obj, params, exc);
}

FieldInfo* Il2CppApi::class_get_field(Il2CppClass* k, const char* name) {
    if (!f_class_get_field) return nullptr;
    return (FieldInfo*)sysv_call2((void*)f_class_get_field, k, (void*)name);
}

void Il2CppApi::field_static_get_value(FieldInfo* f, void* out) {
    if (!f_field_static_get_value || !f) return;
    sysv_call2((void*)f_field_static_get_value, f, out);
}

Il2CppString* Il2CppApi::object_get_name(void* unity_object) {
    // UnityEngine.Object::get_name — instance: rdi=this, rsi=mi(null ок для чтения)
    return (Il2CppString*)sysv_call2((void*)f_object_get_name, unity_object, nullptr);
}

Il2CppImage* Il2CppApi::find_image(const char* name) {
    for (auto& p : image_cache)
        if (p.first == name) return p.second;
    Il2CppDomain* d = domain_get();
    if (!d) return nullptr;
    size_t count = 0;
    Il2CppAssembly** asms = domain_get_assemblies(d, &count);
    if (!asms || !count) return nullptr;
    if (!ptr_readable(asms, count * sizeof(void*))) return nullptr;
    for (size_t i = 0; i < count; i++) {
        if (!ptr_readable(asms[i], 8)) continue;
        Il2CppImage* img = assembly_get_image(asms[i]);
        if (!img || !ptr_readable(img, 8)) continue;
        const char* in = image_get_name(img);
        if (!in || !ptr_readable(in, 4)) continue;
        // image_get_name возвращает "UnityEngine.CoreModule" (без .dll у core, у остальных с .dll?)
        std::string n(in, strnlen(in, 128));
        if (n == name || n + ".dll" == name) {
            image_cache.emplace_back(name, img);
            LOG("[il2cpp] image '%s' -> %p", name, (void*)img);
            return img;
        }
    }
    return nullptr;
}

} // namespace so2
