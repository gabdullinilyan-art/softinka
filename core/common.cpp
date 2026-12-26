#include "core/common.hpp"
#include <cstdarg>
#include <shlobj.h>
#include <unordered_map>

namespace so2 {

static FILE* g_log = nullptr;
static std::mutex g_log_mtx;
static char g_log_dir[MAX_PATH] = {};
static char g_log_path[MAX_PATH] = {};
static long long g_log_bytes = 0;
static uint64_t g_last_log_flush_ms = 0;
constexpr long long kLogLimitBytes = 16LL * 1024 * 1024;

static void open_log_locked(const char* mode) {
    g_log = fopen(g_log_path, mode);
    g_log_bytes = 0;
    if (g_log && _fseeki64(g_log, 0, SEEK_END) == 0) {
        const auto size = _ftelli64(g_log);
        if (size > 0) g_log_bytes = size;
    }
}

// Keep the oversized legacy log as a uniquely named archive. Subsequent
// rotations retain one 16 MiB predecessor alongside the active 16 MiB file.
static void rotate_log_locked(bool legacy_archive) {
    if (!g_log) return;
    fflush(g_log);
    fclose(g_log);
    g_log = nullptr;
    char previous_path[MAX_PATH] = {};
    strcpy_s(previous_path, g_log_path);
    char backup[MAX_PATH] = {};
    DWORD flags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;
    if (legacy_archive) {
        SYSTEMTIME time{};
        GetSystemTime(&time);
        sprintf_s(backup, "%s\\cheat-history-%04u%02u%02u-%02u%02u%02u-%lu-%llu.log",
            g_log_dir, time.wYear, time.wMonth, time.wDay,
            time.wHour, time.wMinute, time.wSecond, GetCurrentProcessId(),
            static_cast<unsigned long long>(GetTickCount64()));
        flags = MOVEFILE_WRITE_THROUGH;
    } else {
        sprintf_s(backup, "%s.1", g_log_path);
    }
    if (MoveFileExA(g_log_path, backup, flags)) {
        strcpy_s(previous_path, backup);
        open_log_locked("w+b");
    } else {
        // An external reader may hold the old pathname without delete sharing.
        // Leave it untouched and start a separate bounded log for this run.
        sprintf_s(g_log_path, "%s\\cheat-%lu-%llu.log", g_log_dir,
            GetCurrentProcessId(), static_cast<unsigned long long>(GetTickCount64()));
        open_log_locked("w+b");
    }
    if (g_log) {
        fprintf(g_log, "==== previous log retained: %s ====\n", previous_path);
        g_log_bytes = _ftelli64(g_log);
        fflush(g_log);
    }
    g_last_log_flush_ms = GetTickCount64();
}

void log_open() {
    std::lock_guard<std::mutex> lk(g_log_mtx);
    if (g_log) return;
    SHGetSpecialFolderPathA(nullptr, g_log_dir, CSIDL_APPDATA, FALSE);
    strcat_s(g_log_dir, "\\SO2Cheat");
    CreateDirectoryA(g_log_dir, nullptr);
    sprintf_s(g_log_path, "%s\\cheat.log", g_log_dir);
    open_log_locked("a+b");
    if (g_log) {
        if (g_log_bytes > kLogLimitBytes) rotate_log_locked(true);
        if (!g_log) return;
        static constexpr char header[] = "==== session start ====\n";
        g_log_bytes += fwrite(header, 1, sizeof(header) - 1, g_log);
        fflush(g_log);
        g_last_log_flush_ms = GetTickCount64();
    }
}

void log_write(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_log_mtx);
    if (!g_log) return;
    va_list ap; va_start(ap, fmt);
    const int written = vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    if (written > 0) g_log_bytes += written;
    ++g_log_bytes;
    const uint64_t now = GetTickCount64();
    if (now - g_last_log_flush_ms >= 1000 || g_log_bytes > kLogLimitBytes) {
        fflush(g_log);
        g_last_log_flush_ms = now;
        if (g_log_bytes > kLogLimitBytes) rotate_log_locked(false);
    }
}

std::string config_dir() {
    char dir[MAX_PATH] = {};
    SHGetSpecialFolderPathA(nullptr, dir, CSIDL_APPDATA, FALSE);
    strcat_s(dir, "\\SO2Cheat");
    CreateDirectoryA(dir, nullptr);
    return dir;
}
std::string config_path() { return config_dir() + "\\config.ini"; }

// ---- страничный кэш читаемости (ключ = базовая страница, O(1) поиск) ----
static std::unordered_map<uintptr_t, bool> g_pages;
static std::mutex g_page_mtx;

// сброс кэша страниц (аллокации гостя меняют карту памяти)
void page_cache_flush() {
    std::lock_guard<std::mutex> lk(g_page_mtx);
    g_pages.clear();
}

static bool page_ok(uintptr_t page) {
    auto it = g_pages.find(page);
    return it != g_pages.end() && it->second;
}

bool ptr_readable(const void* p, size_t size) {
    if (!p) return false;
    uintptr_t a = (uintptr_t)p;
    if (a < 0x10000 || a + size > 0x7FFFFFFFFFFFULL) return false;
    uintptr_t p1 = a >> 12, p2 = (a + size - 1) >> 12;
    {
        std::lock_guard<std::mutex> lk(g_page_mtx);
        if (g_pages.count(p1) && (p1 == p2 || g_pages.count(p2)))
            return page_ok(p1) && (p1 == p2 || page_ok(p2));
    }
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void*)(a & ~0xFFFULL), &mbi, sizeof(mbi))) return false;
    bool ok = false;
    if (mbi.State == MEM_COMMIT) {
        DWORD prot = mbi.Protect & 0xFF;
        ok = (prot == PAGE_READONLY || prot == PAGE_READWRITE ||
              prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READ ||
              prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
        if (mbi.Protect & PAGE_GUARD) ok = false;
    }
    {
        std::lock_guard<std::mutex> lk(g_page_mtx);
        // при переполнении НЕ чистим (иначе чищка на каждом вызове = решёт),
        // просто прекращаем кэшировать новые страницы
        if (g_pages.size() <= 400000) {
            // регион может накрывать несколько страниц
            uintptr_t start = (uintptr_t)mbi.BaseAddress >> 12;
            uintptr_t end = ((uintptr_t)mbi.BaseAddress + mbi.RegionSize - 1) >> 12;
            for (uintptr_t pg = start; pg <= end && pg - start < 4096; pg++)
                g_pages[pg] = ok;
        }
    }
    return ok;
}

void* safe_ptr(uintptr_t addr, size_t size) {
    return ptr_readable((void*)addr, size) ? (void*)addr : nullptr;
}

std::string il2cpp_string_to_utf8(uintptr_t str_obj) {
    if (!ptr_readable((void*)str_obj, 0x18)) return {};
    // Il2CppString: {klass, monitor, int32 length, wchar_t chars[]}
    int32_t len = *(int32_t*)(str_obj + 0x10);
    if (len < 0 || len > 4096) return {};
    if (!ptr_readable((void*)(str_obj + 0x14), (size_t)len * 2)) return {};
    const wchar_t* wc = (const wchar_t*)(str_obj + 0x14);
    std::string out;
    out.reserve(len);
    for (int i = 0; i < len; i++) {
        uint16_t c = wc[i];
        if (c < 0x80) out += (char)c;
        else { out += '?'; }
    }
    return out;
}

} // namespace so2
