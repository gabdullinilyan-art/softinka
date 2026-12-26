"""Load the latest build into HD-Player using a unique generation copy.

Usage: python inject.py [path/to/so2_cheat_v125.dll]
Each so2_cheat_run<N>.dll uses the existing Local\\SO2CheatGen handoff.
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import glob
import os
import re
import shutil
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
RUN_DIR = os.path.join(ROOT, "dist", "runs")
SIZE_T = ctypes.c_size_t
LPVOID = ctypes.c_void_p
HMODULE = wt.HMODULE
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
PROCESS_INJECTION_RIGHTS = 0x0002 | 0x0400 | 0x0008 | 0x0020 | 0x0010
LIST_MODULES_ALL = 0x03
WAIT_OBJECT_0, WAIT_TIMEOUT, WAIT_FAILED = 0, 258, 0xFFFFFFFF

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)


def signature(library, name, result, *arguments):
    function = getattr(library, name)
    function.restype = result
    function.argtypes = list(arguments)
    return function


signature(k32, "OpenProcess", wt.HANDLE, wt.DWORD, wt.BOOL, wt.DWORD)
signature(k32, "CloseHandle", wt.BOOL, wt.HANDLE)
signature(k32, "QueryFullProcessImageNameW", wt.BOOL, wt.HANDLE, wt.DWORD,
          wt.LPWSTR, ctypes.POINTER(wt.DWORD))
signature(k32, "VirtualAllocEx", LPVOID, wt.HANDLE, LPVOID, SIZE_T, wt.DWORD, wt.DWORD)
signature(k32, "VirtualFreeEx", wt.BOOL, wt.HANDLE, LPVOID, SIZE_T, wt.DWORD)
signature(k32, "WriteProcessMemory", wt.BOOL, wt.HANDLE, LPVOID, LPVOID, SIZE_T,
          ctypes.POINTER(SIZE_T))
signature(k32, "GetModuleHandleW", HMODULE, wt.LPCWSTR)
signature(k32, "GetModuleHandleExW", wt.BOOL, wt.DWORD, LPVOID, ctypes.POINTER(HMODULE))
signature(k32, "GetModuleFileNameW", wt.DWORD, HMODULE, wt.LPWSTR, wt.DWORD)
signature(k32, "GetProcAddress", LPVOID, HMODULE, wt.LPCSTR)
signature(k32, "CreateRemoteThread", wt.HANDLE, wt.HANDLE, LPVOID, SIZE_T,
          LPVOID, LPVOID, wt.DWORD, ctypes.POINTER(wt.DWORD))
signature(k32, "WaitForSingleObject", wt.DWORD, wt.HANDLE, wt.DWORD)
signature(k32, "GetExitCodeThread", wt.BOOL, wt.HANDLE, ctypes.POINTER(wt.DWORD))
signature(psapi, "EnumProcesses", wt.BOOL, ctypes.POINTER(wt.DWORD), wt.DWORD,
          ctypes.POINTER(wt.DWORD))
signature(psapi, "EnumProcessModulesEx", wt.BOOL, wt.HANDLE, ctypes.POINTER(HMODULE),
          wt.DWORD, ctypes.POINTER(wt.DWORD), wt.DWORD)
signature(psapi, "GetModuleFileNameExW", wt.DWORD, wt.HANDLE, HMODULE,
          wt.LPWSTR, wt.DWORD)


def winerror(operation):
    code = ctypes.get_last_error()
    return OSError(code, f"{operation}: {ctypes.FormatError(code).strip()}")


def select_source(explicit=None):
    if explicit:
        path = os.path.abspath(explicit)
        if not os.path.isfile(path):
            raise FileNotFoundError(path)
        return path
    candidates = []
    for path in glob.glob(os.path.join(ROOT, "build", "Release", "so2_cheat_v*.dll")):
        match = re.fullmatch(r"so2_cheat_v(\d+)([a-zA-Z]*)\.dll", os.path.basename(path))
        if match:
            candidates.append(((int(match[1]), match[2].lower()), path))
    if candidates:
        return max(candidates)[1]
    for path in (os.path.join(ROOT, "build", "Release", "so2_cheat.dll"),
                 os.path.join(ROOT, "dist", "so2_cheat.dll")):
        if os.path.isfile(path):
            return path
    raise FileNotFoundError("No built so2_cheat DLL found; pass its path explicitly")


def next_run_path(source):
    os.makedirs(RUN_DIR, exist_ok=True)
    number = 0
    for path in glob.glob(os.path.join(RUN_DIR, "so2_cheat_run*.dll")):
        match = re.fullmatch(r"so2_cheat_run(\d+)\.dll", os.path.basename(path))
        if match:
            number = max(number, int(match[1]))
    while True:
        number += 1
        destination = os.path.join(RUN_DIR, f"so2_cheat_run{number}.dll")
        try:
            descriptor = os.open(destination, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        except FileExistsError:
            continue
        os.close(descriptor)
        try:
            shutil.copy2(source, destination)
        except Exception:
            os.remove(destination)
            raise
        return destination, number


def find_pid(name="HD-Player.exe"):
    capacity = 1024
    while True:
        processes = (wt.DWORD * capacity)()
        used = wt.DWORD()
        if not psapi.EnumProcesses(processes, ctypes.sizeof(processes), ctypes.byref(used)):
            raise winerror("EnumProcesses")
        if used.value < ctypes.sizeof(processes):
            break
        capacity *= 2
    for pid in processes[:used.value // ctypes.sizeof(wt.DWORD)]:
        if not pid:
            continue
        process = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
        if not process:
            continue
        try:
            path = ctypes.create_unicode_buffer(32768)
            length = wt.DWORD(len(path))
            if k32.QueryFullProcessImageNameW(process, 0, path, ctypes.byref(length)):
                if os.path.basename(path.value).casefold() == name.casefold():
                    return pid
        finally:
            k32.CloseHandle(process)
    return None


def modules(process):
    capacity = 256
    for _ in range(5):
        handles = (HMODULE * capacity)()
        used = wt.DWORD()
        if not psapi.EnumProcessModulesEx(process, handles, ctypes.sizeof(handles),
                                          ctypes.byref(used), LIST_MODULES_ALL):
            raise winerror("EnumProcessModulesEx")
        if used.value <= ctypes.sizeof(handles):
            result = []
            for module in handles[:used.value // ctypes.sizeof(HMODULE)]:
                path = ctypes.create_unicode_buffer(32768)
                length = psapi.GetModuleFileNameExW(process, module, path, len(path))
                if length and length < len(path):
                    result.append((module, path.value))
            return result
        capacity = used.value // ctypes.sizeof(HMODULE) + 64
    raise RuntimeError("Remote module list kept changing")


def remote_load_library(process):
    kernel = k32.GetModuleHandleW("kernel32.dll")
    if not kernel:
        raise winerror("GetModuleHandleW")
    address = k32.GetProcAddress(kernel, b"LoadLibraryW")
    if not address:
        raise winerror("GetProcAddress(LoadLibraryW)")
    owner = HMODULE()
    # FROM_ADDRESS | UNCHANGED_REFCOUNT: handle forwarded KernelBase exports too.
    if not k32.GetModuleHandleExW(0x0004 | 0x0002, address, ctypes.byref(owner)):
        raise winerror("GetModuleHandleExW")
    path = ctypes.create_unicode_buffer(32768)
    if not k32.GetModuleFileNameW(owner, path, len(path)):
        raise winerror("GetModuleFileNameW")
    offset = address - owner.value
    name = os.path.basename(path.value).casefold()
    for base, module_path in modules(process):
        if os.path.basename(module_path).casefold() == name:
            return base + offset
    raise RuntimeError(f"LoadLibraryW owner {name} is absent in the target process")


def normalized_path(path):
    if path.startswith("\\\\?\\"):
        path = path[4:]
    return os.path.normcase(os.path.abspath(path))


def inject(pid, dll_path):
    if ctypes.sizeof(LPVOID) != 8:
        raise RuntimeError("Use 64-bit Python for the 64-bit HD-Player process")
    process = k32.OpenProcess(PROCESS_INJECTION_RIGHTS, False, pid)
    if not process:
        raise winerror(f"OpenProcess({pid})")
    remote = None
    thread = None
    thread_finished = False
    try:
        load_library = remote_load_library(process)
        path_buffer = ctypes.create_unicode_buffer(os.path.abspath(dll_path))
        byte_count = ctypes.sizeof(path_buffer)
        remote = k32.VirtualAllocEx(process, None, byte_count, 0x3000, 0x04)
        if not remote:
            raise winerror("VirtualAllocEx")
        written = SIZE_T()
        if not k32.WriteProcessMemory(process, remote, path_buffer, byte_count,
                                       ctypes.byref(written)):
            raise winerror("WriteProcessMemory")
        if written.value != byte_count:
            raise RuntimeError(f"Incomplete DLL path write: {written.value}/{byte_count}")
        thread_id = wt.DWORD()
        thread = k32.CreateRemoteThread(process, None, 0, load_library, remote, 0,
                                         ctypes.byref(thread_id))
        if not thread:
            raise winerror("CreateRemoteThread")
        wait = k32.WaitForSingleObject(thread, 30000)
        if wait == WAIT_TIMEOUT:
            raise TimeoutError("LoadLibraryW still running after 30 seconds; remote path retained")
        if wait == WAIT_FAILED:
            raise winerror("WaitForSingleObject; remote path retained")
        if wait != WAIT_OBJECT_0:
            raise RuntimeError(f"Unexpected thread wait result {wait}; remote path retained")
        thread_finished = True
        exit_code = wt.DWORD()
        if not k32.GetExitCodeThread(thread, ctypes.byref(exit_code)):
            raise winerror("GetExitCodeThread")
        # A DWORD thread exit code truncates a 64-bit HMODULE. The exact loaded
        # module path, rather than that truncated return value, proves success.
        expected = normalized_path(dll_path)
        loaded = next((path for _, path in modules(process)
                       if normalized_path(path) == expected), None)
        if not loaded:
            raise RuntimeError(f"DLL was not loaded (LoadLibraryW exit=0x{exit_code.value:X})")
        print(f"LoadLibraryW remote -> 0x{exit_code.value:X}; verified module: {loaded}")
        return True
    finally:
        if remote and (not thread or thread_finished):
            k32.VirtualFreeEx(process, remote, 0, 0x8000)
        if thread:
            k32.CloseHandle(thread)
        k32.CloseHandle(process)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", nargs="?", help="DLL to load; defaults to latest numbered build")
    args = parser.parse_args()
    try:
        source = select_source(args.dll)
        pid = find_pid()
        if not pid:
            raise RuntimeError("HD-Player.exe не найден — запусти эмулятор")
        dll, number = next_run_path(source)
        print(f"Source: {source}")
        inject(pid, dll)
        print(f"INJECT OK: copy #{number} -> {dll} (pid {pid})")
        return 0
    except (OSError, RuntimeError) as error:
        print(f"ИНЖЕКТ НЕ ПОДТВЕРЖДЁН: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
