"""Control the AssetBundle importer in a running Windows host through its local pipe."""
import argparse
import ctypes
from ctypes import wintypes
import json
import math
from pathlib import Path
import struct
import sys
import time

MAGIC = 0x41424331
VERSION = 1
PATH_UNITS = 4096
ASSET_BYTES = 512
REQUEST = struct.Struct("<4I8192s512s")
RESPONSE = struct.Struct("<8I512s")
STATES = {0: "waiting", 1: "idle", 2: "loading", 3: "active", 4: "error"}
RESULTS = {0: "ok", 1: "invalid_request", 2: "not_ready", 3: "operation_pending"}


def encode_request(operation, path="", asset="", follow=False):
    if "\0" in path or "\0" in asset:
        raise ValueError("Paths and prefab names cannot contain NUL")
    encoded_path = path.encode("utf-16-le")
    encoded_asset = asset.encode("utf-8")
    if len(encoded_path) >= PATH_UNITS * 2 or len(encoded_asset) >= ASSET_BYTES:
        raise ValueError("Path exceeds 4095 UTF-16 units or prefab name exceeds 511 UTF-8 bytes")
    return REQUEST.pack(MAGIC, VERSION, operation, int(follow), encoded_path, encoded_asset)


def exchange(pid, payload):
    if sys.platform != "win32":
        raise OSError("This controller requires Windows")
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                                  wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.WaitNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD]
    kernel.WaitNamedPipeW.restype = wintypes.BOOL
    for name in ("ReadFile", "WriteFile"):
        function = getattr(kernel, name)
        function.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD,
                             ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
        function.restype = wintypes.BOOL
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel.CloseHandle.restype = wintypes.BOOL
    name = rf"\\.\pipe\SO2AssetBundles-{pid}"
    deadline = time.monotonic() + 3
    while True:
        handle = kernel.CreateFileW(name, 0xC0000000, 0, None, 3, 0, None)
        if handle != ctypes.c_void_p(-1).value:
            break
        error = ctypes.get_last_error()
        if error not in (2, 231) or time.monotonic() >= deadline:
            raise ctypes.WinError(error)
        kernel.WaitNamedPipeW(name, 100)
        time.sleep(.025)
    try:
        buffer = ctypes.create_string_buffer(payload)
        offset = 0
        while offset < len(payload):
            count = wintypes.DWORD()
            if not kernel.WriteFile(handle, ctypes.byref(buffer, offset), len(payload) - offset, ctypes.byref(count), None):
                raise ctypes.WinError(ctypes.get_last_error())
            if not count.value:
                raise OSError("Local control pipe closed while writing")
            offset += count.value
        data = ctypes.create_string_buffer(RESPONSE.size)
        offset = 0
        while offset < RESPONSE.size:
            count = wintypes.DWORD()
            if not kernel.ReadFile(handle, ctypes.byref(data, offset), RESPONSE.size - offset, ctypes.byref(count), None):
                raise ctypes.WinError(ctypes.get_last_error())
            if not count.value:
                raise OSError("Local control pipe closed while reading")
            offset += count.value
    finally:
        kernel.CloseHandle(handle)
    magic, version, result, connected, ready, state, loaded, sequence, message = RESPONSE.unpack(data.raw)
    if magic != MAGIC or version != VERSION or result not in RESULTS or state not in STATES or connected > 1 or ready > 1 or loaded > 1 or b"\0" not in message:
        raise ValueError("Invalid response from local AssetBundle control pipe")
    return {"pid": pid, "result": RESULTS[result], "connected": bool(connected), "ready": bool(ready),
            "state": STATES[state], "loaded": bool(loaded), "sequence": sequence,
            "message": message.split(b"\0", 1)[0].decode("utf-8", errors="replace")}


def request_control(pid: int, operation: str = "status", path: str = "", asset: str = "", follow: bool = False) -> dict:
    """Perform one local status/load/unload request; no injection or process changes."""
    if pid <= 0:
        raise ValueError("PID must be positive")
    operations = {"status": 0, "load": 1, "unload": 2}
    if operation not in operations:
        raise ValueError("Operation must be status, load, or unload")
    if operation == "load" and (not path or not asset):
        raise ValueError("Loading requires a bundle path and prefab asset path")
    return exchange(pid, encode_request(operations[operation], str(Path(path).resolve()) if operation == "load" else "", asset, follow))


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pid", type=int, required=True, help="PID of the Windows host, e.g. HD-Player.exe")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("status")
    load = commands.add_parser("load")
    load.add_argument("path", type=Path)
    load.add_argument("--asset", required=True, help="Full prefab asset path inside the bundle")
    load.add_argument("--follow", action="store_true", help="Follow the main camera position")
    unload = commands.add_parser("unload")
    for command in (load, unload):
        command.add_argument("--wait", action="store_true", help="Wait for this command to complete")
        command.add_argument("--timeout", type=float, default=60, help="Completion timeout in seconds")
    args = parser.parse_args()
    try:
        if args.pid <= 0:
            raise ValueError("PID must be positive")
        if getattr(args, "wait", False) and (not math.isfinite(args.timeout) or args.timeout <= 0):
            raise ValueError("Timeout must be finite and positive")
        operation = {"status": 0, "load": 1, "unload": 2}[args.command]
        payload = encode_request(operation, str(args.path.resolve()) if operation == 1 else "",
                                 args.asset if operation == 1 else "", args.follow if operation == 1 else False)
        response = exchange(args.pid, payload)
        if getattr(args, "wait", False) and response["result"] == "ok":
            sequence = response["sequence"]
            deadline = time.monotonic() + args.timeout
            expected = "active" if operation == 1 else "idle"
            while response["sequence"] != sequence or response["state"] not in (expected, "error"):
                if not response["connected"]:
                    raise OSError("Guest disconnected before command completion")
                if response["sequence"] > sequence:
                    raise OSError("Command was superseded by another importer action")
                if time.monotonic() >= deadline:
                    raise TimeoutError(f"AssetBundle command {sequence} did not complete within {args.timeout:g} seconds")
                time.sleep(.15)
                response = exchange(args.pid, encode_request(0))
        print(json.dumps(response, ensure_ascii=False))
        return 0 if response["result"] == "ok" and response["state"] != "error" else 1
    except (OSError, ValueError) as error:
        print(json.dumps({"pid": args.pid, "result": "controller_error", "message": str(error)}, ensure_ascii=False))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
