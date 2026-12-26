"""Deploy and install the ARM64 silent hook in a running BlueStacks game.

The loader handles BlueStacks' child ptrace tracer, calls NativeBridge from the
real game process, verifies the ufv.owsv prologue before patching, and checks
the installed jump and target TCP connection.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import posixpath
import re
import shlex
import struct
import subprocess
import sys
import time
from pathlib import Path

try:
    from .observe_anticheat import (
        DEFAULT_HOOK_RVA,
        collect_root_inputs,
        collect_sockets,
        containing_map,
        inspect_hooks,
        inspect_remote_file,
        parse_maps,
        read_memory,
    )
    from .silent.verify_hook_abi import symbol_value
except ImportError:
    from observe_anticheat import (
        DEFAULT_HOOK_RVA,
        collect_root_inputs,
        collect_sockets,
        containing_map,
        inspect_hooks,
        inspect_remote_file,
        parse_maps,
        read_memory,
    )
    from silent.verify_hook_abi import symbol_value


PACKAGE = "com.axlebolt.standoff2"
# Rootfs is read-only on this image; /data/local/tmp is the writable staging
# area.  Keep the injector available until tracer restoration has completed.
STAGE_ROOT = "/data/local/tmp"
REMOTE_INJECTOR = posixpath.join(STAGE_ROOT, ".i")
REMOTE_HELPER = "/data/local/tmp/.h"


class InstallFailure(RuntimeError):
    def __init__(self, message: str, evidence: dict[str, object]):
        super().__init__(message)
        self.install_evidence = evidence


def exception_record(error: BaseException):
    result = {"type": type(error).__name__, "message": str(error)}
    if isinstance(error, subprocess.TimeoutExpired):
        result.update({"command": error.cmd, "timeout_seconds": error.timeout})
    return result


def error_payload(error: BaseException):
    result = {"error": str(error), "error_type": type(error).__name__}
    evidence = getattr(error, "install_evidence", None)
    if evidence is not None:
        result["install_evidence"] = evidence
    if error.__cause__ is not None:
        result["cause"] = exception_record(error.__cause__)
    return result


class Device:
    def __init__(self, adb: Path, serial: str):
        self.adb = str(adb)
        self.serial = serial
        self.su = ""

    def command(self, *args: str, check: bool = True, timeout: int = 45):
        result = subprocess.run(
            [self.adb, "-s", self.serial, *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if check and result.returncode:
            raise RuntimeError((result.stderr + result.stdout).strip())
        return result

    def root(self, command: str, check: bool = True, timeout: int = 45):
        return self.command(
            "shell", shlex.join([self.su, "-c", command]),
            check=check, timeout=timeout,
        )

    def select_root(self):
        failures = []
        for candidate in ("/system/xbin/bstk/su", "su"):
            self.su = candidate
            result = self.root("id -u", check=False)
            if result.returncode == 0 and result.stdout.strip() == "0":
                return
            failures.append(f"{candidate}: {(result.stderr + result.stdout).strip()}")
        raise RuntimeError("Root unavailable; " + "; ".join(failures))


    def pipe(self, command: str, payload: Path, timeout: int = 45):
        """Deliver an ELF over ADB's Windows text-mode stdin without truncation."""
        # This HD-Adb build treats 0x1A as EOF on stdin. Encode to ASCII on the
        # host and decode on Android before the mapper consumes the ELF bytes.
        encoded = base64.b64encode(payload.read_bytes()).decode("ascii")
        result = subprocess.run(
            [self.adb, "-s", self.serial, "shell",
             shlex.join([self.su, "-c", "base64 -d | " + command])],
            input=encoded,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if result.returncode:
            raise RuntimeError((result.stderr + result.stdout).strip())
        return result

    def targets(self):
        result = self.root("pidof " + shlex.quote(PACKAGE), check=False)
        records = []
        for value in result.stdout.split():
            if not value.isdecimal():
                continue
            pid = int(value)
            status = self.root(f"cat /proc/{pid}/status", check=False)
            cmdline = self.root(f"cat /proc/{pid}/cmdline", check=False)
            if status.returncode or cmdline.stdout.split("\0")[0] != PACKAGE:
                continue
            fields = dict(re.findall(r"^(\w+):\s*([^\n]*)", status.stdout, re.M))
            records.append({
                "pid": pid,
                "ppid": int(fields.get("PPid", "0")),
                "tracer_pid": int(fields.get("TracerPid", "0")),
                "state": fields.get("State", ""),
            })
        return records


def check_elf(path: Path, machine: int, executable: bool):
    with path.open("rb") as stream:
        header = stream.read(64)
    if len(header) != 64 or header[:6] != b"\x7fELF\x02\x01":
        raise RuntimeError(f"Invalid ELF64 file: {path}")
    elf_type, actual_machine = struct.unpack_from("<HH", header, 16)
    entry = struct.unpack_from("<Q", header, 24)[0]
    if actual_machine != machine or elf_type not in (2, 3):
        raise RuntimeError(f"Unexpected ELF architecture/type: {path}")
    if executable and entry == 0:
        raise RuntimeError(f"Injector has no entry point: {path}")


def purge_stale(device: Device):
    """Remove helper/injector leftovers from earlier runs."""
    commands = [
        "rm -f /data/local/tmp/.i /data/local/tmp/.h 2>/dev/null",
        "rm -f /data/local/tmp/libso2_*.so /data/local/tmp/so2-* "
        "/data/local/tmp/so2_* 2>/dev/null",
        "rm -rf /data/local/tmp/so2-root-agent /data/local/tmp/.c 2>/dev/null",
        "rm -f /data/app/*/lib/arm64/libso2_runtime_ext_arm64.so "
        "/data/app/*/lib/arm64/libunity_boot*.so "
        "/data/app/*/lib/arm64/.bs 2>/dev/null",
    ]
    for command in commands:
        device.root(command, check=False)


def sha256(path: Path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def installed_lib_dir(device: Device):
    result = device.root("pm path " + shlex.quote(PACKAGE))
    match = re.search(r"^package:(.+)/base\.apk$", result.stdout, re.M)
    if not match:
        raise RuntimeError("Cannot resolve installed APK directory")
    return posixpath.join(match.group(1), "lib", "arm64")


def cleanup_transient_files(device: Device, app_helper: str = ""):
    """Remove and verify every libso2 ELF in this package's writable locations."""
    marker = "SO2_TRANSIENT_CLEANUP_OK"

    def verified_root(command: str):
        # Some ADB builds report a successful transport even when su -c failed.
        result = device.root(command + "; printf '\\n" + marker + "\\n'")
        if marker not in result.stdout.splitlines():
            raise RuntimeError("Root shell did not confirm transient cleanup")

    stage_files = (REMOTE_INJECTOR, REMOTE_HELPER)
    stage_args = " ".join(shlex.quote(path) for path in stage_files)
    verified_root(
        "rm -f " + stage_args + " || exit 1; for file in " + stage_args
        + '; do if [ -e "$file" ] || [ -L "$file" ]; then '
        + 'echo "staged file remains: $file"; exit 1; fi; done'
    )
    lib_dir = posixpath.dirname(app_helper) if app_helper else installed_lib_dir(device)
    patterns = (shlex.quote(lib_dir) + "/libso2*.so",
                shlex.quote(lib_dir) + "/libso2*.so.tmp",
                shlex.quote(STAGE_ROOT) + "/libso2*.so")
    exact = (" " + shlex.quote(app_helper) + " " +
             shlex.quote(app_helper + ".tmp")) if app_helper else ""
    candidates = " ".join(patterns) + exact
    verified_root(
        "for file in " + candidates +
        '; do rm -f "$file" || exit 1; done; '
        "for file in " + candidates +
        '; do if [ -e "$file" ] || [ -L "$file" ]; then '
        + 'echo "helper file remains: $file"; exit 1; fi; done'
    )


def upload(device: Device, local: Path, remote: str):
    device.command("push", str(local), remote)
    expected = sha256(local)
    actual = device.root("sha256sum " + shlex.quote(remote)).stdout.split()[0].lower()
    if actual != expected:
        raise RuntimeError(f"Upload hash mismatch for {local.name}")


def deploy(device: Device, injector: Path, helper: Path, manual_map: bool = False,
           allow_app_lib: bool = False, remote_name: str | None = None):
    check_elf(injector, 62, True)
    check_elf(helper, 183, False)
    device.root("mkdir -p -m 777 " + shlex.quote(STAGE_ROOT))
    upload(device, injector, REMOTE_INJECTOR)
    device.root("chmod 700 " + shlex.quote(REMOTE_INJECTOR))
    if manual_map:
        # Nothing named after the helper is written anywhere: the injector
        # receives the image over stdin.
        return ""
    lib_dir = installed_lib_dir(device)
    app_helper = posixpath.join(lib_dir, remote_name or helper.name)
    # An existing mapping must be checked against its original backing file.
    # Overwriting that inode before verification could make old mapped bytes
    # appear to match the newly uploaded helper's hash.
    if any(mapped_exactly(device, item["pid"], app_helper)
           for item in device.targets()):
        return app_helper
    if not allow_app_lib:
        # The APK lib directory is covered by the client's file snapshot.
        # Requiring an explicit flag keeps that footgun out of the default path.
        raise RuntimeError(
            "Refusing to stage the helper under the app lib directory. "
            "Use --manual-map (fileless) or pass --allow-app-lib deliberately."
        )
    upload(device, helper, REMOTE_HELPER)
    temporary = app_helper + ".tmp"
    try:
        # Publish the fully copied ELF in one rename. A failed copy never
        # exposes a truncated .so at the destination used by NativeBridge.
        device.root(
            "mkdir -p " + shlex.quote(lib_dir)
            + " && cp " + shlex.quote(REMOTE_HELPER) + " " + shlex.quote(temporary)
            + " && chown system:system " + shlex.quote(temporary)
            + " && chmod 755 " + shlex.quote(temporary)
            + " && mv -f " + shlex.quote(temporary) + " " + shlex.quote(app_helper)
            + " && rm -f " + shlex.quote(REMOTE_HELPER)
        )
    except (OSError, RuntimeError, subprocess.TimeoutExpired):
        device.root("rm -f " + shlex.quote(temporary) + " " +
                    shlex.quote(REMOTE_HELPER), check=False)
        raise
    return app_helper


def launch(device: Device):
    wrapper_key = "wrap." + PACKAGE
    wrapper = device.root("getprop " + shlex.quote(wrapper_key)).stdout.strip()
    if wrapper:
        device.root("setprop " + shlex.quote(wrapper_key) + " " + shlex.quote(""))
    device.command("shell", "am", "force-stop", PACKAGE)
    device.command("shell", "monkey", "-p", PACKAGE, "1")


def normalized_map_path(path: str):
    suffix = " (deleted)"
    return path[:-len(suffix)] if path.endswith(suffix) else path


def tracer_pid(device: Device, pid: int):
    result = device.root(f"cat /proc/{pid}/status", check=False)
    match = re.search(r"^TracerPid:\s*(\d+)\s*$", result.stdout, re.M)
    return int(match.group(1)) if match else None


def resume_tracer_if_stopped(device: Device, pid: int):
    status = device.root(f"cat /proc/{pid}/status", check=False).stdout
    if re.search(r"^State:\s*T\b", status, re.M):
        device.root(f"kill -CONT {pid}", timeout=10)


def mapped_exactly(device: Device, pid: int, path: str):
    result = device.root(f"cat /proc/{pid}/maps", check=False)
    return any(
        normalized_map_path(str(entry["path"])) == path
        for entry in parse_maps(result.stdout)
    )


SILENT_BRIDGE_PORT = 4447


def bridge_connections(sockets: dict[str, object]):
    endpoints = {f"10.0.2.2:{SILENT_BRIDGE_PORT}",
                 f"[::ffff:10.0.2.2]:{SILENT_BRIDGE_PORT}"}
    return [
        item for item in sockets.get("tcp", [])
        if item.get("state") == "ESTABLISHED"
        and item.get("remote") in endpoints
        and bool(item.get("fds"))
    ]


def evaluate_manual_map_install(
    maps: list[dict[str, object]],
    hooks: list[dict[str, object]],
    helper_file: dict[str, object],
    sockets: dict[str, object],
    app_helper: str,
    expected_helper_sha256: str,
    actual_tracer_pid: int | None,
    expected_tracer_pid: int | None,
    require_bridge: bool,
    expected_hook_rva: int,
    image_base: int,
    target: int | None,
    callback_calls: int | None = None,
):
    """Judge a fileless mapping.

    Mapping alone proves staging, never an installed callback.  A live jump
    must resolve into the mapped anonymous image before hook verification can
    succeed; runtime callback readiness still needs separate verification.
    """
    literal_hooks = [item for item in hooks if item.get("state") == "literal_jump"]
    if target is not None:
        expected_address = f"0x{target:x}"
        literal_hooks = [
            item for item in literal_hooks if item.get("address") == expected_address
        ]
    selected = literal_hooks[0] if len(literal_hooks) == 1 else None
    file_mappings = [
        entry for entry in maps
        if app_helper and normalized_map_path(str(entry["path"])) == app_helper
    ]
    destination = None
    if selected:
        value = selected.get("jump_destination")
        if isinstance(value, str) and value.startswith("0x"):
            destination = int(value, 16)
    expected_destination = image_base + expected_hook_rva
    image_mapping = containing_map(maps, image_base, 1)
    destination_mapping = (
        containing_map(maps, destination, 1) if destination is not None else None
    )
    tracer_restored = bool(
        actual_tracer_pid
        and (expected_tracer_pid is None or actual_tracer_pid == expected_tracer_pid)
    )
    owned_bridge_connections = bridge_connections(sockets)
    checks = {
        "no_file_backed_helper_mapping": not file_mappings,
        "manual_image_mapped": bool(
            image_mapping and not str(image_mapping["path"]).startswith("/")
        ),
        "unique_full_literal_jump": selected is not None,
        "jump_destination_equals_manual_image": (
            destination == expected_destination
        ),
        "jump_destination_in_manual_image": bool(
            destination_mapping
            and destination == expected_destination
            and not str(destination_mapping["path"]).startswith("/")
        ),
        "tracer_restored": tracer_restored,
        "owned_bridge_connection": bool(owned_bridge_connections),
        "callback_executed": isinstance(callback_calls, int) and callback_calls > 0,
    }
    mapping_verified = (
        checks["no_file_backed_helper_mapping"]
        and checks["manual_image_mapped"]
    )
    hook_verified = mapping_verified and all(
        checks[name]
        for name in ("unique_full_literal_jump",
                     "jump_destination_equals_manual_image",
                     "jump_destination_in_manual_image")
    )
    installed = (
        hook_verified
        and tracer_restored
        and checks["callback_executed"]
        and (checks["owned_bridge_connection"] or not require_bridge)
    )
    return {
        "installed": installed,
        "mapping_verified": mapping_verified,
        "in_process_hook_verified": hook_verified,
        "manual_map": True,
        "manual_patch": selected is not None,
        "bridge_verified": checks["owned_bridge_connection"],
        "callback_calls": callback_calls,
        "callback_execution_verified": checks["callback_executed"],
        "checks": checks,
        "target": selected.get("address") if selected else None,
        "target_bytes": selected.get("bytes") if selected else None,
        "jump_destination": (
            f"0x{destination:x}" if destination is not None else None
        ),
        "expected_jump_destination": f"0x{expected_destination:x}",
        "manual_image_base": f"0x{image_base:x}",
        "expected_hook_rva": f"0x{expected_hook_rva:x}",
        "helper_file_mappings": [entry["raw"] for entry in file_mappings],
        "helper_file": helper_file,
        "expected_helper_sha256": expected_helper_sha256.lower(),
        "actual_tracer_pid": actual_tracer_pid,
        "expected_tracer_pid": expected_tracer_pid,
        "silent_bridge_connections": owned_bridge_connections,
    }


def evaluate_runtime_install(
    maps: list[dict[str, object]],
    hooks: list[dict[str, object]],
    helper_file: dict[str, object],
    sockets: dict[str, object],
    app_helper: str,
    expected_helper_sha256: str,
    actual_tracer_pid: int | None,
    expected_tracer_pid: int | None,
    require_bridge: bool,
    expected_hook_rva: int,
    target: int | None = None,
):
    literal_hooks = [item for item in hooks if item.get("state") == "literal_jump"]
    if target is not None:
        expected_address = f"0x{target:x}"
        literal_hooks = [
            item for item in literal_hooks if item.get("address") == expected_address
        ]
    selected = literal_hooks[0] if len(literal_hooks) == 1 else None

    helper_maps = [
        entry for entry in maps
        if normalized_map_path(str(entry["path"])) == app_helper
    ]
    helper_image_base = min(
        (int(entry["start"]) - int(entry["offset"]) for entry in helper_maps),
        default=None,
    )
    expected_destination = (
        helper_image_base + expected_hook_rva
        if helper_image_base is not None
        else None
    )
    target_map = None
    destination_map = None
    destination = None
    if selected:
        hook_address = int(str(selected["address"]), 16)
        target_map = containing_map(maps, hook_address, 16)
        value = selected.get("jump_destination")
        if isinstance(value, str) and value.startswith("0x"):
            destination = int(value, 16)
            destination_map = containing_map(maps, destination, 1)

    target_in_libunity = bool(
        target_map
        and normalized_map_path(str(target_map["path"])).endswith("/libunity.so")
    )
    destination_in_helper = bool(
        destination_map
        and normalized_map_path(str(destination_map["path"])) == app_helper
    )
    destination_matches_hook_symbol = bool(
        destination is not None
        and expected_destination is not None
        and destination == expected_destination
    )
    helper_hash_matches = bool(
        helper_file.get("exists")
        and helper_file.get("sha256") == expected_helper_sha256.lower()
    )
    tracer_restored = bool(
        actual_tracer_pid
        and (
            expected_tracer_pid is None
            or actual_tracer_pid == expected_tracer_pid
        )
    )
    owned_bridge_connections = bridge_connections(sockets)
    checks = {
        "unique_full_literal_jump": selected is not None,
        "target_in_libunity": target_in_libunity,
        "exact_helper_mapped": bool(helper_maps),
        "jump_destination_in_exact_helper": destination_in_helper,
        "jump_destination_matches_hook_symbol": destination_matches_hook_symbol,
        "app_helper_hash_matches": helper_hash_matches,
        "tracer_restored": tracer_restored,
        "owned_bridge_connection": bool(owned_bridge_connections),
    }
    hook_checks = (
        "unique_full_literal_jump",
        "target_in_libunity",
        "exact_helper_mapped",
        "jump_destination_in_exact_helper",
        "jump_destination_matches_hook_symbol",
        "app_helper_hash_matches",
    )
    in_process_hook_verified = all(checks[name] for name in hook_checks)
    installed = (
        in_process_hook_verified
        and checks["tracer_restored"]
        and (checks["owned_bridge_connection"] or not require_bridge)
    )
    return {
        "installed": installed,
        "in_process_hook_verified": in_process_hook_verified,
        "bridge_verified": checks["owned_bridge_connection"],
        "checks": checks,
        "target": selected.get("address") if selected else None,
        "target_bytes": selected.get("bytes") if selected else None,
        "target_page_sha256": selected.get("page_sha256") if selected else None,
        "target_mapping": target_map.get("raw") if target_map else None,
        "jump_destination": (
            f"0x{destination:x}" if destination is not None else None
        ),
        "jump_destination_mapping": (
            destination_map.get("raw") if destination_map else None
        ),
        "helper_image_base": (
            f"0x{helper_image_base:x}" if helper_image_base is not None else None
        ),
        "expected_hook_rva": f"0x{expected_hook_rva:x}",
        "expected_jump_destination": (
            f"0x{expected_destination:x}"
            if expected_destination is not None
            else None
        ),
        "helper_mappings": [entry["raw"] for entry in helper_maps],
        "helper_file": helper_file,
        "expected_helper_sha256": expected_helper_sha256.lower(),
        "actual_tracer_pid": actual_tracer_pid,
        "expected_tracer_pid": expected_tracer_pid,
        "silent_bridge_connections": owned_bridge_connections,
    }


def verify_runtime_install(
    device: Device,
    pid: int,
    app_helper: str,
    expected_helper_sha256: str,
    expected_tracer_pid: int | None,
    require_bridge: bool,
    expected_hook_rva: int,
    target: int | None = None,
):
    maps_result = device.root(f"cat /proc/{pid}/maps", check=False)
    maps = parse_maps(maps_result.stdout)
    hooks = inspect_hooks(
        device,
        pid,
        maps,
        DEFAULT_HOOK_RVA,
        [target] if target is not None else [],
    )
    helper_file = inspect_remote_file(device, app_helper)
    sockets = collect_sockets(device, pid)
    result = evaluate_runtime_install(
        maps,
        hooks,
        helper_file,
        sockets,
        app_helper,
        expected_helper_sha256,
        tracer_pid(device, pid),
        expected_tracer_pid,
        require_bridge,
        expected_hook_rva,
        target,
    )
    result["root_inputs"] = collect_root_inputs(device)
    return result


def wait_for_target(device: Device, timeout: float):
    deadline = time.monotonic() + timeout
    last_records = []
    while time.monotonic() < deadline:
        last_records = device.targets()
        main = next((item for item in last_records if item["tracer_pid"] > 0), None)
        if main:
            tracer = next(
                (item for item in last_records if item["pid"] == main["tracer_pid"]),
                None,
            )
            if tracer:
                probe = device.root(
                    f"{REMOTE_INJECTOR} --probe-target {main['pid']}", check=False
                )
                if probe.returncode == 0:
                    match = re.search(r"target=0x([0-9a-fA-F]+)", probe.stdout)
                    if match:
                        return main["pid"], tracer["pid"], int(match.group(1), 16)
        time.sleep(0.2)
    raise RuntimeError(f"Timed out waiting for verified target; processes={last_records}")


def install(
    device: Device,
    app_helper: str,
    helper_sha256: str,
    hook_rva: int,
    timeout: float,
    require_bridge: bool,
    manual_map: bool = False,
    helper_path: Path | None = None,
):
    records = device.targets()
    existing = None
    if not manual_map:
        existing = next(
            (
                item for item in records
                if mapped_exactly(device, item["pid"], app_helper)
            ),
            None,
        )
    if existing:
        result = verify_runtime_install(
            device,
            existing["pid"],
            app_helper,
            helper_sha256,
            existing["tracer_pid"],
            require_bridge,
            hook_rva,
        )
        result.update({
            "already_installed": True,
            "main_pid": existing["pid"],
            "trace_timeline": [{
                "stage": "existing",
                "unix_time_ns": time.time_ns(),
                "monotonic_ns": time.monotonic_ns(),
                "tracer_pid": result["actual_tracer_pid"],
            }],
        })
        if not result["installed"]:
            raise InstallFailure(
                "Existing helper mapping failed strict runtime verification; "
                "its backing file was preserved. Relaunch the game before "
                "loading a different helper build.", result,
            )
        return result

    main_pid, tracer_process_pid, target = wait_for_target(device, timeout)
    trace_timeline = [{
        "stage": "initial",
        "unix_time_ns": time.time_ns(),
        "monotonic_ns": time.monotonic_ns(),
        "tracer_pid": tracer_pid(device, main_pid),
    }]
    released = False
    restored = False
    injected = None
    try:
        device.root(
            f"{REMOTE_INJECTOR} --detach-trace {tracer_process_pid} {main_pid}",
            timeout=15,
        )
        released = True
        released_tracer = tracer_pid(device, main_pid)
        trace_timeline.append({
            "stage": "released",
            "unix_time_ns": time.time_ns(),
            "monotonic_ns": time.monotonic_ns(),
            "tracer_pid": released_tracer,
        })
        if released_tracer != 0:
            raise RuntimeError("Main process is still owned by the BlueStacks tracer")
        if manual_map:
            if helper_path is None:
                raise RuntimeError("manual map needs the local helper path")
            injected = device.pipe(
                f"{REMOTE_INJECTOR} --manual-map {main_pid} - "
                f"--keep-self 0x{hook_rva:x}",
                helper_path,
                timeout=60,
            )
        else:
            injected = device.root(
                f"{REMOTE_INJECTOR} {main_pid} {shlex.quote(app_helper)}",
                timeout=45,
            )
        trace_timeline.append({
            "stage": "injected_before_restore",
            "unix_time_ns": time.time_ns(),
            "monotonic_ns": time.monotonic_ns(),
            "tracer_pid": tracer_pid(device, main_pid),
        })
        restored_result = device.root(
            f"{REMOTE_INJECTOR} --attach-trace {tracer_process_pid} {main_pid}",
            timeout=15,
        )
        restored_tracer = tracer_pid(device, main_pid)
        trace_timeline.append({
            "stage": "restored",
            "unix_time_ns": time.time_ns(),
            "monotonic_ns": time.monotonic_ns(),
            "tracer_pid": restored_tracer,
        })
        if restored_tracer != tracer_process_pid:
            raise RuntimeError("BlueStacks tracer ownership was not restored")
        restored = True
        # Threads created by the ARM helper during the ptrace/SIGSTOP window
        # can remain group-stopped even after the original tracer is back.
        resume_tracer_if_stopped(device, tracer_process_pid)
        device.root(f"kill -CONT {main_pid}", timeout=10)
        trace_timeline.append({
            "stage": "continued",
            "unix_time_ns": time.time_ns(),
            "monotonic_ns": time.monotonic_ns(),
            "tracer_pid": tracer_pid(device, main_pid),
        })
    finally:
        if released and not restored:
            active_error = sys.exc_info()[1]
            recovery = None
            recovery_error = None
            try:
                recovery = device.root(
                    f"{REMOTE_INJECTOR} --attach-trace "
                    f"{tracer_process_pid} {main_pid}",
                    check=False,
                    timeout=15,
                )
            except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
                recovery_error = error
            try:
                recovery_tracer = tracer_pid(device, main_pid)
            except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
                recovery_tracer = None
                if recovery_error is None:
                    recovery_error = error
            trace_timeline.append({
                "stage": "recovery_restore",
                "unix_time_ns": time.time_ns(),
                "monotonic_ns": time.monotonic_ns(),
                "tracer_pid": recovery_tracer,
                "returncode": recovery.returncode if recovery is not None else None,
                "output": (
                    (recovery.stdout + recovery.stderr).strip()
                    if recovery is not None
                    else str(recovery_error)
                ),
            })
            restored = bool(
                recovery is not None
                and recovery.returncode == 0
                and recovery_tracer == tracer_process_pid
            )
            if restored:
                resume_tracer_if_stopped(device, tracer_process_pid)
                device.root(f"kill -CONT {main_pid}", check=False, timeout=10)
            evidence = {
                "main_pid": main_pid,
                "expected_tracer_pid": tracer_process_pid,
                "tracer_restored": restored,
                "original_error": (
                    exception_record(active_error) if active_error else None
                ),
                "recovery_error": (
                    exception_record(recovery_error) if recovery_error else None
                ),
                "injector_output": injected.stdout.strip() if injected else None,
                "injector_stderr": injected.stderr.strip() if injected else None,
                "trace_timeline": trace_timeline,
            }
            if active_error is not None:
                active_error.install_evidence = evidence
            if not restored:
                try:
                    device.root(
                        f"kill -CONT {main_pid} 2>/dev/null; "
                        f"kill -CONT {tracer_process_pid} 2>/dev/null",
                        check=False,
                    )
                except (OSError, RuntimeError, subprocess.TimeoutExpired):
                    pass
                raise InstallFailure(
                    "Failed to restore BlueStacks tracer after injector failure",
                    evidence,
                ) from (active_error or recovery_error)

    time.sleep(1.0)
    if manual_map:
        base_match = re.search(
            r"manual_map ok base=0x([0-9a-fA-F]+)", injected.stdout
        )
        if not base_match:
            raise RuntimeError(
                "Manual map did not report an image base: "
                + injected.stdout.strip()
            )
        image_base = int(base_match.group(1), 16)
        maps = parse_maps(
            device.root(f"cat /proc/{main_pid}/maps", check=False).stdout
        )
        hooks = inspect_hooks(
            device, main_pid, maps, DEFAULT_HOOK_RVA,
            [target] if target is not None else [],
        )
        callback_calls = None
        callback_symbol_error = None
        try:
            callback_rva = symbol_value(
                helper_path.read_bytes(), "g_calls", symbol_type=1
            )
            callback_address = image_base + callback_rva
            callback_mapping = containing_map(maps, callback_address, 4)
            if (callback_mapping and
                    not str(callback_mapping["path"]).startswith("/")):
                raw_calls = read_memory(device, main_pid, callback_address, 4)
                if raw_calls is not None:
                    callback_calls = struct.unpack("<I", raw_calls)[0]
        except (OSError, ValueError, struct.error) as error:
            callback_symbol_error = str(error)
        helper_file = inspect_remote_file(device, app_helper) if app_helper else {
            "path": "", "exists": False
        }
        sockets = collect_sockets(device, main_pid)
        result = evaluate_manual_map_install(
            maps,
            hooks,
            helper_file,
            sockets,
            app_helper,
            helper_sha256,
            tracer_pid(device, main_pid),
            tracer_process_pid,
            require_bridge,
            hook_rva,
            image_base,
            target,
            callback_calls,
        )
        if callback_symbol_error:
            result["callback_symbol_error"] = callback_symbol_error
        result["root_inputs"] = collect_root_inputs(device)
    else:
        deadline = time.monotonic() + (10 if require_bridge else 0)
        while True:
            result = verify_runtime_install(
                device,
                main_pid,
                app_helper,
                helper_sha256,
                tracer_process_pid,
                require_bridge,
                hook_rva,
                target,
            )
            if (result["installed"] or not require_bridge or
                    not result["in_process_hook_verified"] or
                    time.monotonic() >= deadline):
                break
            time.sleep(.25)
    call_match = re.search(r"\bcalls=(\d+)\b", injected.stdout)
    result.update({
        "already_installed": False,
        "main_pid": main_pid,
        "restored_tracer_pid": tracer_process_pid,
        "trace_timeline": trace_timeline,
        "install_time_hook_calls": int(call_match.group(1)) if call_match else None,
        "injector_output": injected.stdout.strip(),
        "tracer_restore_output": restored_result.stdout.strip(),
    })
    if not result["installed"]:
        raise InstallFailure(
            "Injector returned but strict runtime verification failed", result,
        )
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", type=Path,
                        default=Path(r"C:\Program Files\BlueStacks_nxt\HD-Adb.exe"))
    parser.add_argument("--serial", default="emulator-5554")
    parser.add_argument("--injector", type=Path)
    parser.add_argument("--helper", type=Path,
                        default=Path(__file__).parent / "silent" / "out" /
                        "libso2_runtime_ext_arm64.so")
    parser.add_argument("--launch", action="store_true",
                        help="Restart and launch the game before installing")
    parser.add_argument("--wait", type=float, default=30.0)
    parser.add_argument(
        "--manual-map",
        action="store_true",
        help="Map the ARM64 helper anonymously instead of via NativeBridge",
    )
    parser.add_argument(
        "--allow-app-lib",
        action="store_true",
        help="Permit staging the helper under the APK lib directory",
    )
    parser.add_argument(
        "--require-bridge",
        action="store_true",
        help=f"Require a process-owned ESTABLISHED connection to 10.0.2.2:{SILENT_BRIDGE_PORT}",
    )
    parser.add_argument(
        "--transient", action="store_true",
        help="Unlink the staged ARM library after verified live installation",
    )
    args = parser.parse_args()
    if args.transient and args.manual_map:
        parser.error("--transient applies only to NativeBridge staging")
    device = Device(args.adb.resolve(), args.serial)
    stage_attempted = False
    root_selected = False
    app_helper = ""
    remote_name = None
    result = None
    failure = None
    cleanup_failure = None
    try:
        device.select_root()
        root_selected = True
        injector = (args.injector or Path(__file__).parent / "out-root" /
                    ("remote_injector_manual" if args.manual_map
                     else "remote_injector")).resolve()
        helper = args.helper.resolve()
        helper_digest = sha256(helper)
        hook_rva = symbol_value(helper.read_bytes(), "hook_owsv")
        if args.manual_map and args.launch:
            # Nothing of ours exists on the device while the game starts and
            # loads its ARM libraries; staging happens after launch.
            launch(device)
        stage_attempted = True
        if args.transient:
            # Know the exact destination before deploy so a partial copy is
            # still removed if deployment raises before returning its path.
            remote_name = (
                f"{helper.stem}_{helper_digest[:12]}_{time.time_ns()}.so"
            )
            app_helper = posixpath.join(installed_lib_dir(device), remote_name)
        app_helper = deploy(device, injector, helper, args.manual_map,
                            args.allow_app_lib, remote_name)
        if not args.manual_map and args.launch:
            launch(device)
        elif not device.targets():
            raise RuntimeError("Game is not running; use --launch or open it first")
        result = install(
            device,
            app_helper,
            helper_digest,
            hook_rva,
            args.wait,
            args.require_bridge,
            args.manual_map,
            helper,
        )
        result.update({
            "app_helper": app_helper,
            "local_helper": str(helper),
            "local_helper_sha256": helper_digest,
            "local_hook_symbol": "hook_owsv",
            "local_hook_rva": f"0x{hook_rva:x}",
            "local_injector": str(injector),
            "local_injector_sha256": sha256(injector),
        })
        if args.transient:
            cleanup_transient_files(device, app_helper)
            result["transient_file_removed"] = True
            result["mapped_after_unlink"] = mapped_exactly(
                device, result["main_pid"], app_helper,
            )
            if not result["mapped_after_unlink"]:
                raise RuntimeError("ARM helper mapping disappeared after unlink")
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        failure = error
    finally:
        if args.transient and root_selected:
            try:
                cleanup_transient_files(device, app_helper)
            except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
                cleanup_failure = error
        elif stage_attempted:
            try:
                device.root(
                    "rm -f " + shlex.quote(REMOTE_INJECTOR) + " 2>/dev/null",
                    check=False,
                )
            except (OSError, RuntimeError, subprocess.TimeoutExpired):
                pass
    if failure is not None or cleanup_failure is not None:
        payload = error_payload(failure or cleanup_failure)
        if failure is not None and cleanup_failure is not None:
            payload["cleanup_error"] = exception_record(cleanup_failure)
        print(json.dumps(payload, ensure_ascii=True), file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2, ensure_ascii=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
