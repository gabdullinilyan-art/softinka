"""Install and verify both guest hooks through one NativeBridge library load."""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

GUEST = Path(__file__).resolve().parents[1]
ROOT = GUEST.parent
sys.path.insert(0, str(GUEST))
from observe_anticheat import DEFAULT_HOOK_RVA, parse_maps
from run_assets import TICK_RVA, host_status, verify as verify_assets
from run_silent import Device, cleanup_transient_files, normalized_map_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", type=Path, default=Path(r"C:\Program Files\BlueStacks_nxt\HD-Adb.exe"))
    parser.add_argument("--serial", default="emulator-5554")
    parser.add_argument("--host-pid", type=int)
    parser.add_argument("--helper", type=Path, default=GUEST / "combined/out/libso2_combined_arm64.so")
    parser.add_argument("--cleanup-only", action="store_true",
                        help="Remove and verify transient guest files without loading a helper")
    args = parser.parse_args()
    if not args.cleanup_only and args.host_pid is None:
        parser.error("--host-pid is required for installation")
    device = Device(args.adb.resolve(), args.serial)
    response = None
    failure = None
    cleanup_failure = None
    cleanup_armed = False
    try:
        device.select_root()
        cleanup_armed = True
        if args.cleanup_only:
            response = {"cleanup_verified": True}
        else:
            targets = device.targets()
            pids = {item["pid"] for item in targets}
            mains = [item for item in targets if item["ppid"] not in pids]
            if len(mains) != 1 or not mains[0]["tracer_pid"]:
                raise RuntimeError(f"Expected one traced main game process: {targets}")
            main = mains[0]
            maps = parse_maps(device.root(f"cat /proc/{main['pid']}/maps").stdout)
            prior = sorted({normalized_map_path(str(item["path"])) for item in maps
                            if Path(normalized_map_path(str(item["path"]))).name.startswith(
                                ("libso2_assets_", "libso2_runtime_ext", "libso2_combined_",
                                 "libso2_chams_"))})
            if prior:
                raise RuntimeError("Guest helper already mapped in this game PID; a second ARM library load hangs on this BlueStacks build: " + ", ".join(prior))
            command = [sys.executable, str(GUEST / "run_silent.py"), "--adb", str(args.adb),
                       "--serial", args.serial, "--helper", str(args.helper),
                       "--allow-app-lib", "--require-bridge", "--transient"]
            installed = subprocess.run(command, capture_output=True, text=True,
                                       encoding="utf-8", errors="replace", timeout=100)
            if installed.returncode:
                raise RuntimeError("Combined loader failed: " + (installed.stderr or installed.stdout).strip())
            shot = json.loads(installed.stdout)
            if shot.get("main_pid") != main["pid"] or not shot.get("installed"):
                raise RuntimeError("Shot hook was not verified in the original game PID")
            asset_target = int(shot["target"], 16) - DEFAULT_HOOK_RVA + TICK_RVA
            deadline = time.monotonic() + 15
            while True:
                assets = verify_assets(device, main["pid"], shot["app_helper"],
                                       args.helper.resolve(), main["tracer_pid"], asset_target)
                host = host_status(args.host_pid)
                if assets["installed"] and host["connected"] and host["ready"]:
                    break
                if time.monotonic() >= deadline:
                    raise RuntimeError("Asset hook or Unity host not ready: " + json.dumps(
                        {"assets": assets, "host": host}, ensure_ascii=True))
                time.sleep(.25)
            if device.targets() and main["pid"] not in {item["pid"] for item in device.targets()}:
                raise RuntimeError("Game PID changed after combined installation")
            response = {"installed": True, "game_pid": main["pid"], "shot": shot,
                        "assets": assets, "host": host}
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.TimeoutExpired) as error:
        failure = error
    finally:
        if cleanup_armed:
            try:
                cleanup_transient_files(device)
            except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
                cleanup_failure = error
    if failure is not None or cleanup_failure is not None:
        payload = {"installed": False, "error": str(failure or cleanup_failure)}
        if cleanup_failure is not None:
            payload["cleanup_error"] = str(cleanup_failure)
        print(json.dumps(payload, ensure_ascii=True), file=sys.stderr)
        return 1
    response["cleanup_verified"] = True
    print(json.dumps(response, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
