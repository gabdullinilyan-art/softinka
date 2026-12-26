// Injector/main.cpp — инжектор LoadLibraryA в BlueStacks 5 (HD-Player.exe), x64
// + живой стрим логов DLL после инжекта: хуки/трекер/сканы/ошибки прямо здесь.
// Запуск: so2_injector.exe [-p HD-Player.exe] [-d so2_cheat.dll] [-l] [--nolog] [--upgrade]
#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string>
#include <string.h>
#include <vector>
#include <conio.h>

#pragma comment(lib, "advapi32.lib")

// ---------- утилиты консоли ----------
static HANDLE g_con;
static WORD g_def_attr;

static void con_init() {
    g_con = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO bi;
    if (GetConsoleScreenBufferInfo(g_con, &bi)) g_def_attr = bi.wAttributes;
    else g_def_attr = 7;
}
static void con_color(WORD c) { SetConsoleTextAttribute(g_con, c); }
static void con_reset() { SetConsoleTextAttribute(g_con, g_def_attr); }

enum { C_ERR = 12, C_OK = 10, C_INFO = 11, C_WARN = 14, C_DIM = 8 };

static bool contains_any(const char* s, const char** keys, size_t n) {
    for (size_t i = 0; i < n; i++) if (strstr(s, keys[i])) return true;
    return false;
}

// печатает строку лога с подсветкой по содержимому
static void print_logline(const char* tag, const char* line) {
    static const char* err_keys[] = { "EXCEPTION", "fail", "FAIL", "НЕ найден", "ошибка", "не инициализирован" };
    static const char* ok_keys[] = { "захвачен", "захучен", "OK", "запущен", "НАЙДЕН", "НАЙДЕН:", "init OK", "готов" };
    static const char* warn_keys[] = { "не найден", "ждём", "падение", "отключ" };
    if (contains_any(line, err_keys, 7)) con_color(C_ERR);
    else if (contains_any(line, ok_keys, 8)) con_color(C_OK);
    else if (contains_any(line, warn_keys, 4)) con_color(C_WARN);
    else con_color(C_DIM);
    printf("[%s] ", tag);
    con_reset();
    con_color(C_DIM);
    printf("%s\n", line);
    con_reset();
    fflush(stdout);
}

// ---------- стрим лог-файлов ----------
struct LogTail {
    std::string path;
    std::string tag;
    LARGE_INTEGER offset{};
    bool existed_once = false;
};

static bool tail_once(LogTail& t) {
    HANDLE f = CreateFileA(t.path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return true; // ещё нет файла — норм
    t.existed_once = true;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz)) { CloseHandle(f); return true; }
    if (sz.QuadPart < t.offset.QuadPart) t.offset.QuadPart = 0; // файл пересоздан
    if (sz.QuadPart > t.offset.QuadPart) {
        DWORD want = (DWORD)(sz.QuadPart - t.offset.QuadPart);
        static char buf[1 << 16];
        DWORD chunk = want > sizeof(buf) - 1 ? sizeof(buf) - 1 : want;
        SetFilePointerEx(f, t.offset, nullptr, FILE_BEGIN);
        DWORD got = 0;
        if (ReadFile(f, buf, chunk, &got, nullptr) && got > 0) {
            buf[got] = 0;
            // печатаем построчно, накапливая неполную последнюю строку
            char* start = buf;
            char* p = buf;
            while (*p) {
                if (*p == '\n') {
                    *p = 0;
                    char* eol = p > start && p[-1] == '\r' ? p - 1 : p;
                    *eol = 0;
                    if (*start) print_logline(t.tag.c_str(), start);
                    start = p + 1;
                }
                p++;
            }
            if (*start) print_logline(t.tag.c_str(), start); // хвост без \n
            t.offset.QuadPart += got;
        }
    }
    CloseHandle(f);
    return true;
}

static std::string logs_dir() {
    char appdata[MAX_PATH];
    if (!GetEnvironmentVariableA("APPDATA", appdata, MAX_PATH)) return ".";
    std::string d = std::string(appdata) + "\\SO2Cheat";
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

// стримим оба лога пока юзер не нажмёт ENTER
static void stream_logs_until_enter() {
    std::string dir = logs_dir();
    LogTail cheat{ dir + "\\cheat.log", "cheat" };
    LogTail boot{ dir + "\\boot.log", "boot" };
    con_color(C_INFO);
    printf("\n[i] Живой лог чита: boot.log + cheat.log (ENTER — выйти, логи продолжат писаться в файл)\n");
    con_reset();
    // сразу вычитываем хвост существующих файлов (последние ~40 строк нас не интересуют —
    // читаем только НОВОЕ после старта, чтобы не спамить историей)
    for (auto* t : { &cheat, &boot }) {
        HANDLE f = CreateFileA(t->path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(f, &sz)) t->offset = sz;
            CloseHandle(f);
        }
    }
    printf("[i] Ожидание событий...\n");
    while (true) {
        tail_once(cheat);
        tail_once(boot);
        for (int i = 0; i < 6; i++) {
            if (_kbhit()) {
                int c = _getch();
                if (c == '\r' || c == '\n' || c == 'q' || c == 27) {
                    printf("\n");
                    return;
                }
            }
            Sleep(50);
        }
    }
}

// ---------- базовые утилиты ----------
static void pause_exit(int code) {
    printf("\n[>] Нажми ENTER для выхода...");
    fflush(stdout);
    int c;
    while ((c = getchar()) != '\n' && c != EOF) {}
    exit(code);
}

static void enable_debug_privilege() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    LUID luid;
    if (LookupPrivilegeValueA(nullptr, "SeDebugPrivilege", &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    }
    CloseHandle(tok);
}

struct Proc { DWORD pid; std::string name; };

static std::vector<Proc> list_processes() {
    std::vector<Proc> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            char nm[MAX_PATH];
            size_t j = 0;
            for (; pe.szExeFile[j] && j < MAX_PATH - 1; j++) {
                wchar_t wc = pe.szExeFile[j];
                nm[j] = (wc >= 0 && wc < 128) ? (char)wc : '?';
            }
            nm[j] = 0;
            out.push_back({ pe.th32ProcessID, std::string(nm) });
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

static DWORD find_pid(const std::string& name) {
    for (auto& p : list_processes()) {
        if (_stricmp(p.name.c_str(), name.c_str()) == 0) return p.pid;
    }
    return 0;
}

static DWORD wait_for_pid(const std::string& name, DWORD timeout_ms) {
    DWORD start = GetTickCount();
    DWORD pid = find_pid(name);
    if (pid) return pid;
    printf("[*] Жду процесс %s ", name.c_str());
    while (GetTickCount() - start < timeout_ms) {
        printf(".");
        fflush(stdout);
        Sleep(1500);
        pid = find_pid(name);
        if (pid) { printf(" найден\n"); return pid; }
    }
    printf(" не дождались\n");
    return 0;
}

int main(int argc, char** argv) {
    con_init();
    SetConsoleOutputCP(65001);
    con_color(C_INFO);
    printf("=== SO2 cheat injector :: BlueStacks 5 x64 (HD-Player.exe) ===\n\n");
    con_reset();

    std::string proc_name = "HD-Player.exe";
    std::string dll_path;
    bool list_only = false;
    bool stream = true;
    bool upgrade = false;
    bool safe_profile = false;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? argv[++i] : ""; };
        if (a == "-p") proc_name = next();
        else if (a == "-d") dll_path = next();
        else if (a == "-l") list_only = true;
        else if (a == "--nolog") stream = false;
        else if (a == "--upgrade") upgrade = true;
        else if (a == "--safe") safe_profile = true;
        else if (a == "-h" || a == "--help") {
            printf("usage: so2_injector [-p process.exe] [-d cheat.dll] [-l] [--nolog] [--upgrade]\n"
                   "  -p  имя процесса (по умолчанию HD-Player.exe)\n"
                   "  -d  путь до DLL (по умолчанию so2_cheat.dll рядом с exe)\n"
                   "  -l  список процессов\n"
                   "  --nolog  не стримить лог после инжекта\n"
                   "  --upgrade  заменить загруженную версию через подтверждение поколения\n");
            pause_exit(0);
        }
    }

    if (list_only) {
        for (auto& p : list_processes()) printf("%6lu  %s\n", p.pid, p.name.c_str());
        pause_exit(0);
    }

    if (dll_path.empty()) {
        char buf[MAX_PATH];
        GetModuleFileNameA(nullptr, buf, MAX_PATH);
        std::string d = buf;
        auto s = d.find_last_of("\\/");
        dll_path = (s == std::string::npos ? "." : d.substr(0, s)) + "\\so2_cheat.dll";
    }
    char full[MAX_PATH];
    if (!GetFullPathNameA(dll_path.c_str(), MAX_PATH, full, nullptr)) {
        con_color(C_ERR);
        printf("[-] Неверный путь DLL: %s\n", dll_path.c_str());
        con_reset();
        pause_exit(1);
    }
    printf("[*] DLL: %s\n", full);
    HANDLE f = CreateFileA(full, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        con_color(C_ERR);
        printf("[-] DLL не найдена! Положи so2_cheat.dll рядом с so2_injector.exe\n"
               "    (или укажи путь: so2_injector.exe -d C:\\path\\so2_cheat.dll)\n");
        con_reset();
        pause_exit(1);
    }
    CloseHandle(f);

    printf("[*] Ищу процесс %s...\n", proc_name.c_str());
    DWORD pid = wait_for_pid(proc_name, 60000);
    if (!pid) {
        con_color(C_ERR);
        printf("[-] Процесс %s не найден за 60 сек. Запусти BlueStacks 5 (x64) и попробуй снова.\n"
               "    Мультиинстанс? Смотри имя через: so2_injector.exe -l\n",
               proc_name.c_str());
        con_reset();
        pause_exit(1);
    }
    con_color(C_OK);
    printf("[+] %s pid=%lu\n", proc_name.c_str(), pid);
    con_reset();

    // защита от двойной загрузки: два хука wglSwapBuffers поверх друг друга = краш игры
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
        if (snap != INVALID_HANDLE_VALUE) {
            MODULEENTRY32W me{};
            me.dwSize = sizeof(me);
            std::string loaded;
            bool requested_loaded = false;
            const char* requested = strrchr(full, '\\');
            requested = requested ? requested + 1 : full;
            if (Module32FirstW(snap, &me)) {
                do {
                    char nm[MAX_PATH];
                    size_t j = 0;
                    for (; me.szModule[j] && j < MAX_PATH - 1; j++) {
                        wchar_t wc = me.szModule[j];
                        nm[j] = (wc >= 0 && wc < 128) ? (char)wc : '?';
                    }
                    nm[j] = 0;
                    if (_strnicmp(nm, "so2_cheat", 9) == 0) {
                        if (loaded.empty()) loaded = nm;
                        if (_stricmp(nm, requested) == 0) requested_loaded = true;
                    }
                } while (Module32NextW(snap, &me));
            }
            CloseHandle(snap);
            if (!loaded.empty()) {
                HANDLE generation = upgrade ? OpenFileMappingA(FILE_MAP_READ, FALSE, "LocalSO2CheatGen") : nullptr;
                if (!upgrade || requested_loaded || !generation) {
                    if (generation) CloseHandle(generation);
                    con_color(C_ERR);
                    printf("[-] Чит УЖЕ загружен в этом процессе (%s)!\n"
                           "    Двойной инжект = два хука рендера = краш игры.\n"
                           "    Для замены версии нужен --upgrade и активное подтверждение поколения.\n",
                           loaded.c_str());
                    con_reset();
                    if (stream) { con_color(C_INFO); printf("[i] Показываю лог уже загруженного чита:\n"); con_reset(); stream_logs_until_enter(); }
                    pause_exit(2);
                }
                CloseHandle(generation);
                printf("[i] Замена %s -> %s; новая DLL дождётся отключения старых хуков.\n",loaded.c_str(),requested);
            }
        }
    }

    enable_debug_privilege();
    printf("[*] Открываю процесс...\n");
    HANDLE hp = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                            PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                            FALSE, pid);
    if (!hp) {
        DWORD e = GetLastError();
        con_color(C_ERR);
        if (e == 5)
            printf("[-] Отказано в доступе (5): запусти инжектор ОТ АДМИНИСТРАТОРА\n");
        else if (e == 87)
            printf("[-] Неверный параметр (87): вероятно БИТНОСТЬ не совпала.\n"
                   "    Нужен x64 инжектор + x64-инстанс BlueStacks.\n");
        else
            printf("[-] OpenProcess: ошибка %lu\n", e);
        con_reset();
        pause_exit(1);
    }

    printf("[*] Выделяю память под путь...\n");
    SIZE_T size = strlen(full) + 1;
    void* remote = VirtualAllocEx(hp, nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) {
        con_color(C_ERR);
        printf("[-] VirtualAllocEx: %lu\n", GetLastError());
        con_reset();
        CloseHandle(hp);
        pause_exit(1);
    }
    printf("[*] Пишу путь DLL: %s\n", full);
    if (!WriteProcessMemory(hp, remote, full, size, nullptr)) {
        con_color(C_ERR);
        printf("[-] WriteProcessMemory: %lu\n", GetLastError());
        con_reset();
        VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
        CloseHandle(hp);
        pause_exit(1);
    }
    {
        char dir[MAX_PATH] = {}, marker[MAX_PATH] = {};
        if (!SHGetSpecialFolderPathA(nullptr, dir, CSIDL_APPDATA, FALSE)) {
            con_color(C_ERR);
            printf("[-] Failed to resolve APPDATA for the launch profile\n");
            con_reset();
            VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
            CloseHandle(hp);
            pause_exit(1);
        }
        std::string folder = std::string(dir) + "\\SO2Cheat";
        if (!CreateDirectoryA(folder.c_str(), nullptr)) {
            const DWORD error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS) {
                con_color(C_ERR);
                printf("[-] Failed to create profile directory: %lu\n", error);
                con_reset();
                VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
                CloseHandle(hp);
                pause_exit(1);
            }
        }
        wsprintfA(marker, "%s\\SO2Cheat\\safe.flag", dir);
        if (safe_profile) {
            HANDLE flag = CreateFileA(marker, GENERIC_WRITE, FILE_SHARE_READ,
                                      nullptr, CREATE_ALWAYS, 0, nullptr);
            if (flag == INVALID_HANDLE_VALUE) {
                con_color(C_ERR);
                printf("[-] Failed to enable safe profile: %lu\n", GetLastError());
                con_reset();
                VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
                CloseHandle(hp);
                pause_exit(1);
            }
            CloseHandle(flag);
            printf("[i] safe profile: guest writes and ARM helper disabled\n");
        } else {
            if (!DeleteFileA(marker)) {
                const DWORD error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND) {
                    con_color(C_ERR);
                    printf("[-] Failed to disable safe profile: %lu\n", error);
                    con_reset();
                    VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
                    CloseHandle(hp);
                    pause_exit(1);
                }
            }
            printf("[i] full profile: safe marker cleared\n");
        }
    }
    printf("[*] CreateRemoteThread -> LoadLibraryA...\n");
    HANDLE th = CreateRemoteThread(hp, nullptr, 0,
                                   (LPTHREAD_START_ROUTINE)LoadLibraryA, remote, 0, nullptr);
    if (!th) {
        con_color(C_ERR);
        printf("[-] CreateRemoteThread: %lu\n", GetLastError());
        con_reset();
        VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
        CloseHandle(hp);
        pause_exit(1);
    }
    WaitForSingleObject(th, 15000);
    DWORD hmod = 0;
    GetExitCodeThread(th, &hmod);
    CloseHandle(th);
    VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
    CloseHandle(hp);

    if (hmod) {
        con_color(C_OK);
        printf("[+] ИНЖЕКТ ОК! DLL base = 0x%lX\n", hmod);
        con_reset();
        printf("[i] Меню в игре: INSERT\n");
        printf("[i] Лог-файлы: %%APPDATA%%\\SO2Cheat\\cheat.log и boot.log\n");
        printf("[i] Антивирус может блокировать инжект — добавь папку в исключения\n");
        if (stream) stream_logs_until_enter();
        pause_exit(0);
    }
    con_color(C_ERR);
    printf("[-] LoadLibraryA вернула NULL. Причины:\n"
           "    - битность не совпала (нужен x64 BlueStacks + x64 DLL)\n"
           "    - антивирус заблокировал DLL (добавь в исключения и проверь файл)\n"
           "    - DLL повреждена при передаче\n");
    con_reset();
    pause_exit(1);
}
