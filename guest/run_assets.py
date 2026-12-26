"""Load and verify the Unity importer through BlueStacks' NativeBridge.

Uses a dedicated main-thread dispatcher; importing assets does not require
installing the separate shot helper or firing a weapon.
"""
from __future__ import annotations
import argparse
import json
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path

try:
    from .run_silent import Device, check_elf, sha256, upload, installed_lib_dir, tracer_pid, mapped_exactly, normalized_map_path
    from .observe_anticheat import parse_maps, inspect_hooks, collect_sockets
    from .silent.verify_hook_abi import symbol_value
except ImportError:
    from run_silent import Device, check_elf, sha256, upload, installed_lib_dir, tracer_pid, mapped_exactly
    from observe_anticheat import parse_maps, inspect_hooks, collect_sockets
    from run_silent import normalized_map_path
    from silent.verify_hook_abi import symbol_value

ROOT = Path(__file__).resolve().parents[1]
STAGE = "/data/local/tmp/so2-assets-loader"
INJECTOR = STAGE + "/injector"
PROFILE = json.loads((ROOT / "guest/assets/bundle_profile.json").read_text())
TICK_RVA = next(item["rva"] for item in PROFILE["bindings"] if item["name"] == "sync_tasks")

def host_status(host_pid: int | None):
    sys.path.insert(0, str(ROOT))
    from tools.asset_bundle_control import request_control
    if host_pid is None:
        result = subprocess.run(["powershell", "-NoProfile", "-Command",
            "@(Get-Process HD-Player -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Id) | ConvertTo-Json -Compress"],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=10)
        pids = json.loads(result.stdout.strip() or "[]")
        if isinstance(pids, int): pids = [pids]
    else:
        pids = [host_pid]
    failures = []
    for pid in pids:
        try:
            return request_control(pid)
        except (OSError, ValueError) as exc:
            failures.append(str(exc))
    raise RuntimeError("The v70 Windows importer is not available; inject its DLL first. " + "; ".join(failures))

def resume_tracer(device: Device, pid: int):
    state = device.root(f"cat /proc/{pid}/status", check=False).stdout
    if re.search(r"^State:\s*T\b", state, re.M):
        device.root(f"kill -CONT {pid}")

def root_upload(device: Device, local: Path, remote: str):
    temporary = "/data/local/tmp/so2-assets-upload-" + sha256(local)[:16]
    upload(device, local, temporary)
    try:
        device.root("cp " + shlex.quote(temporary) + " " + shlex.quote(remote))
        if device.root("sha256sum " + shlex.quote(remote)).stdout.split()[0] != sha256(local):
            raise RuntimeError("Root-stage hash mismatch")
    finally:
        device.root("rm -f " + shlex.quote(temporary), check=False)

def probe(device: Device, wait: float):
    deadline = time.monotonic() + wait
    records = []
    while time.monotonic() < deadline:
        records = device.targets()
        for item in records:
            if not item["tracer_pid"]: continue
            result = device.root(f"{INJECTOR} --probe-assets {item['pid']}", check=False)
            match = re.search(r"target=0x([a-fA-F0-9]+)", result.stdout)
            if result.returncode == 0 and match:
                return item, int(match[1], 16)
        time.sleep(.25)
    raise RuntimeError("Unity ExecuteTasks target is not ready or already belongs to a different helper; " + json.dumps(records))

def verify(device: Device, pid: int, remote_helper: str, local_helper: Path, expected_tracer: int, target: int | None):
    maps = parse_maps(device.root(f"cat /proc/{pid}/maps").stdout)
    helper_maps = [m for m in maps if normalized_map_path(str(m["path"])) == remote_helper]
    image_base = min((int(m["start"]) - int(m["offset"]) for m in helper_maps), default=0)
    expected = image_base + symbol_value(local_helper.read_bytes(), "so2_asset_execute_tasks") if image_base else 0
    hooks = inspect_hooks(device, pid, maps, TICK_RVA, [target] if target else [])
    matching = [h for h in hooks if h.get("state") == "literal_jump" and int(h["jump_destination"], 16) == expected]
    sockets = collect_sockets(device, pid)
    owned = [s for s in sockets["tcp"] if s["state"] == "ESTABLISHED" and s["remote"] in {"10.0.2.2:4444", "[::ffff:10.0.2.2]:4444"}]
    actual_tracer = tracer_pid(device, pid)
    checks = dict(exact_helper_mapped=bool(helper_maps), exact_dispatcher_installed=len(matching) == 1,
                  tracer_restored=actual_tracer == expected_tracer and expected_tracer > 0,
                  owned_asset_connection=bool(owned))
    return dict(installed=all(checks.values()), checks=checks, game_pid=pid,
        helper=remote_helper, helper_sha256=sha256(local_helper), helper_base=f"0x{image_base:x}",
        dispatcher=f"0x{expected:x}", hook=matching[0] if matching else None,
        actual_tracer_pid=actual_tracer, expected_tracer_pid=expected_tracer,
        asset_connections=owned)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", type=Path, default=Path(r"C:\Program Files\BlueStacks_nxt\HD-Adb.exe"))
    parser.add_argument("--serial", default="emulator-5554")
    parser.add_argument("--helper", type=Path, default=ROOT / "guest/assets/out/libso2_assets_arm64.so")
    parser.add_argument("--injector", type=Path, default=ROOT / "guest/out-root/remote_injector")
    parser.add_argument("--wait", type=float, default=45)
    parser.add_argument("--host-pid", type=int, help="Windows HD-Player PID; auto-detected when omitted")
    parser.add_argument("--evidence", type=Path, default=ROOT / "build/evidence/v70-assets/install.json")
    parser.add_argument("--transient", action="store_true",
                        help="Unlink the staged ARM library after verified live installation")
    args = parser.parse_args()
    evidence = {"installed": False, "mode": "nativebridge", "timeline": [], "commands": []}
    device = Device(args.adb.resolve(), args.serial)
    main_pid = original_tracer = 0
    released = False
    restored = False
    remote_helper = ""
    try:
        helper, injector = args.helper.resolve(), args.injector.resolve()
        check_elf(helper, 183, False); check_elf(injector, 62, True)
        device.select_root()
        evidence["host"] = host_status(args.host_pid)
        if not device.targets():
            device.command("shell", "monkey", "-p", "com.axlebolt.standoff2", "1")
        device.root("mkdir -p -m 700 " + shlex.quote(STAGE))
        root_upload(device, injector, INJECTOR)
        device.root("chmod 700 " + shlex.quote(INJECTOR))
        digest = sha256(helper)
        remote_helper = installed_lib_dir(device) + "/libso2_assets_" + digest[:12] + ".so"
        records = device.targets()
        existing = next((p for p in records if p["tracer_pid"] and mapped_exactly(device, p["pid"], remote_helper)), None)
        reuse_mapping = existing is not None
        if existing:
            result = verify(device, existing["pid"], remote_helper, helper, existing["tracer_pid"], None)
            if result["checks"]["exact_dispatcher_installed"]:
                evidence.update(result)
                evidence["already_installed"] = True
            else:
                existing = None
        if not existing:
            record, target = probe(device, args.wait)
            main_pid, original_tracer = record["pid"], record["tracer_pid"]
            if not reuse_mapping:
                temporary = STAGE + "/helper.so"
                root_upload(device, helper, temporary)
                device.root("cp " + shlex.quote(temporary) + " " + shlex.quote(remote_helper) + " && chmod 755 " + shlex.quote(remote_helper))
            actual_hash = device.root("sha256sum " + shlex.quote(remote_helper)).stdout.split()[0]
            if actual_hash != digest: raise RuntimeError("App helper hash mismatch")
            def run(command: str, timeout: int = 30):
                try:
                    r = device.root(command, check=False, timeout=timeout)
                except subprocess.TimeoutExpired as exc:
                    def decoded(value): return value.decode("utf-8", "replace") if isinstance(value, bytes) else value
                    evidence["commands"].append(dict(command=command, timeout=timeout, stdout=decoded(exc.stdout), stderr=decoded(exc.stderr)))
                    raise RuntimeError(f"Asset loader command timed out after {timeout}s") from exc
                evidence["commands"].append(dict(command=command, code=r.returncode, stdout=r.stdout, stderr=r.stderr))
                if r.returncode: raise RuntimeError((r.stderr + r.stdout).strip())
                return r
            evidence["timeline"].append(dict(stage="initial", tracer=original_tracer))
            run(f"{INJECTOR} --detach-trace {original_tracer} {main_pid}", 15)
            released = True
            if tracer_pid(device, main_pid) != 0: raise RuntimeError("Game tracer did not detach")
            evidence["timeline"].append(dict(stage="released", tracer=0))
            run(f"{INJECTOR} --assets {main_pid} {shlex.quote(remote_helper)}", 45)
            run(f"{INJECTOR} --attach-trace {original_tracer} {main_pid}", 15)
            resume_tracer(device, original_tracer)
            restored = tracer_pid(device, main_pid) == original_tracer
            if not restored: raise RuntimeError("Original tracer was not restored")
            evidence["timeline"].append(dict(stage="restored", tracer=original_tracer))
            # The helper's new worker thread may remain group-stopped after
            # ptrace ownership returns to BlueStacks.
            device.root(f"kill -CONT {main_pid}")
            evidence["timeline"].append(dict(stage="continued", tracer=tracer_pid(device, main_pid)))
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                result = verify(device, main_pid, remote_helper, helper, original_tracer, target)
                evidence.update(result)
                if result["installed"]: break
                time.sleep(.5)
            evidence["already_installed"] = False
        if not evidence.get("installed"): raise RuntimeError("Asset dispatcher verification failed")
        deadline = time.monotonic() + 10
        while True:
            status = host_status(args.host_pid)
            evidence["host"] = status
            if status["connected"] and status["ready"]: break
            if status["state"] == "error" or time.monotonic() >= deadline:
                evidence["installed"] = False
                raise RuntimeError("Unity main-thread importer is not ready: " + status["message"])
            time.sleep(.25)
        evidence["checks"]["unity_main_thread_ready"] = True
        evidence["runtime_prefab_verified"] = False
        return_code = 0
    except (OSError, RuntimeError) as exc:
        evidence["error"] = str(exc)
        return_code = 1
    finally:
        if released and not restored:
            try:
                recovery = device.root(f"{INJECTOR} --attach-trace {original_tracer} {main_pid}", check=False, timeout=15)
                evidence["recovery"] = dict(code=recovery.returncode, stdout=recovery.stdout, stderr=recovery.stderr,
                    tracer=tracer_pid(device, main_pid))
                if recovery.returncode == 0:
                    resume_tracer(device, original_tracer)
                    device.root(f"kill -CONT {main_pid}", check=False)
                    evidence["recovery"]["continued"] = True
                elif evidence["recovery"]["tracer"] not in (0, original_tracer):
                    evidence["recovery"]["blocked_by_injector"] = True
            except (OSError, RuntimeError) as exc:
                evidence["recovery_error"] = str(exc)
        if args.transient and remote_helper:
            try:
                quoted = shlex.quote(remote_helper)
                device.root("rm -f " + quoted + " && test ! -e " + quoted)
                evidence["transient_file_removed"] = True
                if evidence.get("installed"):
                    evidence["mapped_after_unlink"] = mapped_exactly(
                        device, evidence["game_pid"], remote_helper)
                    evidence["host_after_unlink"] = host_status(args.host_pid)
                    if not evidence["mapped_after_unlink"] or not (
                        evidence["host_after_unlink"]["connected"] and
                        evidence["host_after_unlink"]["ready"]):
                        raise RuntimeError("Importer stopped after unlink")
            except (OSError, RuntimeError) as exc:
                evidence["installed"] = False
                evidence["cleanup_error"] = str(exc)
                return_code = 1
        for staged in (STAGE + "/helper.so", INJECTOR):
            try:
                device.root("rm -f " + shlex.quote(staged), check=False)
            except (OSError, RuntimeError):
                pass
        args.evidence.parent.mkdir(parents=True, exist_ok=True)
        args.evidence.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(evidence, indent=2))
    return return_code

if __name__ == "__main__":
    raise SystemExit(main())
