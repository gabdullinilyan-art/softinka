"""Guarded, user-triggered installer for the existing Windows and ARM helpers.

The status command is read-only.  Install reuses inject/inject.py and
guest/combined/run.py, but refuses to add another helper to an already
modified emulator/game process.  Every command prints one JSON object.
"""

from __future__ import annotations

import argparse
import contextlib
import ctypes
import ctypes.wintypes as wt
import hashlib
import importlib.util
import io
import json
import os
import posixpath
import re
import shlex
import shutil
import struct
import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
INJECT_SCRIPT = ROOT / "inject" / "inject.py"
COMBINED_SCRIPT = ROOT / "guest" / "combined" / "run.py"
HELPER_DIR = ROOT / "guest" / "combined" / "out"
PAIR_MANIFEST = ROOT / "loader" / "artifact_pair.json"
DEFAULT_ADB = Path(r"C:\Program Files\BlueStacks_nxt\HD-Adb.exe")
DEFAULT_SERIAL = "127.0.0.1:5555"
PACKAGE = "com.axlebolt.standoff2"


def _load_inject():
    if sys.platform != "win32":
        raise RuntimeError("Этот лоадер запускается только в Windows")
    spec = importlib.util.spec_from_file_location("so2_existing_inject", INJECT_SCRIPT)
    if spec is None or spec.loader is None:
        raise RuntimeError("Не удалось открыть inject/inject.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def _validate_dll(path: Path) -> None:
    if not re.fullmatch(r"so2_cheat(?:_v\d+[A-Za-z]*)?\.dll", path.name, re.I):
        raise RuntimeError("Выбери собранную so2_cheat DLL")
    with path.open("rb") as stream:
        header = stream.read(4096)
    if len(header) < 256 or header[:2] != b"MZ":
        raise RuntimeError("Windows DLL не является PE-файлом")
    offset = struct.unpack_from("<I", header, 0x3C)[0]
    if offset + 26 > len(header) or header[offset:offset + 4] != b"PE\0\0":
        raise RuntimeError("Windows DLL имеет неверный PE-заголовок")
    machine = struct.unpack_from("<H", header, offset + 4)[0]
    characteristics = struct.unpack_from("<H", header, offset + 22)[0]
    if machine != 0x8664 or not (characteristics & 0x2000):
        raise RuntimeError("Нужна 64-битная Windows DLL")


def _validate_helper(path: Path) -> None:
    if not re.fullmatch(r"libso2_combined(?:_v\d+)?_arm64\.so", path.name, re.I):
        raise RuntimeError("Выбери собранный объединённый ARM64-хелпер")
    with path.open("rb") as stream:
        header = stream.read(64)
    if len(header) != 64 or header[:6] != b"\x7fELF\x02\x01":
        raise RuntimeError("ARM-хелпер не является ELF64-файлом")
    elf_type, machine = struct.unpack_from("<HH", header, 16)
    if elf_type not in (2, 3) or machine != 183:
        raise RuntimeError("Нужен 64-битный ARM-хелпер")


def _current_host_dll() -> Path:
    source = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(
        r'set_target_properties\s*\(\s*so2_cheat\s+PROPERTIES\s+OUTPUT_NAME\s+"([A-Za-z0-9_.-]+)"',
        source,
    )
    if not match:
        raise RuntimeError("Не найдено имя текущей DLL в CMakeLists.txt")
    return (ROOT / "build" / "Release" / (match.group(1) + ".dll")).resolve()


def _paired_helper(dll: Path) -> Path:
    match = re.fullmatch(r"so2_cheat_v(\d+)\.dll", dll.name, re.I)
    if not match:
        raise RuntimeError("Для лоадера нужна DLL с номером версии, например so2_cheat_v136.dll")
    return (HELPER_DIR / f"libso2_combined_v{match.group(1)}_arm64.so").resolve()


def _select_helper(explicit: Path | None, dll: Path) -> Path:
    return explicit.resolve() if explicit is not None else _paired_helper(dll)


def _pair_matches(dll: Path, helper: Path, artifacts: dict) -> bool:
    try:
        manifest = json.loads(PAIR_MANIFEST.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return False
    return (manifest.get("schema") == 1 and
            manifest.get("dll_name") == dll.name and
            manifest.get("helper_name") == helper.name and
            artifacts["dll"].get("valid") and
            artifacts["helper"].get("valid") and
            manifest.get("dll_sha256") == artifacts["dll"].get("sha256") and
            manifest.get("helper_sha256") == artifacts["helper"].get("sha256"))


def _write_pair_manifest(dll: Path, helper: Path, artifacts: dict) -> None:
    manifest = {"schema": 1, "dll_name": dll.name,
                "helper_name": helper.name,
                "dll_sha256": artifacts["dll"]["sha256"],
                "helper_sha256": artifacts["helper"]["sha256"]}
    pending = PAIR_MANIFEST.with_suffix(".json.tmp")
    pending.write_text(json.dumps(manifest, sort_keys=True) + "\n", encoding="utf-8")
    pending.replace(PAIR_MANIFEST)


def _artifact(path: Path, validator) -> dict:
    record = {"path": str(path), "exists": path.is_file()}
    if record["exists"]:
        record["bytes"] = path.stat().st_size
        record["modified_ns"] = path.stat().st_mtime_ns
        record["sha256"] = _sha256(path)
        try:
            validator(path)
            record["valid"] = True
        except (OSError, RuntimeError, struct.error) as error:
            record["valid"] = False
            record["error"] = str(error)
    else:
        record["valid"] = False
    return record


def _host_pids(inject) -> list[int]:
    capacity = 1024
    while True:
        entries = (wt.DWORD * capacity)()
        used = wt.DWORD()
        if not inject.psapi.EnumProcesses(entries, ctypes.sizeof(entries), ctypes.byref(used)):
            raise inject.winerror("EnumProcesses")
        if used.value < ctypes.sizeof(entries):
            break
        capacity *= 2
    result = []
    for pid in entries[: used.value // ctypes.sizeof(wt.DWORD)]:
        if not pid:
            continue
        process = inject.k32.OpenProcess(inject.PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
        if not process:
            continue
        try:
            path = ctypes.create_unicode_buffer(32768)
            length = wt.DWORD(len(path))
            if inject.k32.QueryFullProcessImageNameW(process, 0, path, ctypes.byref(length)):
                if os.path.basename(path.value).casefold() == "hd-player.exe":
                    result.append(int(pid))
        finally:
            inject.k32.CloseHandle(process)
    return sorted(result)


def _host_state(inject) -> dict:
    pids = _host_pids(inject)
    result = {"pids": pids, "pid": pids[0] if len(pids) == 1 else None,
              "modules": [], "so2_modules": []}
    if len(pids) != 1:
        return result
    # Module enumeration needs QUERY_INFORMATION | VM_READ; failure is never
    # interpreted as an empty module list.
    process = inject.k32.OpenProcess(0x0400 | 0x0010, False, pids[0])
    if not process:
        raise inject.winerror(f"OpenProcess({pids[0]}) для проверки модулей")
    try:
        paths = [path for _, path in inject.modules(process)]
    finally:
        inject.k32.CloseHandle(process)
    result["module_count"] = len(paths)
    result["so2_modules"] = sorted(path for path in paths if re.match(
        r"^so2_cheat.*\.dll$", os.path.basename(path), re.I))
    return result


def _guest_files(device, directory: str) -> list[str]:
    quoted = shlex.quote(directory)
    expression = (f"{quoted}/libso2_*.so {quoted}/libso2_*.so.tmp "
                  "/data/local/tmp/.i /data/local/tmp/.h "
                  "/data/local/tmp/libso2_*.so")
    result = device.root(
        "for file in " + expression +
        '; do if [ -e "$file" ] || [ -L "$file" ]; then printf "%s\\n" "$file"; fi; done')
    return sorted(set(line.strip() for line in result.stdout.splitlines() if line.strip()))


def _guest_state(adb: Path, serial: str) -> dict:
    guest_path = ROOT / "guest"
    if str(guest_path) not in sys.path:
        sys.path.insert(0, str(guest_path))
    from observe_anticheat import parse_maps
    from run_silent import Device, installed_lib_dir, normalized_map_path

    device = Device(adb, serial)
    device.select_root()
    targets = device.targets()
    pids = {item["pid"] for item in targets}
    mains = [item for item in targets if item["ppid"] not in pids]
    game = {"targets": targets, "pid": mains[0]["pid"] if len(mains) == 1 else None,
            "helper_mappings": [], "lib_dir": None, "residual_files": []}
    game["lib_dir"] = installed_lib_dir(device)
    game["residual_files"] = _guest_files(device, game["lib_dir"])
    # Include every process so a child that retained a helper also blocks a
    # second install.  Preserve '(deleted)' evidence from the raw maps line.
    for target in targets:
        maps = parse_maps(device.root(f"cat /proc/{target['pid']}/maps").stdout)
        for item in maps:
            raw = str(item["path"])
            name = posixpath.basename(normalized_map_path(raw)).casefold()
            if name.startswith("libso2_"):
                game["helper_mappings"].append({"pid": target["pid"], "path": raw})
    game["helper_mappings"] = sorted(
        { (item["pid"], item["path"]) for item in game["helper_mappings"] })
    game["helper_mappings"] = [
        {"pid": pid, "path": path} for pid, path in game["helper_mappings"]]
    return game


def _block(code: str, message: str) -> dict:
    return {"code": code, "message": message}


def collect_status(inject, dll: Path, helper: Path, adb: Path, serial: str) -> dict:
    result = {"ok": True, "ready": False, "serial": serial, "adb": str(adb),
              "artifacts": {"dll": _artifact(dll, _validate_dll),
                            "helper": _artifact(helper, _validate_helper)},
              "host": None, "game": None, "blockers": [], "warnings": []}
    for kind, label in (("dll", "Windows DLL"), ("helper", "ARM-хелпер")):
        record = result["artifacts"][kind]
        if not record["valid"]:
            result["blockers"].append(_block("artifact_" + kind,
                f"{label}: {record.get('error', 'файл не найден')}: {record['path']}"))
    if helper.name.lower() != _paired_helper(dll).name.lower():
        result["blockers"].append(_block("artifact_pair",
            "Версии Windows DLL и ARM-хелпера различаются"))
    elif not _pair_matches(dll, helper, result["artifacts"]):
        result["blockers"].append(_block("artifact_pair_unverified",
            "Собери DLL и ARM-хелпер одной кнопкой лоадера перед установкой"))
    try:
        result["host"] = _host_state(inject)
        pids = result["host"]["pids"]
        if not pids:
            result["blockers"].append(_block("host_missing", "BlueStacks HD-Player.exe не запущен"))
        elif len(pids) != 1:
            result["blockers"].append(_block("host_ambiguous",
                "Найдено несколько HD-Player.exe; оставь один экземпляр"))
        elif result["host"]["so2_modules"]:
            result["blockers"].append(_block("host_already_loaded",
                "В BlueStacks уже загружена наша DLL. Полностью перезапусти BlueStacks перед новой загрузкой."))
    except (OSError, RuntimeError) as error:
        result["blockers"].append(_block("host_inspection_failed",
            "Не удалось достоверно проверить модули BlueStacks: " + str(error)))
    if not adb.is_file():
        result["blockers"].append(_block("adb_missing", "HD-Adb.exe не найден: " + str(adb)))
    else:
        try:
            result["game"] = _guest_state(adb, serial)
            targets = result["game"]["targets"]
            if not targets:
                result["blockers"].append(_block("game_missing", "Игра не запущена в BlueStacks"))
            elif result["game"]["pid"] is None:
                result["blockers"].append(_block("game_ambiguous",
                    "Не удалось однозначно определить основной процесс игры"))
            elif not next((item["tracer_pid"] for item in targets
                           if item["pid"] == result["game"]["pid"]), 0):
                result["blockers"].append(_block("game_not_ready",
                    "Основной процесс игры ещё не готов к установке ARM-хелпера"))
            if result["game"]["helper_mappings"]:
                result["blockers"].append(_block("guest_already_loaded",
                    "В игре уже загружен ARM-хелпер. Перезапусти игру перед новой загрузкой."))
            if result["game"]["residual_files"]:
                result["warnings"].append(
                    "Найдены остаточные файлы ARM-хелпера; кнопка установки сначала вызовет штатную очистку")
        except (OSError, RuntimeError, subprocess.TimeoutExpired, ValueError) as error:
            result["blockers"].append(_block("guest_inspection_failed",
                "Не удалось достоверно проверить игру и папку библиотек: " + str(error)))
    result["ready"] = not result["blockers"]
    return result


@contextlib.contextmanager
def _installation_mutex():
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateMutexW.argtypes = [wt.LPVOID, wt.BOOL, wt.LPCWSTR]
    k32.CreateMutexW.restype = wt.HANDLE
    k32.WaitForSingleObject.argtypes = [wt.HANDLE, wt.DWORD]
    k32.WaitForSingleObject.restype = wt.DWORD
    k32.ReleaseMutex.argtypes = [wt.HANDLE]
    k32.ReleaseMutex.restype = wt.BOOL
    k32.CloseHandle.argtypes = [wt.HANDLE]
    k32.CloseHandle.restype = wt.BOOL
    mutex = k32.CreateMutexW(None, False, r"Local\SO2OneClickLoader")
    if not mutex:
        raise OSError(ctypes.get_last_error(), "Не удалось создать блокировку лоадера")
    acquired = False
    try:
        result = k32.WaitForSingleObject(mutex, 0)
        if result not in (0, 0x80):
            raise RuntimeError("Установка уже выполняется в другом окне лоадера")
        acquired = True
        yield
    finally:
        if acquired:
            k32.ReleaseMutex(mutex)
        k32.CloseHandle(mutex)


def _run_combined(args: list[str], timeout: int) -> dict:
    completed = subprocess.run([sys.executable, str(COMBINED_SCRIPT), *args],
                               capture_output=True, text=True, encoding="utf-8",
                               errors="replace", timeout=timeout)
    output = (completed.stdout if completed.returncode == 0 else completed.stderr).strip()
    try:
        payload = json.loads(output)
    except ValueError:
        payload = {"raw_output": output[-4000:]}
    if completed.returncode:
        raise RuntimeError(str(payload.get("error") or payload.get("raw_output") or
                               f"ARM-хелпер завершился с кодом {completed.returncode}"))
    return payload


def _run_build(command: list[str], timeout: int) -> str:
    completed = subprocess.run(command, cwd=ROOT, capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=timeout)
    output = (completed.stdout + "\n" + completed.stderr).strip()
    if completed.returncode:
        raise RuntimeError(f"Сборка завершилась с кодом {completed.returncode}: {output[-4000:]}")
    return output[-2000:]


def build() -> dict:
    phase = "host_build"
    try:
        with _installation_mutex():
            dll = _current_host_dll()
            helper = _paired_helper(dll)
            cmake = shutil.which("cmake")
            if not cmake:
                candidate = Path(r"C:\Program Files\Microsoft Visual Studio\18\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe")
                cmake = str(candidate) if candidate.is_file() else None
            if not cmake:
                raise RuntimeError("CMake не найден")
            if not (ROOT / "build" / "CMakeCache.txt").is_file():
                raise RuntimeError("Конфигурация CMake build отсутствует")
            host_log = _run_build([cmake, "--build", str(ROOT / "build"),
                                   "--config", "Release", "--target", "so2_cheat"], 600)
            phase = "helper_build"
            powershell = shutil.which("powershell.exe") or shutil.which("pwsh.exe")
            if not powershell:
                raise RuntimeError("PowerShell не найден")
            helper_log = _run_build([powershell, "-NoProfile", "-ExecutionPolicy", "Bypass",
                                     "-File", str(ROOT / "guest" / "combined" / "build.ps1"),
                                     "-BinaryName", helper.name], 600)
            phase = "verify"
            artifacts = {"dll": _artifact(dll, _validate_dll),
                         "helper": _artifact(helper, _validate_helper)}
            if not all(item["valid"] for item in artifacts.values()):
                raise RuntimeError("Собранные DLL или ARM-хелпер не прошли проверку формата")
            _write_pair_manifest(dll, helper, artifacts)
            return {"ok": True, "built": True, "phase": "complete",
                    "artifacts": artifacts,
                    "host_build_log_tail": host_log,
                    "helper_build_log_tail": helper_log}
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        return {"ok": False, "built": False, "phase": phase, "error": str(error)}


def install(inject, dll: Path, helper: Path, adb: Path, serial: str) -> dict:
    phase = "preflight"
    loaded_path = None
    try:
        with _installation_mutex():
            before = collect_status(inject, dll, helper, adb, serial)
            if not before["ready"]:
                return {"ok": False, "installed": False, "phase": phase,
                        "error": "Проверка перед установкой не пройдена", "status": before}
            host_pid = before["host"]["pid"]
            game_pid = before["game"]["pid"]
            if before["game"]["residual_files"]:
                phase = "cleanup"
                _run_combined(["--adb", str(adb), "--serial", serial,
                               "--cleanup-only"], 90)
                after_cleanup = collect_status(inject, dll, helper, adb, serial)
                if not after_cleanup["ready"] or after_cleanup["game"]["residual_files"]:
                    raise RuntimeError("Остаточные файлы ARM-хелпера не очищены; установка остановлена")
                if after_cleanup["host"]["pid"] != host_pid or after_cleanup["game"]["pid"] != game_pid:
                    raise RuntimeError("Процесс BlueStacks или игры сменился во время очистки")
            phase = "host_load"
            # Repeat inspection immediately before copying/loading.  In
            # particular, a prior copy from inject.py must not stay mapped.
            host = _host_state(inject)
            game = _guest_state(adb, serial)
            if host["pid"] != host_pid or host["so2_modules"]:
                raise RuntimeError("Процесс BlueStacks сменился или уже содержит so2_cheat DLL")
            if game["pid"] != game_pid or game["helper_mappings"]:
                raise RuntimeError("Процесс игры сменился или уже содержит ARM-хелпер")
            if (_sha256(dll) != before["artifacts"]["dll"]["sha256"] or
                    _sha256(helper) != before["artifacts"]["helper"]["sha256"]):
                raise RuntimeError("Файлы DLL или ARM-хелпера изменились после проверки")
            loaded_path, generation = inject.next_run_path(str(dll))
            log = io.StringIO()
            try:
                with contextlib.redirect_stdout(log):
                    inject.inject(host_pid, loaded_path)
            except Exception:
                # If loading is uncertain, retain the copy: deleting a mapped
                # DLL would hide useful evidence and would not unload it.
                raise
            host_after_load = _host_state(inject)
            expected = inject.normalized_path(loaded_path)
            actual = host_after_load["so2_modules"]
            if (host_after_load["pid"] != host_pid or len(actual) != 1 or
                    inject.normalized_path(actual[0]) != expected):
                raise RuntimeError("После загрузки Windows DLL обнаружен неожиданный набор модулей")
            phase = "guest_load"
            game = _guest_state(adb, serial)
            if game["pid"] != game_pid or game["helper_mappings"]:
                raise RuntimeError("Игра сменила PID или ARM-хелпер уже загружен; вторая загрузка отменена")
            if _sha256(helper) != before["artifacts"]["helper"]["sha256"]:
                raise RuntimeError("ARM-хелпер изменился после загрузки Windows DLL")
            installed = _run_combined(["--adb", str(adb), "--serial", serial,
                                       "--host-pid", str(host_pid), "--helper", str(helper)], 160)
            if not installed.get("installed") or installed.get("game_pid") != game_pid:
                raise RuntimeError("ARM-хелпер не подтвердил установку в исходном процессе игры")
            phase = "postcheck"
            final_host = _host_state(inject)
            final_game = _guest_state(adb, serial)
            if (final_host["pid"] != host_pid or len(final_host["so2_modules"]) != 1 or
                    inject.normalized_path(final_host["so2_modules"][0]) != expected):
                raise RuntimeError("После установки изменился набор Windows DLL")
            if final_game["pid"] != game_pid or not final_game["helper_mappings"]:
                raise RuntimeError("После установки ARM-хелпер не обнаружен в исходном PID")
            if final_game["residual_files"]:
                raise RuntimeError("После установки остались временные файлы ARM-хелпера")
            return {"ok": True, "installed": True, "phase": "complete",
                    "host_pid": host_pid, "game_pid": game_pid,
                    "run_copy": loaded_path, "generation": generation,
                    "dll_sha256": before["artifacts"]["dll"]["sha256"],
                    "helper_sha256": before["artifacts"]["helper"]["sha256"],
                    "host_modules": final_host["so2_modules"],
                    "guest_mappings": final_game["helper_mappings"],
                    "cleanup_verified": installed.get("cleanup_verified", False),
                    "installation": installed}
    except (OSError, RuntimeError, subprocess.TimeoutExpired, ValueError) as error:
        response = {"ok": False, "installed": False, "phase": phase,
                    "error": str(error), "recovery": "Полностью перезапусти BlueStacks перед повторной установкой"}
        if loaded_path:
            response["run_copy"] = loaded_path
        return response


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("status", "build", "install"))
    parser.add_argument("--dll", type=Path)
    parser.add_argument("--helper", type=Path)
    parser.add_argument("--adb", type=Path, default=DEFAULT_ADB)
    parser.add_argument("--serial", default=DEFAULT_SERIAL)
    args = parser.parse_args()
    try:
        if args.command == "build":
            result = build()
            print(json.dumps(result, ensure_ascii=True, separators=(",", ":")))
            return 0 if result.get("built") else 1
        inject = _load_inject()
        dll = args.dll.resolve() if args.dll else _current_host_dll()
        helper = _select_helper(args.helper, dll)
        adb = args.adb.resolve()
        result = (collect_status(inject, dll, helper, adb, args.serial)
                  if args.command == "status" else
                  install(inject, dll, helper, adb, args.serial))
    except (OSError, RuntimeError) as error:
        result = {"ok": False, "ready": False, "installed": False,
                  "error": str(error), "blockers": [_block("backend_error", str(error))]}
    print(json.dumps(result, ensure_ascii=True, separators=(",", ":")))
    return 0 if args.command == "status" or result.get("installed") else 1


if __name__ == "__main__":
    raise SystemExit(main())
