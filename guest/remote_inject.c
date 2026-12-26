/*
 * remote_inject.c - bounded x86_64 Android ptrace loader.
 *
 * Usage (root/debuggable target only):
 *   remote_injector <pid> /absolute/path/helper.so
 *
 * The loader attaches to one target, resolves target dlopen from the same
 * shared-object offset as the local process, locates a target-local
 * `syscall; ret` and INT3 byte, allocates one temporary RWX page with remote
 * mmap, writes the path and breakpoint return address, calls dlopen, unmaps
 * the scratch page, restores the complete register set, and detaches.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#include "manualmap/elf_map.h"
#include "assets/bundle_entry_profile.h"

#if !defined(__x86_64__)
#error "Build this injector for x86_64 Android"
#endif

#ifndef __WALL
#define __WALL 0x40000000
#endif
#ifndef SYS_mmap
#define SYS_mmap 9
#endif
#ifndef SYS_munmap
#define SYS_munmap 11
#endif
#ifndef SYS_mprotect
#define SYS_mprotect 10
#endif
#ifndef SYS_close
#define SYS_close 3
#endif
#ifndef SYS_openat
#define SYS_openat 257
#endif
#ifndef SYS_ptrace
#define SYS_ptrace 101
#endif
#ifndef SYS_wait4
#define SYS_wait4 61
#endif

#if defined(SYS_process_vm_readv)
#define HAVE_PROCESS_VM_READV 1
#elif defined(__NR_process_vm_readv)
#define SYS_process_vm_readv __NR_process_vm_readv
#define HAVE_PROCESS_VM_READV 1
#endif
#if defined(SYS_process_vm_writev)
#define HAVE_PROCESS_VM_WRITEV 1
#elif defined(__NR_process_vm_writev)
#define SYS_process_vm_writev __NR_process_vm_writev
#define HAVE_PROCESS_VM_WRITEV 1
#endif

#define REMOTE_PAGE_SIZE 0x4000u
#define REMOTE_PATH_OFFSET 0x100u
#define REMOTE_SYMBOL_OFFSET 0x800u
#define REMOTE_SHORTY_OFFSET 0x900u
#define REMOTE_TRAP_OFFSET 0x3000u
#define REMOTE_STACK_OFFSET (REMOTE_PAGE_SIZE - 8u)
#define REMOTE_PROT_R 0x1u
#define REMOTE_PROT_W 0x2u
#define REMOTE_PROT_X 0x4u
#define REMOTE_MAP_PRIVATE 0x02u
#define REMOTE_MAP_ANONYMOUS 0x20u
#define REMOTE_OPEN_CLOEXEC 0x80000u
#define REMOTE_RTLD_NOW 0x2u
#define REMOTE_ANDROID_DLEXT_USE_LIBRARY_FD UINT64_C(0x10)
#define MAX_MAP_PATH 512u
#define MAX_SCAN_CHUNK 0x10000u
static const char *install_symbol_name(void);
#define SILENT_INSTALL_SHORTY "JJJ"
#define SILENT_INSTALL_CHALLENGE UINT64_C(0x53494C454E544149)
#define SILENT_UFV_OWSV_RVA UINT64_C(0x9736EA8)
static int g_assets_mode;
static int g_remote_call_timed_out;

static const uint8_t k_silent_hook_signature[16] = {
    0xFE, 0x5F, 0xBD, 0xA9, 0xF6, 0x57, 0x01, 0xA9,
    0xF4, 0x4F, 0x02, 0xA9, 0xB6, 0x72, 0x01, 0xD0
};

typedef struct {
    uintptr_t start;
    uintptr_t end;
    uintptr_t offset;
    char perms[5];
    char path[MAX_MAP_PATH];
} map_record;

typedef struct {
    uintptr_t base;
    char path[MAX_MAP_PATH];
} module_record;

typedef struct {
    uint64_t flags;
    uint64_t reserved_addr;
    uint64_t reserved_size;
    int32_t relro_fd;
    int32_t library_fd;
    int64_t library_fd_offset;
    uint64_t library_namespace;
} remote_android_dlextinfo;

static int parse_map_line(const char *line, map_record *out) {
    unsigned long long start = 0;
    unsigned long long end = 0;
    unsigned long long offset = 0;
    char perms[5] = {0};
    char path[MAX_MAP_PATH] = {0};
    const int fields = sscanf(line, "%llx-%llx %4s %llx %*s %*u %511[^\n]",
                              &start, &end, perms, &offset, path);
    if (fields < 4 || end <= start || start < offset) return 0;
    memset(out, 0, sizeof(*out));
    out->start = (uintptr_t)start;
    out->end = (uintptr_t)end;
    out->offset = (uintptr_t)offset;
    memcpy(out->perms, perms, sizeof(perms));
    if (fields >= 5) {
        const char *name = path;
        while (*name == ' ') ++name;
        snprintf(out->path, sizeof(out->path), "%s", name);
    }
    return 1;
}

static int path_has(const char *path, const char *needle) {
    return path && needle && *needle && strstr(path, needle) != NULL;
}

static const char *basename_of(const char *path) {
    const char *slash = path ? strrchr(path, '/') : NULL;
    return slash ? slash + 1 : path;
}

static int find_module(pid_t pid, const char *needle, module_record *out) {
    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%ld/maps", (long)pid);
    FILE *maps = fopen(maps_path, "re");
    if (!maps) return 0;
    char line[1024];
    int found = 0;
    map_record fallback;
    memset(&fallback, 0, sizeof(fallback));
    while (fgets(line, sizeof(line), maps)) {
        map_record record;
        if (!parse_map_line(line, &record) || record.offset != 0 ||
            record.perms[0] != 'r' || !path_has(record.path, needle)) continue;
        if (!found) {
            fallback = record;
            found = 1;
        }
        if (record.perms[2] != 'x') continue;
        out->base = record.start - record.offset;
        snprintf(out->path, sizeof(out->path), "%s", record.path);
        fclose(maps);
        return 1;
    }
    fclose(maps);
    if (found) {
        out->base = fallback.start - fallback.offset;
        snprintf(out->path, sizeof(out->path), "%s", fallback.path);
    }
    return found;
}

static int find_module_by_basename(pid_t pid, const char *path, module_record *out) {
    return find_module(pid, basename_of(path), out);
}

static ssize_t remote_read_vm(pid_t pid, uintptr_t address, void *data, size_t size) {
#if HAVE_PROCESS_VM_READV
    struct iovec local = {data, size};
    struct iovec remote = {(void *)address, size};
    return (ssize_t)syscall(SYS_process_vm_readv, (long)pid, &local, 1UL,
                             &remote, 1UL, 0UL);
#else
    (void)pid; (void)address; (void)data; (void)size;
    errno = ENOSYS;
    return -1;
#endif
}

static ssize_t remote_write_vm(pid_t pid, uintptr_t address, const void *data, size_t size) {
#if HAVE_PROCESS_VM_WRITEV
    struct iovec local = {(void *)data, size};
    struct iovec remote = {(void *)address, size};
    return (ssize_t)syscall(SYS_process_vm_writev, (long)pid, &local, 1UL,
                             &remote, 1UL, 0UL);
#else
    (void)pid; (void)address; (void)data; (void)size;
    errno = ENOSYS;
    return -1;
#endif
}

static ssize_t remote_read(pid_t pid, int mem_fd, uintptr_t address,
                           void *data, size_t size) {
    const ssize_t got = remote_read_vm(pid, address, data, size);
    if (got == (ssize_t)size) return got;
    if (mem_fd < 0) return got;
    return pread(mem_fd, data, size, (off_t)address);
}

static ssize_t remote_write(pid_t pid, int mem_fd, uintptr_t address,
                            const void *data, size_t size) {
    const ssize_t sent = remote_write_vm(pid, address, data, size);
    if (sent == (ssize_t)size) return sent;
    if (mem_fd < 0) return sent;
    return pwrite(mem_fd, data, size, (off_t)address);
}

static uintptr_t find_silent_target(pid_t pid, int mem_fd) {
    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%ld/maps", (long)pid);
    FILE *maps = fopen(maps_path, "re");
    if (!maps) return 0;
    char line[1024];
    uintptr_t result = 0;
    while (fgets(line, sizeof(line), maps)) {
        map_record record;
        if (!parse_map_line(line, &record) || record.offset != 0 ||
            !path_has(record.path, "/libunity.so")) continue;
        const uintptr_t rva = g_assets_mode ? SO2_ASSET_TICK_RVA : SILENT_UFV_OWSV_RVA;
        const uint8_t *signature = g_assets_mode ? so2_asset_entry_signature : k_silent_hook_signature;
        if (record.start > UINTPTR_MAX - rva) continue;
        const uintptr_t target = record.start + rva;
        uint8_t bytes[sizeof(k_silent_hook_signature)];
        if (remote_read(pid, mem_fd, target, bytes, sizeof(bytes)) ==
                (ssize_t)sizeof(bytes) &&
            memcmp(bytes, signature, sizeof(bytes)) == 0) {
            result = target;
            break;
        }
    }
    fclose(maps);
    return result;
}

static uintptr_t find_syscall_ret(pid_t pid, int mem_fd, const char *module_path) {
    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%ld/maps", (long)pid);
    FILE *maps = fopen(maps_path, "re");
    if (!maps) return 0;
    uint8_t buffer[MAX_SCAN_CHUNK + 1u];
    char line[1024];
    uintptr_t result = 0;
    const char *module_name = basename_of(module_path);
    while (!result && fgets(line, sizeof(line), maps)) {
        map_record record;
        if (!parse_map_line(line, &record) || record.perms[0] != 'r' ||
            record.perms[2] != 'x' || !path_has(record.path, module_name)) continue;
        uintptr_t position = record.start;
        while (position < record.end && !result) {
            size_t want = (size_t)(record.end - position);
            if (want > MAX_SCAN_CHUNK) want = MAX_SCAN_CHUNK;
            const ssize_t got = remote_read(pid, mem_fd, position, buffer, want);
            if (got <= 0) break;
            for (ssize_t i = 0; i + 1 < got; ++i) {
                if (buffer[i] == 0x0f && buffer[i + 1] == 0x05) {
                    result = position + (uintptr_t)i;
                    break;
                }
            }
            if ((size_t)got < want) break;
            if (want <= 1u) break;
            position += (uintptr_t)(want - 1u);
        }
    }
    fclose(maps);
    return result;
}

static int wait_stop(pid_t pid, int *status) {
    for (;;) {
        const pid_t waited = waitpid(pid, status, __WALL);
        if (waited == pid) return 1;
        if (waited < 0 && errno == EINTR) continue;
        return 0;
    }
}

/* A NativeBridge call can block indefinitely when another injected helper is
 * active. Keep ownership long enough to restore registers and detach instead
 * of relying on the host-side ADB timeout, which abandons this tracer. */
static int wait_remote_call(pid_t pid, int *status) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    const time_t deadline = now.tv_sec + 20;
    for (;;) {
        const pid_t waited = waitpid(pid, status, __WALL | WNOHANG);
        if (waited == pid) return 1;
        if (waited < 0 && errno != EINTR) return 0;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
        if (now.tv_sec >= deadline) break;
        const struct timespec pause = {0, 10000000};
        (void)nanosleep(&pause, NULL);
    }
    fprintf(stderr, "remote call timed out; stopping tracee for register restore\n");
    g_remote_call_timed_out = 1;
    if (kill(pid, SIGSTOP) != 0) return 0;
    const time_t stop_deadline = now.tv_sec + 3;
    while (now.tv_sec < stop_deadline) {
        const pid_t waited = waitpid(pid, status, __WALL | WNOHANG);
        if (waited == pid) return 0; /* Caller restores the saved registers. */
        if (waited < 0 && errno != EINTR) return 0;
        const struct timespec pause = {0, 10000000};
        (void)nanosleep(&pause, NULL);
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) break;
    }
    fprintf(stderr, "remote call stop failed; tracee may still be running\n");
    return 0;
}

static int continue_to_trap(pid_t pid, uintptr_t trap, struct user_regs_struct *regs) {
    if (ptrace(PTRACE_CONT, pid, 0, 0) != 0) {
        fprintf(stderr, "PTRACE_CONT failed: %s\n", strerror(errno));
        return 0;
    }
    int status = 0;
    if (!wait_remote_call(pid, &status) || !WIFSTOPPED(status)) {
        fprintf(stderr, "remote call wait failed status=0x%x errno=%s\n",
                status, strerror(errno));
        return 0;
    }
    if (ptrace(PTRACE_GETREGS, pid, 0, regs) != 0) {
        fprintf(stderr, "remote call GETREGS failed: %s\n", strerror(errno));
        return 0;
    }
    if (WSTOPSIG(status) != SIGTRAP || regs->rip != trap + 1u) {
        fprintf(stderr, "remote call stop sig=%d rip=0x%llx expected=0x%llx rax=0x%llx status=0x%x\n",
                WSTOPSIG(status), (unsigned long long)regs->rip,
                (unsigned long long)(trap + 1u), (unsigned long long)regs->rax,
                status);
        return 0;
    }
    return 1;
}

static int remote_syscall(pid_t pid, int mem_fd, uintptr_t gadget,
                          uintptr_t stack, uintptr_t trap,
                          const struct user_regs_struct *base, long number,
                          unsigned long arg1, unsigned long arg2,
                          unsigned long arg3, unsigned long arg4,
                          unsigned long arg5, unsigned long arg6,
                          struct user_regs_struct *result) {
    (void)mem_fd;
    (void)stack;
    (void)trap;
    struct user_regs_struct call = *base;
    call.rip = (unsigned long long)gadget;
    call.rsp = (unsigned long long)stack;
    call.rax = (unsigned long long)number;
    call.rdi = (unsigned long long)arg1;
    call.rsi = (unsigned long long)arg2;
    call.rdx = (unsigned long long)arg3;
    call.r10 = (unsigned long long)arg4;
    call.r8 = (unsigned long long)arg5;
    call.r9 = (unsigned long long)arg6;
    if (ptrace(PTRACE_SETREGS, pid, 0, &call) != 0) return 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (ptrace(PTRACE_SINGLESTEP, pid, 0, 0) != 0) return 0;
        int status = 0;
        if (!wait_remote_call(pid, &status) || !WIFSTOPPED(status) ||
            ptrace(PTRACE_GETREGS, pid, 0, result) != 0) return 0;
        /* PTRACE_ATTACH can queue SIGCHLD in the process issuing it.  On
         * Android this may produce a signal-delivery stop before the normal
         * single-step SIGTRAP.  The syscall instruction is two bytes, so RIP
         * is the authoritative completion check. */
        if (result->rip == (unsigned long long)gadget + 2u) return 1;
        if (result->rip != (unsigned long long)gadget) {
            fprintf(stderr,
                    "remote syscall stopped sig=%d rip=0x%llx expected=0x%llx\n",
                    WSTOPSIG(status), (unsigned long long)result->rip,
                    (unsigned long long)(gadget + 2u));
            return 0;
        }
    }
    fprintf(stderr, "remote syscall did not execute after signal stops\n");
    return 0;
}

static int remote_function(pid_t pid, int mem_fd, uintptr_t function,
                           uintptr_t stack, uintptr_t trap, uintptr_t arg1,
                           uintptr_t arg2, uintptr_t arg3, uintptr_t arg4,
                           const struct user_regs_struct *base,
                           struct user_regs_struct *result) {
    const uint64_t return_address = (uint64_t)trap;
    if (remote_write(pid, mem_fd, stack, &return_address, sizeof(return_address)) !=
        (ssize_t)sizeof(return_address)) return 0;
    struct user_regs_struct call = *base;
    call.rip = (unsigned long long)function;
    call.rsp = (unsigned long long)stack;
    call.rdi = (unsigned long long)arg1;
    call.rsi = (unsigned long long)arg2;
    call.rdx = (unsigned long long)arg3;
    call.rcx = (unsigned long long)arg4;
    if (ptrace(PTRACE_SETREGS, pid, 0, &call) != 0) return 0;
    return continue_to_trap(pid, trap, result);
}

static int attach_target(pid_t pid) {
    if (ptrace(PTRACE_ATTACH, pid, 0, 0) != 0) return 0;
    int status = 0;
    if (!wait_stop(pid, &status) || !WIFSTOPPED(status)) {
        (void)ptrace(PTRACE_DETACH, pid, 0, 0);
        return 0;
    }
    return 1;
}

/*
 * Linux permits one ptrace tracer per task.  A second attach to the game
 * while BlueStacks/anti-debug is already tracing it fails with EPERM and can
 * otherwise look like a loader bug.  Report the owning tracer before trying
 * to mutate registers or memory.
 */
static int target_tracer_pid(pid_t pid) {
    char status_path[64];
    snprintf(status_path, sizeof(status_path), "/proc/%ld/status", (long)pid);
    FILE *status = fopen(status_path, "re");
    if (!status) return -1;
    char line[256];
    int tracer = 0;
    while (fgets(line, sizeof(line), status)) {
        if (strncmp(line, "TracerPid:", 10) != 0) continue;
        char *end = NULL;
        errno = 0;
        const unsigned long parsed = strtoul(line + 10, &end, 10);
        if (!errno && end != line + 10 && parsed <= INT_MAX)
            tracer = (int)parsed;
        break;
    }
    fclose(status);
    return tracer;
}

static int target_is_stopped(pid_t pid) {
    char status_path[64];
    snprintf(status_path, sizeof(status_path), "/proc/%ld/status", (long)pid);
    FILE *status = fopen(status_path, "re");
    if (!status) return 0;
    char line[256];
    int stopped = 0;
    while (fgets(line, sizeof(line), status)) {
        if (strncmp(line, "State:", 6) == 0) {
            const char *state = line + 6;
            while (*state == ' ' || *state == '\t') ++state;
            stopped = *state == 't' || *state == 'T';
            break;
        }
    }
    fclose(status);
    return stopped;
}

static int resolve_local_dlopen(uintptr_t *base, uintptr_t *address,
                                char *path, size_t path_size) {
    void *symbol = dlsym(RTLD_DEFAULT, "dlopen");
    if (!symbol) return 0;
    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (dladdr(symbol, &info) == 0 || !info.dli_fbase || !info.dli_fname) return 0;
    *base = (uintptr_t)info.dli_fbase;
    *address = (uintptr_t)symbol;
    snprintf(path, path_size, "%s", info.dli_fname);
    return 1;
}

static int resolve_local_symbol(const char *name, uintptr_t *base,
                               uintptr_t *address, char *path, size_t path_size) {
    void *symbol = dlsym(RTLD_DEFAULT, name);
    if (!symbol) return 0;
    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (dladdr(symbol, &info) == 0 || !info.dli_fbase || !info.dli_fname) return 0;
    *base = (uintptr_t)info.dli_fbase;
    *address = (uintptr_t)symbol;
    snprintf(path, path_size, "%s", info.dli_fname);
    return 1;
}

static void *g_nativebridge_handle;
/* Set by --boot: after the stub loads, call its boot entry with the manual
 * image base packed into the challenge argument instead of installing. */
static uintptr_t g_boot_helper_base;

static const char *install_symbol_name(void) {
    if (g_assets_mode) return "Java_com_codex_assets_Bridge_installAt";
    return g_boot_helper_base ? "Java_com_codex_silent_Bridge_boot"
                              : "Java_com_codex_silent_Bridge_installAt";
}

static int resolve_local_nativebridge_symbol(const char *name, uintptr_t *base,
                                             uintptr_t *address) {
    if (!g_nativebridge_handle) {
        g_nativebridge_handle = dlopen("/system/lib64/libnativebridge.so",
                                      RTLD_NOW | RTLD_LOCAL);
        if (!g_nativebridge_handle) return 0;
    }
    void *symbol = dlsym(g_nativebridge_handle, name);
    if (!symbol) return 0;
    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (dladdr(symbol, &info) == 0 || !info.dli_fbase) return 0;
    *base = (uintptr_t)info.dli_fbase;
    *address = (uintptr_t)symbol;
    return 1;
}

static int library_is_aarch64(const char *path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    Elf64_Ehdr header;
    const ssize_t got = read(fd, &header, sizeof(header));
    close(fd);
    return got == (ssize_t)sizeof(header) &&
           memcmp(header.e_ident, ELFMAG, SELFMAG) == 0 &&
           header.e_ident[EI_CLASS] == ELFCLASS64 &&
           header.e_ident[EI_DATA] == ELFDATA2LSB &&
           header.e_machine == EM_AARCH64 && header.e_type == ET_DYN;
}

static int valid_library_path(const char *path) {
    const size_t length = path ? strlen(path) : 0;
    return length > 1u && length < PATH_MAX && path[0] == '/' &&
           strstr(path, ".so") != NULL;
}

static int inject(pid_t pid, const char *library) {
    if (!valid_library_path(library)) {
        fprintf(stderr, "library path must be absolute and end in .so\n");
        return 0;
    }
    const size_t path_length = strlen(library) + 1u;
    const int use_nativebridge = library_is_aarch64(library);
    if (path_length > REMOTE_TRAP_OFFSET - REMOTE_PATH_OFFSET) {
        fprintf(stderr, "library path is too long\n");
        return 0;
    }
    module_record remote_libc = {0};
    if (!find_module(pid, "/libc.so", &remote_libc)) {
        fprintf(stderr, "target libc mapping not found\n");
        return 0;
    }
    const int tracer = target_tracer_pid(pid);
    if (tracer < 0) {
        fprintf(stderr, "cannot read target status: %s\n", strerror(errno));
        return 0;
    }
    if (tracer > 0) {
        fprintf(stderr,
                "target already has ptrace tracer pid=%d; refusing second attach\n",
                tracer);
        return 0;
    }
    uintptr_t local_libc = 0;
    uintptr_t local_dlopen = 0;
    char local_dl_path[MAX_MAP_PATH] = {0};
    if (!resolve_local_dlopen(&local_libc, &local_dlopen, local_dl_path,
                              sizeof(local_dl_path)) || local_dlopen < local_libc) {
        fprintf(stderr, "local dlopen resolution failed\n");
        return 0;
    }
    module_record remote_dl = {0};
    if (!find_module_by_basename(pid, local_dl_path, &remote_dl)) {
        fprintf(stderr, "target mapping for %s not found\n", basename_of(local_dl_path));
        return 0;
    }
    const uintptr_t remote_dlopen = remote_dl.base + (local_dlopen - local_libc);
    (void)remote_dlopen;
    uintptr_t remote_nb_initialized = 0;
    uintptr_t remote_nb_load = 0;
    uintptr_t remote_nb_load_ext = 0;
    uintptr_t remote_nb_trampoline = 0;
    uintptr_t remote_nb_error = 0;
    if (use_nativebridge) {
        module_record remote_nb = {0};
        uintptr_t local_nb_base = 0;
        uintptr_t local_nb_symbol = 0;
        if (!find_module(pid, "/libnativebridge.so", &remote_nb) ||
            !resolve_local_nativebridge_symbol(
                "_ZN7android23NativeBridgeInitializedEv", &local_nb_base,
                &local_nb_symbol)) {
            fprintf(stderr, "NativeBridge module or Initialized export not found\n");
            return 0;
        }
        remote_nb_initialized = remote_nb.base + (local_nb_symbol - local_nb_base);
        if (!resolve_local_nativebridge_symbol(
                "_ZN7android23NativeBridgeLoadLibraryEPKci", &local_nb_base,
                &local_nb_symbol)) {
            fprintf(stderr, "NativeBridge LoadLibrary export not found\n");
            return 0;
        }
        remote_nb_load = remote_nb.base + (local_nb_symbol - local_nb_base);
        if (resolve_local_nativebridge_symbol(
                "_ZN7android26NativeBridgeLoadLibraryExtEPKciPNS_25native_bridge_namespace_tE",
                &local_nb_base, &local_nb_symbol)) {
            remote_nb_load_ext = remote_nb.base +
                (local_nb_symbol - local_nb_base);
        }
        if (!resolve_local_nativebridge_symbol(
                "_ZN7android25NativeBridgeGetTrampolineEPvPKcS2_j",
                &local_nb_base, &local_nb_symbol)) {
            fprintf(stderr, "NativeBridge GetTrampoline export not found\n");
            return 0;
        }
        remote_nb_trampoline = remote_nb.base + (local_nb_symbol - local_nb_base);
        if (resolve_local_nativebridge_symbol(
                "_ZN7android20NativeBridgeGetErrorEv", &local_nb_base,
                &local_nb_symbol)) {
            remote_nb_error = remote_nb.base + (local_nb_symbol - local_nb_base);
        }
    }
    uintptr_t local_dlerror_base = 0;
    uintptr_t local_dlerror = 0;
    char local_dlerror_path[MAX_MAP_PATH] = {0};
    uintptr_t remote_dlerror = 0;
    if (resolve_local_symbol("dlerror", &local_dlerror_base, &local_dlerror,
                             local_dlerror_path, sizeof(local_dlerror_path)) &&
        strcmp(basename_of(local_dlerror_path), basename_of(local_dl_path)) == 0 &&
        local_dlerror >= local_dlerror_base) {
        remote_dlerror = remote_dl.base + (local_dlerror - local_dlerror_base);
    }
    uintptr_t local_ext_base = 0;
    uintptr_t local_android_dlopen_ext = 0;
    char local_ext_path[MAX_MAP_PATH] = {0};
    uintptr_t remote_android_dlopen_ext = 0;
    if (resolve_local_symbol("android_dlopen_ext", &local_ext_base,
                             &local_android_dlopen_ext, local_ext_path,
                             sizeof(local_ext_path)) &&
        strcmp(basename_of(local_ext_path), basename_of(local_dl_path)) == 0 &&
        local_android_dlopen_ext >= local_ext_base) {
        remote_android_dlopen_ext = remote_dl.base +
            (local_android_dlopen_ext - local_ext_base);
    }

    int attached = 0;
    int mem_fd = -1;
    int result_code = 1;
    uintptr_t remote_page = 0;
    uintptr_t silent_target = 0;
    struct user_regs_struct saved;
    struct user_regs_struct current;
    memset(&saved, 0, sizeof(saved));
    memset(&current, 0, sizeof(current));
    if (!attach_target(pid)) {
        fprintf(stderr, "ptrace attach failed: %s\n", strerror(errno));
        goto done;
    }
    attached = 1;
    char mem_path[64];
    snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)pid);
    mem_fd = open(mem_path, O_RDWR | O_CLOEXEC);
    if (ptrace(PTRACE_GETREGS, pid, 0, &saved) != 0) {
        fprintf(stderr, "PTRACE_GETREGS failed: %s\n", strerror(errno));
        goto done;
    }
    current = saved;

    if (use_nativebridge && !g_boot_helper_base) {
        silent_target = find_silent_target(pid, mem_fd);
        if (!silent_target) {
            fprintf(stderr, "verified %s target not found in target memory\n",
                    g_assets_mode ? "asset ExecuteTasks" : "ufv.owsv");
            goto done;
        }
        fprintf(stderr, "verified %s target=0x%llx\n",
                g_assets_mode ? "asset ExecuteTasks" : "ufv.owsv",
                (unsigned long long)silent_target);
    }

    if (g_assets_mode) fprintf(stderr, "asset loader: locating syscall gadget\n");
    const uintptr_t syscall_gadget = find_syscall_ret(pid, mem_fd, remote_libc.path);
    if (!syscall_gadget) {
        fprintf(stderr, "target libc syscall;ret not found\n");
        goto done;
    }
    if (saved.rsp < 8u) {
        fprintf(stderr, "invalid target stack pointer\n");
        goto done;
    }
    const uintptr_t bootstrap_stack = (uintptr_t)saved.rsp - 8u;
    uint8_t original_stack[sizeof(uint64_t)] = {0};
    if (remote_read(pid, mem_fd, bootstrap_stack, original_stack,
                    sizeof(original_stack)) != (ssize_t)sizeof(original_stack)) {
        fprintf(stderr, "cannot read target stack slot: %s\n", strerror(errno));
        goto done;
    }
    if (g_assets_mode) fprintf(stderr, "asset loader: allocating scratch page\n");
    if (!remote_syscall(pid, mem_fd, syscall_gadget, bootstrap_stack,
                        0u, &saved, SYS_mmap, 0u, REMOTE_PAGE_SIZE,
                        REMOTE_PROT_R | REMOTE_PROT_W | REMOTE_PROT_X,
                        REMOTE_MAP_PRIVATE | REMOTE_MAP_ANONYMOUS, (unsigned long)-1,
                        0u, &current)) {
        fprintf(stderr, "remote mmap did not reach INT3\n");
        goto done;
    }
    (void)remote_write(pid, mem_fd, bootstrap_stack, original_stack,
                       sizeof(original_stack));
    remote_page = (uintptr_t)current.rax;
    if (!remote_page || remote_page > UINTPTR_MAX - REMOTE_PAGE_SIZE ||
        remote_page >= UINTPTR_MAX - 4095u) {
        fprintf(stderr, "remote mmap returned invalid address 0x%llx\n",
                (unsigned long long)remote_page);
        goto done;
    }
    const uintptr_t path_address = remote_page + REMOTE_PATH_OFFSET;
    const uintptr_t symbol_address = remote_page + REMOTE_SYMBOL_OFFSET;
    const uintptr_t shorty_address = remote_page + REMOTE_SHORTY_OFFSET;
    const uintptr_t library_name_address = remote_page + REMOTE_PATH_OFFSET + 0x180u;
    const uintptr_t extinfo_address = remote_page + REMOTE_PATH_OFFSET + 0x300u;
    const uintptr_t trap_address = remote_page + REMOTE_TRAP_OFFSET;
    const uintptr_t stack_address = remote_page + REMOTE_STACK_OFFSET;
    const uint8_t trap_byte = 0xcc;
    if (remote_write(pid, mem_fd, path_address, library, path_length) !=
            (ssize_t)path_length ||
        remote_write(pid, mem_fd, library_name_address, "libso2_nb_smoke.so",
                     sizeof("libso2_nb_smoke.so")) != sizeof("libso2_nb_smoke.so") ||
        remote_write(pid, mem_fd, trap_address, &trap_byte, sizeof(trap_byte)) != 1) {
        fprintf(stderr, "cannot write remote path/trap: %s\n", strerror(errno));
        goto done;
    }
    if (use_nativebridge) {
        if (remote_write(pid, mem_fd, symbol_address, install_symbol_name(),
                         strlen(install_symbol_name()) + 1u) !=
                (ssize_t)(strlen(install_symbol_name()) + 1u) ||
            remote_write(pid, mem_fd, shorty_address, SILENT_INSTALL_SHORTY,
                         sizeof(SILENT_INSTALL_SHORTY)) !=
                (ssize_t)sizeof(SILENT_INSTALL_SHORTY)) {
            fprintf(stderr, "cannot write NativeBridge symbol metadata\n");
            goto done;
        }
        struct user_regs_struct call_result;
        if (g_assets_mode) fprintf(stderr, "asset loader: NativeBridgeInitialized\n");
        if (!remote_function(pid, mem_fd, remote_nb_initialized, stack_address,
                             trap_address, 0u, 0u, 0u, 0u,
                             &current, &call_result)) {
            fprintf(stderr, "NativeBridgeInitialized call failed\n");
            goto done;
        }
        current = call_result;
        if (!current.rax) {
            fprintf(stderr, "NativeBridge is not initialized in target\n");
            goto done;
        }
        const uintptr_t nb_loader = remote_nb_load_ext ? remote_nb_load_ext : remote_nb_load;
        if (g_assets_mode) fprintf(stderr, "asset loader: NativeBridgeLoadLibrary\n");
        if (!remote_function(pid, mem_fd, nb_loader, stack_address,
                             trap_address, path_address,
                             REMOTE_RTLD_NOW, 0u, 0u,
                             &current, &call_result)) {
            fprintf(stderr, "NativeBridgeLoadLibrary call failed\n");
            goto done;
        }
        current = call_result;
        const uintptr_t arm_handle = (uintptr_t)current.rax;
        if (!arm_handle) {
            if (remote_nb_error &&
                remote_function(pid, mem_fd, remote_nb_error, stack_address,
                                trap_address, 0u, 0u, 0u, 0u,
                                &current, &call_result) && call_result.rax) {
                char error_text[512] = {0};
                (void)remote_read(pid, mem_fd, (uintptr_t)call_result.rax,
                                  error_text, sizeof(error_text) - 1u);
                fprintf(stderr, "NativeBridgeLoadLibrary returned NULL: %s\n",
                        error_text);
                current = call_result;
            } else {
                fprintf(stderr, "NativeBridgeLoadLibrary returned NULL\n");
            }
            goto done;
        }
        if (g_assets_mode) fprintf(stderr, "asset loader: NativeBridgeGetTrampoline\n");
        if (!remote_function(pid, mem_fd, remote_nb_trampoline, stack_address,
                             trap_address, arm_handle, symbol_address,
                             shorty_address,
                             (uintptr_t)(sizeof(SILENT_INSTALL_SHORTY) - 1u),
                             &current, &call_result)) {
            fprintf(stderr, "NativeBridgeGetTrampoline call failed\n");
            goto done;
        }
        current = call_result;
        const uintptr_t install_trampoline = (uintptr_t)current.rax;
        if (!install_trampoline) {
            fprintf(stderr, "NativeBridgeGetTrampoline returned NULL\n");
            goto done;
        }
        if (g_assets_mode) fprintf(stderr, "asset loader: install dispatcher\n");
        if (!remote_function(pid, mem_fd, install_trampoline, stack_address,
                             trap_address, 0u, 0u,
                             g_assets_mode ? UINT64_C(0x4153534554494D50) : (uintptr_t)SILENT_INSTALL_CHALLENGE, silent_target,
                             &current, &call_result)) {
            fprintf(stderr, "silent install trampoline call failed\n");
            goto done;
        }
        current = call_result;
        if ((int64_t)current.rax < 0) {
            fprintf(stderr, "silent install returned %lld\n",
                    (long long)(int64_t)current.rax);
            goto done;
        }
        printf("NativeBridge silent install ok pid=%ld calls=%llu handle=0x%llx\n",
               (long)pid, (unsigned long long)current.rax,
               (unsigned long long)arm_handle);
        result_code = 0;
        goto done;
    }
    if (!remote_android_dlopen_ext) {
        fprintf(stderr, "target android_dlopen_ext not resolved\n");
        goto done;
    }
    if (!remote_syscall(pid, mem_fd, syscall_gadget, stack_address, 0u,
                        &current, SYS_openat, (unsigned long)-100,
                        (unsigned long)path_address, REMOTE_OPEN_CLOEXEC,
                        0u, 0u, 0u, &current)) {
        fprintf(stderr, "remote openat syscall failed\n");
        goto done;
    }
    const long opened_fd = (long)current.rax;
    if (opened_fd < 0 || opened_fd > INT_MAX) {
        fprintf(stderr, "remote openat returned %ld\n", opened_fd);
        goto done;
    }
    remote_android_dlextinfo extinfo;
    memset(&extinfo, 0, sizeof(extinfo));
    extinfo.flags = REMOTE_ANDROID_DLEXT_USE_LIBRARY_FD;
    extinfo.relro_fd = -1;
    extinfo.library_fd = (int32_t)opened_fd;
    if (remote_write(pid, mem_fd, extinfo_address, &extinfo, sizeof(extinfo)) !=
        (ssize_t)sizeof(extinfo)) {
        fprintf(stderr, "cannot write android_dlextinfo\n");
        goto done;
    }
    if (!remote_function(pid, mem_fd, remote_android_dlopen_ext, stack_address,
                         trap_address, library_name_address, REMOTE_RTLD_NOW,
                         extinfo_address, 0u, &current, &current)) {
        fprintf(stderr, "remote android_dlopen_ext did not reach INT3\n");
        goto done;
    }
    struct user_regs_struct close_regs = current;
    if (remote_syscall(pid, mem_fd, syscall_gadget, stack_address, 0u,
                         &current, SYS_close, (unsigned long)opened_fd,
                         0u, 0u, 0u, 0u, 0u, &close_regs)) {
        current = close_regs;
    }
    if (!current.rax) {
        if (remote_dlerror) {
            struct user_regs_struct error_regs;
            if (remote_function(pid, mem_fd, remote_dlerror, stack_address,
                                 trap_address, 0u, 0u, 0u, 0u,
                                 &current, &error_regs) &&
                error_regs.rax) {
                char error_text[512] = {0};
                const ssize_t got = remote_read(pid, mem_fd, (uintptr_t)error_regs.rax,
                                                error_text, sizeof(error_text) - 1u);
                if (got > 0) error_text[sizeof(error_text) - 1u] = '\0';
                fprintf(stderr, "remote dlopen returned NULL: %s\n", error_text);
                current = error_regs;
            } else {
                fprintf(stderr, "remote dlopen returned NULL (dlerror unavailable)\n");
            }
        } else {
            fprintf(stderr, "remote dlopen returned NULL (dlerror unresolved)\n");
        }
        goto done;
    }
    printf("remote dlopen ok pid=%ld handle=0x%llx libc=0x%llx gadget=0x%llx\n",
           (long)pid, (unsigned long long)current.rax,
           (unsigned long long)remote_libc.base,
           (unsigned long long)syscall_gadget);
    struct user_regs_struct after_unmap;
    memset(&after_unmap, 0, sizeof(after_unmap));
    if (!remote_syscall(pid, mem_fd, syscall_gadget, stack_address, trap_address,
                        &current, SYS_munmap, (unsigned long)remote_page,
                        REMOTE_PAGE_SIZE, 0u, 0u, 0u, 0u, &after_unmap)) {
        fprintf(stderr, "warning: scratch munmap did not reach INT3\n");
    } else {
        remote_page = 0;
    }
    result_code = 0;

done:
    if (attached && remote_page &&
        current.rip == (unsigned long long)(remote_page + REMOTE_TRAP_OFFSET + 1u)) {
        struct user_regs_struct ignored;
        (void)remote_syscall(pid, mem_fd, syscall_gadget,
                              remote_page + REMOTE_STACK_OFFSET,
                              remote_page + REMOTE_TRAP_OFFSET, &current, SYS_munmap,
                              (unsigned long)remote_page, REMOTE_PAGE_SIZE, 0u, 0u,
                              0u, 0u, &ignored);
    }
    if (attached) {
        if (ptrace(PTRACE_SETREGS, pid, 0, &saved) != 0 && result_code == 0) {
            fprintf(stderr, "register restore failed: %s\n", strerror(errno));
            result_code = 1;
        }
        if (ptrace(PTRACE_DETACH, pid, 0, 0) != 0) {
            fprintf(stderr, "detach failed: %s\n", strerror(errno));
            result_code = 1;
        } else if (g_remote_call_timed_out && kill(pid, SIGCONT) != 0) {
            fprintf(stderr, "tracee resume failed: %s\n", strerror(errno));
            result_code = 1;
        }
    }
    if (mem_fd >= 0) close(mem_fd);
    return result_code == 0;
}


/* ---------------- manual map: target symbol resolver ---------------- */

typedef struct {
    uintptr_t base;
    uint64_t strtab;
    uint64_t symtab;
    uint64_t hash;
    uint64_t gnu_hash;
} mm_module;

typedef struct {
    pid_t pid;
    int mem_fd;
    unsigned lookups;
    char needed[ELF_MAP_MAX_NEEDED][256];
    unsigned needed_count;
} mm_context;

static uint32_t mm_u32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static uint64_t mm_u64(const uint8_t *bytes) {
    return (uint64_t)mm_u32(bytes) | ((uint64_t)mm_u32(bytes + 4) << 32);
}

static int mm_module_open(mm_context *context, const char *needle,
                          mm_module *out) {
    char maps_path[64];
    FILE *maps;
    char line[1024];
    uintptr_t base = 0;
    int found = 0;
    snprintf(maps_path, sizeof(maps_path), "/proc/%ld/maps", (long)context->pid);
    maps = fopen(maps_path, "re");
    if (!maps) return 0;
    while (fgets(line, sizeof(line), maps)) {
        map_record record;
        if (!parse_map_line(line, &record) || !path_has(record.path, needle))
            continue;
        if (!found) {
            base = record.start - record.offset;
            found = 1;
        }
    }
    fclose(maps);
    if (!found) return 0;
    memset(out, 0, sizeof(*out));
    out->base = base;
    {
        uint8_t header[64];
        uint64_t phoff;
        unsigned phentsize, phnum, index;
        if (remote_read(context->pid, context->mem_fd, base, header,
                        sizeof(header)) != (ssize_t)sizeof(header))
            return 0;
        if (memcmp(header, "\x7f" "ELF", 4) != 0 ||
            header[4] != 2u || header[5] != 1u ||
            header[18] != 183u || header[19] != 0u)
            return 0;
        phoff = mm_u64(header + 32);
        phentsize = (unsigned)header[54] | ((unsigned)header[55] << 8);
        phnum = (unsigned)header[56] | ((unsigned)header[57] << 8);
        if (phentsize != 56u || !phnum || phnum > 64u) return 0;
        for (index = 0; index < phnum; ++index) {
            uint8_t raw[56];
            uint64_t dynamic, size, position;
            if (remote_read(context->pid, context->mem_fd,
                            base + phoff + index * phentsize, raw,
                            sizeof(raw)) != (ssize_t)sizeof(raw))
                return 0;
            if (mm_u32(raw) != 2u) continue;
            dynamic = base + mm_u64(raw + 16);
            size = mm_u64(raw + 32);
            for (position = 0; position + 16u <= size; position += 16u) {
                uint8_t entry[16];
                uint64_t tag, value;
                if (remote_read(context->pid, context->mem_fd,
                                dynamic + position, entry, sizeof(entry)) !=
                    (ssize_t)sizeof(entry))
                    return 0;
                tag = mm_u64(entry);
                value = mm_u64(entry + 8);
                if (!tag) break;
                if (tag == 5u) out->strtab = value;
                else if (tag == 6u) out->symtab = value;
                else if (tag == 4u) out->hash = value;
                else if (tag == 0x6ffffef5ull) out->gnu_hash = value;
            }
            return out->strtab && out->symtab;
        }
    }
    return 0;
}

static uint64_t mm_gnu_hash(const char *name) {
    uint32_t hash = 5381u;
    const unsigned char *cursor = (const unsigned char *)name;
    for (; *cursor; ++cursor)
        hash = (uint32_t)(hash * 33u + (uint32_t)*cursor);
    return hash;
}

static uint32_t mm_sysv_hash(const char *name) {
    uint32_t hash = 0, high;
    const unsigned char *cursor = (const unsigned char *)name;
    for (; *cursor; ++cursor) {
        hash = (hash << 4) + *cursor;
        high = hash & 0xf0000000u;
        if (high) hash ^= high >> 24;
        hash &= ~high;
    }
    return hash;
}

static int mm_symbol_matches(mm_context *context, const mm_module *module,
                             uint32_t index, const char *name,
                             uintptr_t *value) {
    uint8_t symbol[24];
    char text[256];
    memset(text, 0, sizeof(text));
    if (remote_read(context->pid, context->mem_fd,
                    module->base + module->symtab + (uint64_t)index * 24u,
                    symbol, sizeof(symbol)) != (ssize_t)sizeof(symbol))
        return 0;
    /* An undefined entry is an import, not an export at the module base. */
    if ((symbol[6] == 0u && symbol[7] == 0u) ||
        ((symbol[4] >> 4) != 1u && (symbol[4] >> 4) != 2u))
        return 0;
    if (remote_read(context->pid, context->mem_fd,
                    module->base + module->strtab + mm_u32(symbol), text,
                    sizeof(text) - 1u) <= 0)
        return 0;
    text[sizeof(text) - 1u] = '\0';
    if (strcmp(text, name) != 0) return 0;
    *value = module->base + (uintptr_t)mm_u64(symbol + 8);
    return 1;
}

static int mm_lookup(mm_context *context, const mm_module *module,
                     const char *name, uintptr_t *value) {
    if (getenv("MM_DEBUG") && module->gnu_hash) {
        fprintf(stderr,
                "mm: module base=0x%llx sym=0x%llx str=0x%llx "
                "gnu=0x%llx lookup=%s\n",
                (unsigned long long)module->base,
                (unsigned long long)module->symtab,
                (unsigned long long)module->strtab,
                (unsigned long long)module->gnu_hash, name);
    }
    if (module->gnu_hash) {
        uint8_t header[16];
        if (remote_read(context->pid, context->mem_fd,
                        module->base + module->gnu_hash, header,
                        sizeof(header)) == (ssize_t)sizeof(header)) {
            const uint32_t buckets = mm_u32(header);
            const uint32_t symbol_offset = mm_u32(header + 4);
            const uint32_t bloom_size = mm_u32(header + 8);
            const uint32_t bloom_shift = mm_u32(header + 12);
            const uint64_t hash = mm_gnu_hash(name);
            const uint64_t bloom_off = module->base + module->gnu_hash + 16u;
            const uint64_t word = bloom_size ? (hash / 64u) % bloom_size : 0;
            uint64_t bloom_word = 0;
            if (bloom_size && buckets && bloom_shift < 32u &&
                remote_read(context->pid, context->mem_fd,
                            bloom_off + word * 8u, &bloom_word,
                            sizeof(bloom_word)) == (ssize_t)sizeof(bloom_word)) {
                const uint64_t mask = (UINT64_C(1) << (hash % 64u)) |
                                      (UINT64_C(1) << ((hash >> bloom_shift) % 64u));
                if ((bloom_word & mask) == mask) {
                    const uint64_t bucket_off = bloom_off + bloom_size * 8u;
                    uint32_t bucket = 0;
                    if (remote_read(context->pid, context->mem_fd,
                                    bucket_off + (hash % buckets) * 4u,
                                    &bucket, sizeof(bucket)) ==
                            (ssize_t)sizeof(bucket) &&
                        bucket >= symbol_offset) {
                        const uint64_t chain_off = bucket_off + buckets * 4u;
                        uint32_t index = bucket;
                        for (; index < bucket + 8192u; ++index) {
                            uint32_t chain = 0;
                            if (remote_read(context->pid, context->mem_fd,
                                            chain_off +
                                            (index - symbol_offset) * 4u,
                                            &chain, sizeof(chain)) !=
                                (ssize_t)sizeof(chain))
                                return 0;
                            if ((chain | 1u) == ((uint32_t)hash | 1u) &&
                                mm_symbol_matches(context, module, index, name,
                                                  value))
                                return 1;
                            if (chain & 1u) break;
                        }
                    }
                }
            }
        }
    }
    if (module->hash) {
        uint8_t header[8];
        if (remote_read(context->pid, context->mem_fd,
                        module->base + module->hash, header,
                        sizeof(header)) == (ssize_t)sizeof(header)) {
            const uint32_t nbucket = mm_u32(header);
            const uint32_t nchain = mm_u32(header + 4);
            const uint64_t buckets = module->base + module->hash + 8u;
            const uint64_t chains = buckets + (uint64_t)nbucket * 4u;
            uint32_t index = 0;
            if (nbucket && remote_read(context->pid, context->mem_fd,
                                       buckets +
                                       (mm_sysv_hash(name) % nbucket) * 4u,
                                       &index, sizeof(index)) ==
                                (ssize_t)sizeof(index)) {
                while (index && index < nchain) {
                    if (mm_symbol_matches(context, module, index, name, value))
                        return 1;
                    if (remote_read(context->pid, context->mem_fd,
                                    chains + (uint64_t)index * 4u, &index,
                                    sizeof(index)) != (ssize_t)sizeof(index))
                        return 0;
                }
            }
        }
    }
    return 0;
}

static int mm_resolve(void *opaque, const char *name,
                      elf_map_symbol_value *out) {
    static const char *fallbacks[] = {
        "/system/lib64/arm64/nb/libc.so",
        "/system/lib64/arm64/nb/libm.so",
        "/system/lib64/arm64/nb/liblog.so",
        "/system/lib64/libc.so",
        "/system/lib64/libm.so",
        "/system/lib64/liblog.so",
        "/system/lib64/libdl.so",
        NULL
    };
    mm_context *context = (mm_context *)opaque;
    char base_name[256];
    size_t length = 0;
    unsigned index, limit;
    while (name[length] && name[length] != '@' &&
           length + 1 < sizeof(base_name)) {
        base_name[length] = name[length];
        ++length;
    }
    base_name[length] = '\0';
    ++context->lookups;
    out->address = 0;
    out->weak = 0;
    limit = context->needed_count;
    for (index = 0; index < limit; ++index) {
        mm_module module;
        if (!mm_module_open(context, context->needed[index], &module)) continue;
        if (mm_lookup(context, &module, base_name, &out->address)) return 1;
    }
    for (index = 0; fallbacks[index]; ++index) {
        mm_module module;
        if (!mm_module_open(context, fallbacks[index], &module)) continue;
        if (mm_lookup(context, &module, base_name, &out->address)) return 1;
    }
    return 0;
}


/* ---------------- manual map: injector side ---------------- */

typedef struct {
    pid_t pid;
    int mem_fd;
    uintptr_t syscall_gadget;
    uintptr_t stack;
    uintptr_t trap;
    struct user_regs_struct registers;
    int registers_saved;
} mm_remote;

static int mm_remote_syscall(mm_remote *remote, long number,
                             unsigned long a1, unsigned long a2,
                             unsigned long a3, unsigned long a4,
                             unsigned long a5, unsigned long a6,
                             struct user_regs_struct *result) {
    struct user_regs_struct local;
    if (!remote_syscall(remote->pid, remote->mem_fd, remote->syscall_gadget,
                        remote->stack, remote->trap, &remote->registers,
                        number, a1, a2, a3, a4, a5, a6, &local))
        return 0;
    remote->registers = local;
    if (result) *result = local;
    return 1;
}

static uintptr_t mm_remote_mmap_prot(mm_remote *remote, unsigned long size,
                                     unsigned protection) {
    struct user_regs_struct result;
    if (!mm_remote_syscall(remote, SYS_mmap, 0ul, size, protection, 0x22ul,
                           (unsigned long)-1, 0ul, &result))
        return 0;
    if (result.rax >= (unsigned long long)-4095ll ||
        !result.rax || result.rax > UINTPTR_MAX - size)
        return 0;
    return (uintptr_t)result.rax;
}

static int mm_remote_mprotect(mm_remote *remote, uintptr_t address,
                              unsigned long size, unsigned protection) {
    struct user_regs_struct result;
    if (!mm_remote_syscall(remote, SYS_mprotect, (unsigned long)address, size,
                           protection, 0ul, 0ul, 0ul, &result))
        return 0;
    return (long)result.rax == 0;
}

static int mm_remote_write(mm_remote *remote, uintptr_t address,
                           const void *data, unsigned long size) {
    return remote_write(remote->pid, remote->mem_fd, address, data, size) ==
           (ssize_t)size;
}

static int manual_map_setup(pid_t pid, const char *library,
                            elf_map_image *image, uint8_t **bytes,
                            mm_remote *remote, mm_context *context,
                            uintptr_t *scratch_out,
                            struct user_regs_struct *saved_out,
                            int *mem_fd, int *attached) {
    FILE *stream;
    long length;
    struct user_regs_struct saved, current;
    uintptr_t scratch = 0;
    module_record libc;

    if (strcmp(library, "-") != 0 && !library_is_aarch64(library)) {
        fprintf(stderr, "manual map: not ELF64/AArch64 ET_DYN\n");
        return 0;
    }
    if (strcmp(library, "-") == 0) {
        size_t capacity = 1u << 20;
        size_t used = 0;
        *bytes = (uint8_t *)malloc(capacity);
        if (!*bytes) return 0;
        for (;;) {
            if (used == capacity) {
                uint8_t *grown;
                if (capacity >= (64u << 20)) {
                    free(*bytes);
                    *bytes = NULL;
                    return 0;
                }
                capacity *= 2u;
                grown = (uint8_t *)realloc(*bytes, capacity);
                if (!grown) {
                    free(*bytes);
                    *bytes = NULL;
                    return 0;
                }
                *bytes = grown;
            }
            const size_t got = fread(*bytes + used, 1, capacity - used, stdin);
            used += got;
            if (got == 0) break;
        }
        if (!used) {
            free(*bytes);
            *bytes = NULL;
            return 0;
        }
        if (ferror(stdin)) {
            fprintf(stderr, "manual map: stdin read failed\n");
            free(*bytes);
            *bytes = NULL;
            return 0;
        }
        length = (long)used;
    } else {
        stream = fopen(library, "rb");
        if (!stream) {
            fprintf(stderr, "manual map: cannot open %s\n", library);
            return 0;
        }
        if (fseek(stream, 0, SEEK_END) != 0 || (length = ftell(stream)) <= 0 ||
            length > (long)(64u << 20)) {
            fclose(stream);
            return 0;
        }
        rewind(stream);
        *bytes = (uint8_t *)malloc((size_t)length);
        if (!*bytes ||
            fread(*bytes, 1, (size_t)length, stream) != (size_t)length) {
            fclose(stream);
            free(*bytes);
            *bytes = NULL;
            return 0;
        }
        fclose(stream);
    }
    memset(image, 0, sizeof(*image));
    if (!elf_map_parse(image, *bytes, (size_t)length,
                       strcmp(library, "-") == 0 ? "helper" : library) ||
        !elf_map_layout(image)) {
        fprintf(stderr, "manual map: %s\n", image->error);
        free(*bytes);
        *bytes = NULL;
        elf_map_free(image);
        return 0;
    }
    memset(context, 0, sizeof(*context));
    context->pid = pid;
    for (unsigned index = 0; index < image->needed_count; ++index) {
        const char *needed = elf_map_needed(image, index);
        if (needed)
            snprintf(context->needed[index], sizeof(context->needed[index]),
                     "%s", needed);
    }
    context->needed_count = image->needed_count;
    memset(remote, 0, sizeof(*remote));
    remote->pid = pid;

    if (target_tracer_pid(pid) > 0) {
        fprintf(stderr, "manual map: target is traced; release it first\n");
        free(*bytes);
        *bytes = NULL;
        elf_map_free(image);
        return 0;
    }
    if (!attach_target(pid)) {
        fprintf(stderr, "manual map: ptrace attach failed\n");
        free(*bytes);
        *bytes = NULL;
        elf_map_free(image);
        return 0;
    }
    *attached = 1;
    {
        char mem_path[64];
        snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)pid);
        *mem_fd = open(mem_path, O_RDWR | O_CLOEXEC);
    }
    context->mem_fd = *mem_fd;
    remote->mem_fd = *mem_fd;
    if (*mem_fd < 0 || ptrace(PTRACE_GETREGS, pid, 0, &saved) != 0)
        return 0;
    *saved_out = saved;
    remote->registers = saved;
    remote->registers_saved = 1;
    if (!find_module(pid, "/libc.so", &libc)) return 0;
    remote->syscall_gadget = find_syscall_ret(pid, *mem_fd, libc.path);
    if (!remote->syscall_gadget || saved.rsp < 8u) return 0;
    {
        const uintptr_t bootstrap = (uintptr_t)saved.rsp - 8u;
        if (!remote_syscall(pid, *mem_fd, remote->syscall_gadget, bootstrap, 0u,
                            &saved, SYS_mmap, 0u, REMOTE_PAGE_SIZE,
                            REMOTE_PROT_R | REMOTE_PROT_W,
                            REMOTE_MAP_PRIVATE | REMOTE_MAP_ANONYMOUS,
                            (unsigned long)-1, 0u, &current))
            return 0;
        scratch = (uintptr_t)current.rax;
        if (!scratch || current.rax >= (unsigned long long)-4095ll ||
            scratch > UINTPTR_MAX - REMOTE_PAGE_SIZE)
            return 0;
        *scratch_out = scratch;
        remote->stack = scratch + REMOTE_STACK_OFFSET;
        remote->trap = scratch + REMOTE_TRAP_OFFSET;
        remote->registers = current;
    }
    return 1;
}

static const uint8_t k_arm64_jump[4] = {0x50, 0x00, 0x00, 0x58};
static const uint8_t k_arm64_branch[4] = {0x00, 0x02, 0x1F, 0xD6};

static int manual_map_write_image(mm_remote *remote, const elf_map_image *image,
                                  uintptr_t base) {
    uint8_t *page = (uint8_t *)malloc(ELF_MAP_PAGE);
    if (!page) return 0;
    for (uint64_t offset = 0; offset < image->image_size;
         offset += ELF_MAP_PAGE) {
        const unsigned long room = (unsigned long)(
            offset + ELF_MAP_PAGE <= image->image_size
                ? ELF_MAP_PAGE
                : image->image_size - offset);
        memset(page, 0, ELF_MAP_PAGE);
        memcpy(page, image->image + offset, room);
        if (!mm_remote_write(remote, base + (uintptr_t)offset, page, room)) {
            free(page);
            return 0;
        }
    }
    free(page);
    return 1;
}

static int manual_map_protect(mm_remote *remote, const elf_map_image *image,
                              uintptr_t base) {
    /* Use the union of segment permissions on each shared page. Segment
     * order must not remove access required by the preceding segment. */
    for (size_t first = 0; first < image->image_size;) {
        const unsigned protection = elf_map_protection_at(image, first);
        size_t last = first + ELF_MAP_PAGE;
        while (last < image->image_size &&
               elf_map_protection_at(image, last) == protection)
            last += ELF_MAP_PAGE;
        if (!mm_remote_mprotect(remote, base + first,
                                (unsigned long)(last - first), protection))
            return 0;
        first = last;
    }
    return 1;
}

static int mm_mapping_protection(pid_t pid, uintptr_t address, size_t length,
                                 unsigned *protection) {
    char path[64];
    char line[1024];
    snprintf(path, sizeof(path), "/proc/%ld/maps", (long)pid);
    FILE *maps = fopen(path, "re");
    if (!maps) return 0;
    int found = 0;
    while (fgets(line, sizeof(line), maps)) {
        map_record record;
        if (!parse_map_line(line, &record) || address < record.start ||
            address >= record.end || length > record.end - address)
            continue;
        *protection = (record.perms[0] == 'r' ? REMOTE_PROT_R : 0u) |
                      (record.perms[1] == 'w' ? REMOTE_PROT_W : 0u) |
                      (record.perms[2] == 'x' ? REMOTE_PROT_X : 0u);
        found = 1;
        break;
    }
    fclose(maps);
    return found;
}

/* 1: installed, 0: unchanged/restored, -1: rollback could not be proven. */
static int manual_map_patch_hook(mm_remote *remote, pid_t pid, int mem_fd,
                                 uintptr_t hook) {
    uint8_t jump[16];
    uint8_t previous[sizeof(jump)];
    uint8_t verify[sizeof(jump)];
    unsigned original_protection = 0;
    const uintptr_t target = find_silent_target(pid, mem_fd);
    const uintptr_t page = target & ~(uintptr_t)4095u;
    if (!target) return 0;
    if (target - page > 4096u - sizeof(jump)) {
        fprintf(stderr, "manual map: hook crosses a page boundary\n");
        return 0;
    }
    if (!mm_mapping_protection(pid, target, sizeof(jump),
                               &original_protection) ||
        !(original_protection & REMOTE_PROT_R))
        return 0;
    memset(jump, 0, sizeof(jump));
    memcpy(jump, k_arm64_jump, sizeof(k_arm64_jump));
    memcpy(jump + 4, k_arm64_branch, sizeof(k_arm64_branch));
    memcpy(jump + 8, &hook, sizeof(hook));
    if (remote_read(pid, mem_fd, target, previous, sizeof(previous)) !=
        (ssize_t)sizeof(previous))
        return 0;
    if (!mm_remote_mprotect(remote, page, 4096u,
                            REMOTE_PROT_R | REMOTE_PROT_W))
        return 0;
    if (!mm_remote_write(remote, target, jump, sizeof(jump)) ||
        remote_read(pid, mem_fd, target, verify, sizeof(verify)) !=
            (ssize_t)sizeof(verify) ||
        memcmp(verify, jump, sizeof(jump)) != 0 ||
        !mm_remote_mprotect(remote, page, 4096u, original_protection)) {
        const int restored = mm_remote_write(remote, target, previous,
                                              sizeof(previous));
        const int protected = mm_remote_mprotect(remote, page, 4096u,
                                                 original_protection);
        if (!restored || !protected) return -1;
        return 0;
    }
    printf("manual_map hook target=0x%llx destination=0x%llx\n",
           (unsigned long long)target, (unsigned long long)hook);
    return 1;
}

/* Mask the running injector: unlink its path and zero /proc/self/cmdline.
 * The mapped executable stays alive through its open image; ps shows an
 * empty command for this pid for the remaining lifetime. */
static void self_delete(char *path) {
    int fd;
    if (path && path[0] == '/') (void)unlink(path);
    fd = open("/proc/self/cmdline", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        const char blank[256] = {0};
        (void)write(fd, blank, sizeof(blank));
        close(fd);
    }
}

/* Zero the anonymous image of a stopped process and drop it to RW.
 * Only valid while the target is stopped: live code would fault. */
static int scrub_region(pid_t pid, uintptr_t base, unsigned long size) {
    mm_remote remote;
    struct user_regs_struct saved, current;
    uint8_t *zeros;
    uintptr_t scratch;
    int attached = 0;
    int mem_fd = -1;
    int ok = 0;
    size_t offset = 0;
    memset(&remote, 0, sizeof(remote));
    remote.pid = pid;
    if (!size || base > UINTPTR_MAX - size) return 0;
    if (!attach_target(pid)) return 0;
    attached = 1;
    {
        char mem_path[64];
        snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)pid);
        mem_fd = open(mem_path, O_RDWR | O_CLOEXEC);
    }
    remote.mem_fd = mem_fd;
    if (mem_fd < 0 || ptrace(PTRACE_GETREGS, pid, 0, &saved) != 0) goto done;
    {
        module_record libc = {0};
        if (!find_module(pid, "/libc.so", &libc)) goto done;
        remote.syscall_gadget = find_syscall_ret(pid, mem_fd, libc.path);
        if (!remote.syscall_gadget) goto done;
    }
    {
        const uintptr_t bootstrap = (uintptr_t)saved.rsp - 8u;
        uint8_t slot[8];
        if (saved.rsp < 8u) goto done;
        if (remote_read(pid, mem_fd, bootstrap, slot, sizeof(slot)) !=
            (ssize_t)sizeof(slot))
            goto done;
        if (!remote_syscall(pid, mem_fd, remote.syscall_gadget, bootstrap, 0u,
                            &saved, SYS_mmap, 0u, REMOTE_PAGE_SIZE,
                            REMOTE_PROT_R | REMOTE_PROT_W | REMOTE_PROT_X,
                            REMOTE_MAP_PRIVATE | REMOTE_MAP_ANONYMOUS,
                            (unsigned long)-1, 0u, &current))
            goto done;
        (void)remote_write(pid, mem_fd, bootstrap, slot, sizeof(slot));
        scratch = (uintptr_t)current.rax;
        if (!scratch) goto done;
        remote.stack = scratch + REMOTE_STACK_OFFSET;
        remote.trap = scratch + REMOTE_TRAP_OFFSET + 1u;
        remote.registers = current;
    }
    zeros = (uint8_t *)calloc(1, 0x10000u);
    if (!zeros) goto done;
    while (offset < size) {
        const size_t room = size - offset < 0x10000u ? size - offset : 0x10000u;
        if (remote_write(pid, mem_fd, base + offset, zeros, room) !=
            (ssize_t)room)
            break;
        offset += room;
    }
    free(zeros);
    ok = offset == size;
    if (ok)
        ok = mm_remote_mprotect(&remote, base, size, 3u);
done:
    if (attached) {
        (void)ptrace(PTRACE_SETREGS, pid, 0, &saved);
        (void)ptrace(PTRACE_DETACH, pid, 0, 0);
    }
    if (mem_fd >= 0) close(mem_fd);
    return ok;
}

static int manual_map(pid_t pid, const char *library, uint64_t hook_rva,
                      int wipe_self, char *argv0) {
    elf_map_image image;
    mm_context context;
    mm_remote remote;
    uint8_t *bytes = NULL;
    struct user_regs_struct saved = {0}, ignored;
    uintptr_t scratch = 0;
    uintptr_t base = 0;
    uintptr_t hook = 0;
    int mem_fd = -1;
    int attached = 0;
    int ok = 0;
    int image_referenced = 0;

    if (wipe_self) self_delete(argv0);
    memset(&image, 0, sizeof(image));
    memset(&context, 0, sizeof(context));
    memset(&remote, 0, sizeof(remote));
    if (!manual_map_setup(pid, library, &image, &bytes, &remote, &context,
                          &scratch, &saved, &mem_fd, &attached))
        goto done;

    if (!hook_rva)
        hook_rva = elf_map_lookup_symbol(&image, "hook_owsv", NULL);
    if (!hook_rva) {
        fprintf(stderr, "manual map: hook_owsv missing from .symtab; "
                        "rebuild the helper without stripping\n");
        goto done;
    }
    if (hook_rva >= image.image_size ||
        !(elf_map_protection_at(&image, hook_rva) & REMOTE_PROT_X)) {
        fprintf(stderr, "manual map: hook RVA is outside executable image\n");
        goto done;
    }
    /* RW first: no page is writable and executable at the same time. */
    base = mm_remote_mmap_prot(&remote, (unsigned long)image.image_size, 3ul);
    if (!base || base > UINTPTR_MAX - image.image_size) {
        fprintf(stderr, "manual map: remote mmap failed\n");
        goto done;
    }
    if (!elf_map_relocate(&image, base, mm_resolve, &context)) {
        fprintf(stderr, "manual map: %s\n", image.error);
        goto done;
    }
    if (!manual_map_write_image(&remote, &image, base)) {
        fprintf(stderr, "manual map: remote image write failed\n");
        goto done;
    }
    if (!manual_map_protect(&remote, &image, base)) {
        fprintf(stderr, "manual map: remote mprotect failed\n");
        goto done;
    }
    hook = base + (uintptr_t)hook_rva;
    /* Patching ufv.owsv into the anonymous image faults inside libhoudini:
     * the translator does not build a code map for it, and execution lands
     * on its 0xdead0000 sentinel.  Keep this path opt-in for experiments;
     * the production route stays NativeBridgeLoadLibrary. */
    if (getenv("SO2_MANUAL_PATCH")) {
        const int patch_status = manual_map_patch_hook(&remote, pid, mem_fd, hook);
        image_referenced = patch_status != 0;
        if (patch_status <= 0) {
            fprintf(stderr, "manual map: hook patch failed%s\n",
                    patch_status < 0 ? "; image retained" : "");
            goto done;
        }
    }
    ok = 1;

done:
    if (attached) {
        if (remote.registers_saved && remote.syscall_gadget) {
            remote.registers = saved;
            if (!ok && base && !image_referenced &&
                (!mm_remote_syscall(&remote, SYS_munmap, base,
                                     (unsigned long)image.image_size,
                                     0ul, 0ul, 0ul, 0ul, &ignored) ||
                 (long)ignored.rax != 0))
                fprintf(stderr, "manual map: image rollback failed\n");
            if (scratch &&
                (!mm_remote_syscall(&remote, SYS_munmap, scratch,
                                     REMOTE_PAGE_SIZE, 0ul, 0ul, 0ul, 0ul,
                                     &ignored) || (long)ignored.rax != 0)) {
                fprintf(stderr, "manual map: scratch cleanup failed\n");
                ok = 0;
            }
        }
        if (remote.registers_saved &&
            ptrace(PTRACE_SETREGS, pid, 0, &saved) != 0) {
            fprintf(stderr, "manual map: register restore failed\n");
            ok = 0;
        }
        if (ptrace(PTRACE_DETACH, pid, 0, 0) != 0) {
            fprintf(stderr, "manual map: detach failed\n");
            ok = 0;
        }
    }
    if (ok)
        printf("manual_map ok base=0x%llx size=0x%llx hook=0x%llx patch=%d "
               "imports=%u weak=%u relative=%u needed=%u lookups=%u "
               "execution_verified=0 status=staged\n",
               (unsigned long long)base, (unsigned long long)image.image_size,
               (unsigned long long)hook, getenv("SO2_MANUAL_PATCH") != NULL,
               image.resolved_imports, image.weak_imports,
               image.relative_fixups, context.needed_count, context.lookups);
    if (mem_fd >= 0) close(mem_fd);
    free(bytes);
    elf_map_free(&image);
    return ok;
}

/* Read-only import probe. It never attaches, allocates, patches, or calls code
 * in the target; the chosen base exists only in the local relocation buffer. */
static int probe_manual_imports(pid_t pid, const char *library) {
    FILE *stream = fopen(library, "rb");
    elf_map_image image;
    mm_context context;
    uint8_t *bytes = NULL;
    long length = 0;
    int ok = 0;
    char mem_path[64];
    memset(&image, 0, sizeof(image));
    memset(&context, 0, sizeof(context));
    context.pid = pid;
    context.mem_fd = -1;
    if (!stream) {
        fprintf(stderr, "probe-map: cannot open %s: %s\n", library,
                strerror(errno));
        return 0;
    }
    if (fseek(stream, 0, SEEK_END) != 0 ||
        (length = ftell(stream)) <= 0 || length > (long)(64u << 20) ||
        fseek(stream, 0, SEEK_SET) != 0) {
        fprintf(stderr, "probe-map: invalid ELF size\n");
        goto done;
    }
    bytes = (uint8_t *)malloc((size_t)length);
    if (!bytes || fread(bytes, 1, (size_t)length, stream) != (size_t)length) {
        fprintf(stderr, "probe-map: cannot read ELF\n");
        goto done;
    }
    if (!elf_map_parse(&image, bytes, (size_t)length, library) ||
        !elf_map_layout(&image)) {
        fprintf(stderr, "probe-map: %s\n", image.error);
        goto done;
    }
    for (unsigned index = 0; index < image.needed_count; ++index) {
        const char *name = elf_map_needed(&image, index);
        if (!name) {
            fprintf(stderr, "probe-map: invalid dependency name\n");
            goto done;
        }
        snprintf(context.needed[index], sizeof(context.needed[index]),
                 "%s", name);
    }
    context.needed_count = image.needed_count;
    snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)pid);
    context.mem_fd = open(mem_path, O_RDONLY | O_CLOEXEC);
    if (context.mem_fd < 0) {
        fprintf(stderr, "probe-map: cannot read target memory: %s\n",
                strerror(errno));
        goto done;
    }
    if (!elf_map_relocate(&image, (uintptr_t)0x700000000000ull,
                          mm_resolve, &context)) {
        fprintf(stderr, "probe-map: %s\n", image.error);
        goto done;
    }
    printf("probe_map ok pid=%ld image=%zu needed=%u relocations=%zu "
           "imports=%u weak=%u relative=%u initializers=%llu "
           "execution_verified=0\n",
           (long)pid, image.image_size, image.needed_count,
           image.reloc_count, image.resolved_imports,
           image.weak_imports, image.relative_fixups,
           (unsigned long long)(image.init_fn != 0) +
               (unsigned long long)(image.init_array_size / sizeof(uintptr_t)));
    ok = 1;
done:
    if (context.mem_fd >= 0) close(context.mem_fd);
    fclose(stream);
    free(bytes);
    elf_map_free(&image);
    return ok;
}

static int detach_tracee_via_tracer(pid_t tracer_pid, pid_t tracee_pid) {
    module_record tracer_libc = {0};
    if (!find_module(tracer_pid, "/libc.so", &tracer_libc)) {
        fprintf(stderr, "tracer libc mapping not found\n");
        return 0;
    }
    if (!attach_target(tracer_pid)) {
        fprintf(stderr, "cannot attach tracer pid=%ld: %s\n",
                (long)tracer_pid, strerror(errno));
        return 0;
    }
    int ok = 0;
    int mem_fd = -1;
    struct user_regs_struct saved;
    struct user_regs_struct result;
    memset(&saved, 0, sizeof(saved));
    memset(&result, 0, sizeof(result));
    char mem_path[64];
    snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)tracer_pid);
    mem_fd = open(mem_path, O_RDWR | O_CLOEXEC);
    if (ptrace(PTRACE_GETREGS, tracer_pid, 0, &saved) != 0) {
        fprintf(stderr, "cannot read tracer registers: %s\n", strerror(errno));
        goto done;
    }
    const uintptr_t syscall_gadget = find_syscall_ret(
        tracer_pid, mem_fd, tracer_libc.path);
    if (!syscall_gadget || saved.rsp < 32u) {
        fprintf(stderr, "tracer syscall instruction not found\n");
        goto done;
    }
    const uintptr_t status_address = (uintptr_t)saved.rsp - 16u;
    uint8_t saved_stack[16];
    if (remote_read(tracer_pid, mem_fd, status_address, saved_stack,
                    sizeof(saved_stack)) != (ssize_t)sizeof(saved_stack)) {
        fprintf(stderr, "cannot save tracer stack slot\n");
        goto done;
    }
    struct user_regs_struct stop_result;
    memset(&stop_result, 0, sizeof(stop_result));
    if (!remote_syscall(tracer_pid, mem_fd, syscall_gadget,
                        status_address - 8u, 0u, &saved, SYS_ptrace,
                        PTRACE_INTERRUPT, (unsigned long)tracee_pid,
                        0u, 0u, 0u, 0u, &stop_result) ||
        (long)stop_result.rax != 0) {
        fprintf(stderr, "remote PTRACE_INTERRUPT returned %ld; using SIGSTOP\n",
                (long)stop_result.rax);
        if (kill(tracee_pid, SIGSTOP) != 0) {
            fprintf(stderr, "cannot interrupt or stop tracee: %s\n",
                    strerror(errno));
            goto restore_stack;
        }
        stop_result = saved;
    }
    for (int attempt = 0; attempt < 100 && !target_is_stopped(tracee_pid);
         ++attempt) {
        usleep(10000);
    }
    if (target_is_stopped(tracee_pid) &&
        remote_syscall(tracer_pid, mem_fd, syscall_gadget,
                       status_address - 8u, 0u, &stop_result, SYS_ptrace,
                       PTRACE_DETACH, (unsigned long)tracee_pid,
                       0u, SIGSTOP, 0u, 0u, &result) &&
        (long)result.rax == 0) {
        printf("released tracee pid=%ld from tracer pid=%ld\n",
               (long)tracee_pid, (long)tracer_pid);
        ok = 1;
        goto restore_stack;
    }
    if (!remote_syscall(tracer_pid, mem_fd, syscall_gadget,
                        status_address - 8u, 0u, &stop_result, SYS_wait4,
                        (unsigned long)tracee_pid, (unsigned long)status_address,
                        0u, 0u, 0u, 0u, &result) ||
        (long)result.rax != (long)tracee_pid) {
        fprintf(stderr, "remote wait4 did not collect tracee stop: %ld\n",
                (long)result.rax);
        goto restore_stack;
    }
    if (!remote_syscall(tracer_pid, mem_fd, syscall_gadget,
                        status_address - 8u, 0u, &result, SYS_ptrace,
                        PTRACE_DETACH, (unsigned long)tracee_pid,
                        0u, SIGSTOP, 0u, 0u, &result)) {
        fprintf(stderr, "remote PTRACE_DETACH syscall failed\n");
        goto restore_stack;
    }
    if ((long)result.rax != 0) {
        fprintf(stderr, "remote PTRACE_DETACH returned %ld\n", (long)result.rax);
        goto restore_stack;
    }
    printf("released tracee pid=%ld from tracer pid=%ld\n",
           (long)tracee_pid, (long)tracer_pid);
    ok = 1;

restore_stack:
    (void)remote_write(tracer_pid, mem_fd, status_address, saved_stack,
                       sizeof(saved_stack));

done:
    (void)ptrace(PTRACE_SETREGS, tracer_pid, 0, &saved);
    if (ptrace(PTRACE_DETACH, tracer_pid, 0, ok ? SIGSTOP : 0) != 0) {
        fprintf(stderr, "tracer detach failed: %s\n", strerror(errno));
        ok = 0;
    }
    if (mem_fd >= 0) close(mem_fd);
    return ok;
}

static int attach_tracee_via_tracer(pid_t tracer_pid, pid_t tracee_pid) {
    module_record tracer_libc = {0};
    if (!find_module(tracer_pid, "/libc.so", &tracer_libc)) {
        fprintf(stderr, "tracer libc mapping not found\n");
        return 0;
    }
    if (target_tracer_pid(tracee_pid) != 0) {
        fprintf(stderr, "tracee already has a tracer\n");
        return 0;
    }
    if (!attach_target(tracer_pid)) {
        fprintf(stderr, "cannot attach tracer pid=%ld: %s\n",
                (long)tracer_pid, strerror(errno));
        return 0;
    }

    int ok = 0;
    int mem_fd = -1;
    struct user_regs_struct saved;
    struct user_regs_struct result;
    memset(&saved, 0, sizeof(saved));
    memset(&result, 0, sizeof(result));
    char mem_path[64];
    snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)tracer_pid);
    mem_fd = open(mem_path, O_RDWR | O_CLOEXEC);
    if (mem_fd < 0 || ptrace(PTRACE_GETREGS, tracer_pid, 0, &saved) != 0) {
        fprintf(stderr, "cannot prepare tracer registers: %s\n", strerror(errno));
        goto done;
    }
    const uintptr_t syscall_gadget = find_syscall_ret(
        tracer_pid, mem_fd, tracer_libc.path);
    if (!syscall_gadget || saved.rsp < 32u) {
        fprintf(stderr, "tracer syscall instruction not found\n");
        goto done;
    }
    const uintptr_t scratch_address = (uintptr_t)saved.rsp - 16u;
    uint8_t saved_stack[16];
    if (remote_read(tracer_pid, mem_fd, scratch_address, saved_stack,
                    sizeof(saved_stack)) != (ssize_t)sizeof(saved_stack)) {
        fprintf(stderr, "cannot save tracer stack slot\n");
        goto done;
    }
    if (!remote_syscall(tracer_pid, mem_fd, syscall_gadget,
                        scratch_address - 8u, 0u, &saved, SYS_ptrace,
                        PTRACE_ATTACH, (unsigned long)tracee_pid,
                        0u, 0u, 0u, 0u, &result) ||
        (long)result.rax != 0) {
        fprintf(stderr, "remote PTRACE_ATTACH returned %ld\n", (long)result.rax);
        goto restore_stack;
    }
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (target_tracer_pid(tracee_pid) == tracer_pid) {
            ok = 1;
            break;
        }
        usleep(10000);
    }
    if (!ok) {
        fprintf(stderr, "tracee did not accept restored tracer\n");
        goto restore_stack;
    }

    struct user_regs_struct wait_result;
    memset(&wait_result, 0, sizeof(wait_result));
    if (!remote_syscall(tracer_pid, mem_fd, syscall_gadget,
                        scratch_address - 8u, 0u, &result, SYS_wait4,
                        (unsigned long)tracee_pid,
                        (unsigned long)scratch_address, 0u, 0u, 0u, 0u,
                        &wait_result) ||
        (long)wait_result.rax != (long)tracee_pid) {
        fprintf(stderr, "restored tracer wait4 returned %ld\n",
                (long)wait_result.rax);
        ok = 0;
        goto restore_stack;
    }
    struct user_regs_struct continue_result;
    memset(&continue_result, 0, sizeof(continue_result));
    if (!remote_syscall(tracer_pid, mem_fd, syscall_gadget,
                        scratch_address - 8u, 0u, &wait_result, SYS_ptrace,
                        PTRACE_CONT, (unsigned long)tracee_pid,
                        0u, 0u, 0u, 0u, &continue_result) ||
        (long)continue_result.rax != 0) {
        fprintf(stderr, "restored tracer PTRACE_CONT returned %ld\n",
                (long)continue_result.rax);
        ok = 0;
        goto restore_stack;
    }
    printf("restored and resumed tracee pid=%ld with tracer pid=%ld\n",
           (long)tracee_pid, (long)tracer_pid);

restore_stack:
    (void)remote_write(tracer_pid, mem_fd, scratch_address, saved_stack,
                       sizeof(saved_stack));

done:
    (void)ptrace(PTRACE_SETREGS, tracer_pid, 0, &saved);
    if (ptrace(PTRACE_DETACH, tracer_pid, 0, ok ? SIGCONT : 0) != 0) {
        fprintf(stderr, "tracer detach failed: %s\n", strerror(errno));
        ok = 0;
    }
    if (mem_fd >= 0) close(mem_fd);
    return ok;
}

static int probe_silent_target(pid_t pid) {
    char mem_path[64];
    snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)pid);
    const int mem_fd = open(mem_path, O_RDONLY | O_CLOEXEC);
    const uintptr_t target = find_silent_target(pid, mem_fd);
    if (mem_fd >= 0) close(mem_fd);
    if (!target) return 0;
    printf("verified %s target=0x%llx\n",
           g_assets_mode ? "asset ExecuteTasks" : "ufv.owsv",
           (unsigned long long)target);
    return 1;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "--probe-map") == 0) {
        char *end = NULL;
        errno = 0;
        const unsigned long pid = strtoul(argv[2], &end, 10);
        if (errno || !end || *end || pid < 2u || pid > INT_MAX ||
            !valid_library_path(argv[3]))
            return 64;
        return probe_manual_imports((pid_t)pid, argv[3]) ? 0 : 1;
    }
#if !defined(SO2_MANUAL_ONLY)
    if (argc == 4 && strcmp(argv[1], "--assets") == 0) {
        char *end = NULL;
        errno = 0;
        unsigned long pid = strtoul(argv[2], &end, 10);
        if (errno || !end || *end || pid < 2 || pid > INT_MAX || !valid_library_path(argv[3])) return 64;
        g_assets_mode = 1;
        return inject((pid_t)pid, argv[3]) ? 0 : 1;
    }
#endif
    if (argc == 3 && strcmp(argv[1], "--probe-assets") == 0) {
        char *end = NULL;
        errno = 0;
        unsigned long pid = strtoul(argv[2], &end, 10);
        if (errno || !end || *end || pid < 2 || pid > INT_MAX) return 64;
        g_assets_mode = 1;
        return probe_silent_target((pid_t)pid) ? 0 : 1;
    }
    if (argc == 3 && strcmp(argv[1], "--probe-target") == 0) {
        char *end = NULL;
        errno = 0;
        const unsigned long pid = strtoul(argv[2], &end, 10);
        if (errno || !end || *end || pid < 2u || pid > INT_MAX) {
            fprintf(stderr, "invalid target pid\n");
            return 64;
        }
        return probe_silent_target((pid_t)pid) ? 0 : 1;
    }
    if (argc == 4 && strcmp(argv[1], "--detach-trace") == 0) {
        char *tracer_end = NULL;
        char *tracee_end = NULL;
        errno = 0;
        const unsigned long tracer = strtoul(argv[2], &tracer_end, 10);
        const unsigned long tracee = strtoul(argv[3], &tracee_end, 10);
        if (errno || !tracer_end || *tracer_end || !tracee_end || *tracee_end ||
            tracer < 2u || tracee < 2u || tracer > INT_MAX || tracee > INT_MAX) {
            fprintf(stderr, "invalid tracer or tracee pid\n");
            return 64;
        }
        return detach_tracee_via_tracer((pid_t)tracer, (pid_t)tracee) ? 0 : 1;
    }
    if (argc == 4 && strcmp(argv[1], "--attach-trace") == 0) {
        char *tracer_end = NULL;
        char *tracee_end = NULL;
        errno = 0;
        const unsigned long tracer = strtoul(argv[2], &tracer_end, 10);
        const unsigned long tracee = strtoul(argv[3], &tracee_end, 10);
        if (errno || !tracer_end || *tracer_end || !tracee_end || *tracee_end ||
            tracer < 2u || tracee < 2u || tracer > INT_MAX || tracee > INT_MAX) {
            fprintf(stderr, "invalid tracer or tracee pid\n");
            return 64;
        }
        return attach_tracee_via_tracer((pid_t)tracer, (pid_t)tracee) ? 0 : 1;
    }
    if (argc >= 4 && strcmp(argv[1], "--manual-map") == 0) {
        char *pid_end = NULL;
        int wipe = 0;
        int argument = 4;
        uint64_t requested_rva = 0;
        errno = 0;
        const unsigned long map_pid = strtoul(argv[2], &pid_end, 10);
        if (argc > 4 && strcmp(argv[4], "--keep-self") == 0) {
            wipe = 0;
            argument = 5;
        } else if (argc > 4 && strcmp(argv[4], "--wipe-self") == 0) {
            wipe = 1;
            argument = 5;
        }
        if (argc > argument + 1) return 64;
        if (argc > argument) {
            char *rva_end = NULL;
            requested_rva = strtoull(argv[argument], &rva_end, 0);
            if (!rva_end || *rva_end) requested_rva = 0;
        }
        if (errno || !pid_end || *pid_end || map_pid < 2u ||
            map_pid > INT_MAX ||
            !(strcmp(argv[3], "-") == 0 || valid_library_path(argv[3]))) {
            fprintf(stderr, "invalid pid or library path\n");
            return 64;
        }
        return manual_map((pid_t)map_pid, argv[3], requested_rva, wipe,
                          argv[0]) ? 0 : 1;
    }
#if !defined(SO2_MANUAL_ONLY)
    if (argc == 5 && strcmp(argv[1], "--boot") == 0) {
        char *pid_end = NULL, *base_end = NULL;
        errno = 0;
        const unsigned long boot_pid = strtoul(argv[2], &pid_end, 10);
        g_boot_helper_base = (uintptr_t)strtoull(argv[4], &base_end, 0);
        if (errno || !pid_end || *pid_end || !base_end || *base_end ||
            boot_pid < 2u || boot_pid > INT_MAX || !g_boot_helper_base ||
            !valid_library_path(argv[3])) {
            fprintf(stderr, "invalid boot arguments\n");
            return 64;
        }
        return inject((pid_t)boot_pid, argv[3]) ? 0 : 1;
    }
#endif
    if (argc == 5 && strcmp(argv[1], "--scrub") == 0) {
        char *pid_end = NULL, *base_end = NULL, *size_end = NULL;
        errno = 0;
        const unsigned long scrub_pid = strtoul(argv[2], &pid_end, 10);
        const uintptr_t scrub_base = (uintptr_t)strtoull(argv[3], &base_end, 0);
        const unsigned long scrub_size =
            (unsigned long)strtoull(argv[4], &size_end, 0);
        if (errno || !pid_end || *pid_end || !base_end || *base_end ||
            !size_end || *size_end || scrub_pid < 2u ||
            scrub_pid > INT_MAX || !scrub_base || !scrub_size) {
            fprintf(stderr, "invalid scrub arguments\n");
            return 64;
        }
        return scrub_region((pid_t)scrub_pid, scrub_base, scrub_size) ? 0 : 1;
    }
#if defined(SO2_MANUAL_ONLY)
    fprintf(stderr,
            "usage: %s --manual-map <pid> <path|-> [--wipe-self|--keep-self] [rva]\n"
            "       %s --probe-map <pid> </absolute/path/helper.so>\n"
            "       %s --probe-target <pid>\n"
            "       %s --detach-trace <tracer-pid> <tracee-pid>\n"
            "       %s --attach-trace <tracer-pid> <tracee-pid>\n",
            argv[0], argv[0], argv[0], argv[0], argv[0]);
    return 64;
#else
    if (argc != 3) {
        fprintf(stderr,
                "usage: %s <pid> </absolute/path/helper.so>\n"
                "       %s --manual-map <pid> <path|-> [--wipe-self|--keep-self] [rva]\n"
                "       %s --scrub <pid> <base> <size>\n"
                "       %s --probe-target <pid>\n"
                "       %s --probe-map <pid> </absolute/path/helper.so>\n"
                "       %s --detach-trace <tracer-pid> <tracee-pid>\n"
                "       %s --attach-trace <tracer-pid> <tracee-pid>\n",
                argv[0], argv[0], argv[0], argv[0], argv[0], argv[0],
                argv[0]);
        return 64;
    }
    char *end = NULL;
    errno = 0;
    const unsigned long parsed = strtoul(argv[1], &end, 10);
    if (errno || !end || *end || parsed < 2u || parsed > INT_MAX ||
        !valid_library_path(argv[2])) {
        fprintf(stderr, "invalid pid or library path\n");
        return 64;
    }
    return inject((pid_t)parsed, argv[2]) ? 0 : 1;
#endif
}
