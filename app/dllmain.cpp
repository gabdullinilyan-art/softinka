// dllmain.cpp — точка входа DLL, инициализация пайплайна
#include "core/common.hpp"
#include <shlobj.h>
#include "core/scanner.hpp"
#include "core/il2cpp_api.hpp"
#include "game/game_data.hpp"
#include "game/entity_tracker.hpp"
#include "game/guest_bridge.hpp"
#include "features/aim/silent_bridge.hpp"
#include "visuals/visibility/visibility_bridge.hpp"
#include "mics/cosmetics/skin_bridge.hpp"
#include "mics/cosmetics/glove_bridge.hpp"
#include "mics/feedback/damage_bridge.hpp"
#include "game/pool_scan.hpp"
#include "game/hp_array.hpp"
#include "game/world_finder.hpp"
#include "core/memory/bstk_vmm.hpp"
#include "game/nerest_engine.hpp"
#include "mics/feedback/hit_hooks.hpp"
#include "mics/feedback/feedback_bridge.hpp"
#include "features/features.hpp"
#include "mics/assets/asset_bundles.hpp"
#include "mics/cosmetics/local_model.hpp"
#include "mics/cosmetics/knife_bundle.hpp"
#include "mics/feedback/hit_feedback.hpp"
#include "visuals/render/renderer.hpp"
#include "MinHook.h"

using namespace so2;

// Safe profile: no guest writes, no ARM helper, no bridge listener.  Set
// SO2_SAFE=1 in the environment of the injected process (the injector
// forwards it) for read-only ESP/radar runs.
static bool so2_safe_mode() {
    static const bool safe = [] {
        char value[8] = {};
        if (GetEnvironmentVariableA("SO2_SAFE", value, sizeof(value)) > 0 &&
            value[0] == '1')
            return true;
        /* Chams and recoil compensation run entirely in the host process:
         * renderer hooks in HD-Player and SendInput.  They are safe to keep
         * enabled in this profile. */
        // The injector cannot set a remote environment block portably, so it
        // drops this marker before LoadLibrary.  Absence means full profile.
        char path[MAX_PATH] = {};
        char dir[MAX_PATH] = {};
        if (!SHGetSpecialFolderPathA(nullptr, dir, CSIDL_APPDATA, FALSE))
            return false;
        wsprintfA(path, "%s\\SO2Cheat\\safe.flag", dir);
        return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
    }();
    return safe;
}

// Сырой Win32-лог до какого-либо CRT: маркер «инициализационный поток жив».
// Если процесс умрёт до первой строки cheat.log — этот файл покажет, докуда дошли.
static void raw_log(const char* s) {
    char dir[MAX_PATH] = {}, path[MAX_PATH] = {};
    if (!SHGetSpecialFolderPathA(nullptr, dir, CSIDL_APPDATA, FALSE)) return;
    lstrcatA(dir, "\\SO2Cheat");
    CreateDirectoryA(dir, nullptr);
    lstrcatA(path, dir);
    lstrcatA(path, "\\boot.log");
    HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(f, s, (DWORD)lstrlenA(s), &w, nullptr);
    CloseHandle(f);
}


// ---- краш-детектор: последнее, что упало, пишем в boot.log ----
static HMODULE g_self_base = nullptr;
static void mod_name(HMODULE m, char* out, int cch) {
    out[0] = '?'; out[1] = 0;
    if (m) GetModuleFileNameA(m, out, cch);
}
static LONG WINAPI crash_handler(EXCEPTION_POINTERS* ep) {
    static volatile LONG in_here = 0;
    if (_InterlockedIncrement(&in_here) != 1) {   // повторный вход = рекурсия
        _InterlockedDecrement(&in_here);           // краша — тихо выходим
        return EXCEPTION_CONTINUE_SEARCH;
    }
    char b[512];
    void* ea = ep->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)ea, &m);
    char mn[MAX_PATH] = "?";
    mod_name(m, mn, MAX_PATH);
    const char* base = mn;
    for (const char* p = mn; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
    unsigned long long rva = m ? (unsigned long long)ea - (unsigned long long)m : 0;
    unsigned long lo = (unsigned long)(rva & 0xFFFFFFFFull);
    wsprintfA(b, "[CRASH] code=%08lX addr=%p mod=%s rva=0x%lX\r\n",
              ep->ExceptionRecord->ExceptionCode, ea, base, lo);
    raw_log(b);
    // стек вызовов (24 кадра): module!+rva каждой-retaddr
    void* st[24] = {};
    USHORT n = CaptureStackBackTrace(0, 24, st, nullptr);
    for (USHORT i = 0; i < n; i++) {
        HMODULE fm = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)st[i], &fm);
        char fn[MAX_PATH] = "?";
        mod_name(fm, fn, MAX_PATH);
        const char* fb = fn;
        for (const char* p = fn; *p; p++) if (*p == '\\' || *p == '/') fb = p + 1;
        unsigned long fro = fm ? (unsigned long)((unsigned long long)st[i] - (unsigned long long)fm) : 0;
        wsprintfA(b, "  #%02u %s+0x%lX\r\n", (unsigned)i, fb, fro);
        raw_log(b);
    }
    _InterlockedDecrement(&in_here);
    return EXCEPTION_CONTINUE_SEARCH;
}

static int init_core() {
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&init_core, &g_self_base);
    SetUnhandledExceptionFilter(crash_handler);
    raw_log("[v3] pre-gen\r\n");
    if (!so2::nerest::gen_publish_and_wait()) {
        raw_log("[init] previous DLL did not restore its state; load cancelled\r\n");
        return 1;
    }
    raw_log("[v3] post-gen\r\n");
    log_open();
    LOG("[dll] загружен в pid=%lu", GetCurrentProcessId());
    g_cfg.load();
    if (!so2_safe_mode() && !start_auto_fire_watchdog())
        LOG("[dll] auto fire watchdog unavailable; synthetic fire disabled");
    // User-requested render and packet features retain their saved state.
    // Each worker still checks its own live game/guest readiness before use.
    // Keep the third-person camera patch off until explicitly requested.
    g_cfg.third_person = false;
    g_cfg.bunnyhop_enabled = false;
    // The guest applies packet angles only after one stationary second.
    // Preserve the user's saved toggle across host upgrades.
    nerest::g_engine.set_third_person(false);
    if (g_cfg.local_nick[0])
        so2::nerest::g_engine.set_local_nick(g_cfg.local_nick);

    MH_STATUS mh = MH_Initialize();
    if (mh != MH_OK && mh != MH_ERROR_ALREADY_INITIALIZED) {
        LOG("[dll] MH_Initialize fail (%d)", (int)mh);
        return 1;
    }

    // 1) ХУКИ И ТРЕКЕР СРАЗУ — рендер/меню не должны ждать libil2cpp
    raw_log("[v3] hooks stage\r\n");
    bool hooked = install_gl_hook();
    if (!hooked) {
        Sleep(3000); // даём процессу завести DX-свопчейн
        hooked = install_dxgi_hook();
        if (!hooked) {
            // ещё одна попытка GL позже (opengl32 может догрузиться)
            for (int i = 0; i < 10 && !install_gl_hook(); i++) Sleep(2000);
        }
    }
    // Параллельный DX-хук УБРАН: Present-патч на живом свопчейне — тот же
    // риск fastfall, что и буферные хуки; GL-путь подтверждён рабочим
    raw_log("[v3] post-hooks\r\n");
    nerest::start_generation_watch();
    g_tracker.start();     // пассивный API; позиции Nerest, VP ищет renderer
    // gb::start();       // мост к гостевому агенту — не используется
    // g_poolscan.start();
    // g_hparray.start();
    if (!so2_safe_mode()) {
        so2::silent_bridge::start();
        so2::visibility_bridge::start();
        so2::damage_bridge::start();
        so2::feedback_bridge::start();
        so2::hit_feedback::start();
        so2::asset_bundles::start();
        so2::local_model::start();
        so2::knife_bundle::start();
    }
    else LOG("[dll] SAFE: bridge/ARM helper disabled");
    // v32: Nerest-движок — BstkVMM → CR3 → ядро → игра → игроки
    CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        for (int i = 0; i < 120; i++) {   // до 2 минут ожидания BstkVMM
            Sleep(1000);
            if (nerest::g_engine.init()) {
                LOG("[dll] NEREST ENGINE: ГОТОВ");
                break;
            }
        }
        return 0;
    }, nullptr, 0, nullptr);
    if (vmm::init()) {
        if (so2_safe_mode())
            LOG("[dll] SAFE: guest memory writes disabled (read-only)");
        LOG("[dll] vmm: ГОСТЕВОЙ ДОСТУП ГОТОВ%s",
            so2_safe_mode() ? " (read-only)" : "");
    }

    // 2) libil2cpp — фоновое ожидание (гость грузится после старта Android).
    // Сейчас нужен только для диагностики; сущности читает дифф-трекер.
    GuestModule il;
    for (int i = 0; i < 900; i++) {   // до 30 минут: инжект возможен до старта игры
        il = find_libil2cpp();
        if (il.valid) break;
        if (i == 0 || (i + 1) % 50 == 0)
            LOG("[dll] скан #%d: libil2cpp не найден (запусти Standoff 2 в эмуляторе), ждём...", i + 1);
        Sleep(2000);
        page_cache_flush();
    }
    if (!il.valid) {
        LOG("[dll] libil2cpp.so НЕ найден за 30 минут — это HD-Player с игрой?");
        return 1;
    }
    LOG("[dll] libil2cpp: base=0x%llx size=%lluM machine=0x%x symbols=%d",
        (unsigned long long)il.base, (unsigned long long)(il.mem_size >> 20),
        il.machine, (int)il.has_symbols);
    if (!g_il2cpp.init(il)) {
        LOG("[dll] il2cpp API не инициализирован (data-only режим)");
    }
    // хуки попаданий/трейсеров — прямые детуры на guest x64-код (только native)
    if (g_il2cpp.is_x64_native()) {
        if (hits::install())
            LOG("[dll] hit-hooks: ghiz=%d actn=%d suij=%d",
                (int)hits::hooked_ghiz(), (int)hits::hooked_actn(), (int)hits::hooked_suij());
        else
            LOG("[dll] hit-hooks: установка не удалась");
    } else {
        LOG("[dll] hit-hooks: пропуск (не native x64)");
    }

    // 3) мир-файндер ОТКЛЮЧЁН: рантайм тегированный (не-ил2cpp раскладка),
    // цепочка njh→gat→gzx даёт ложноположительные хост-структуры.
    // Единственный надёжный источник — дифф-трекер.

    // 4) ждём классы игры (грузятся со стартом приложения)
    for (int i = 0; i < 150 && !g_game.init(); i++) {
        Sleep(2000);
        page_cache_flush();
    }
    LOG("[dll] game ready=%d", (int)g_game.ready());
    return 0;
}

#ifdef _MSC_VER
static DWORD g_exc_code = 0;
static void* g_exc_addr = nullptr;
static int exc_filter(EXCEPTION_POINTERS* ep) {
    g_exc_code = ep->ExceptionRecord->ExceptionCode;
    g_exc_addr = ep->ExceptionRecord->ExceptionAddress;
    return EXCEPTION_EXECUTE_HANDLER;
}
static int init_core_seh() {
    __try {
        return init_core();
    } __except (exc_filter(GetExceptionInformation())) {
        log_open();
        LOG("[dll] INIT EXCEPTION code=0x%08lX addr=%p — инициализация прервана, процесс жив",
            (unsigned long)g_exc_code, g_exc_addr);
        raw_log("[v3] INIT EXCEPTION\r\n");
        return 1;
    }
}
#else
static int init_core_seh() { return init_core(); }
#endif

static DWORD WINAPI init_thread(LPVOID) {
    raw_log("[v3] init thread start\r\n");
    int rc = init_core_seh();
    // Ошибка до первого кадра не должна оставлять поколение без watcher/ack.
    nerest::start_generation_watch();
    raw_log(rc == 0 ? "[v3] init done\r\n" : "[v3] init stopped\r\n");
    return (DWORD)rc;
}

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hMod);
        CreateThread(nullptr, 0, init_thread, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH && reserved) {
        release_auto_fire_on_process_exit();
    }
    return TRUE;
}
