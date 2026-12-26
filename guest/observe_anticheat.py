#!/usr/bin/env python3
"""Read-only runtime observer for the Standoff 2 test environment.

The observer does not attach to the game or modify its memory. It reads procfs,
logcat, Android properties, and hashes of known staged files through adb/root,
then writes timestamped JSONL records for comparison between test phases.
"""

from __future__ import annotations

import argparse
import hashlib
import ipaddress
import json
import posixpath
import re
import shlex
import struct
import subprocess
import sys
import time
from collections import deque
from datetime import datetime, timezone
from pathlib import Path


DEFAULT_ADB = Path(r"C:\Program Files\BlueStacks_nxt\HD-Adb.exe")
DEFAULT_SERIAL = "emulator-5554"
DEFAULT_PACKAGE = "com.axlebolt.standoff2"
DEFAULT_HOOK_RVA = 0x9736EA8
DEFAULT_HELPER_NAME = "libso2_runtime_ext_arm64.so"
REMOTE_INJECTOR = "/data/local/tmp/so2-remote-injector"
REMOTE_HELPER = "/data/local/tmp/libso2_runtime_ext_arm64.so"

ORIGINAL_HOOK_BYTES = bytes.fromhex(
    "fe 5f bd a9 f6 57 01 a9 f4 4f 02 a9 b6 72 01 d0"
)
LITERAL_JUMP_PREFIX = bytes.fromhex("50 00 00 58 00 02 1f d6")

SU_PATHS = (
    "/system/app/Superuser.apk",
    "/sbin/su",
    "/system/bin/su",
    "/system/xbin/su",
    "/data/local/xbin/su",
    "/data/local/bin/su",
    "/system/sd/xbin/su",
    "/system/bin/failsafe/su",
    "/data/local/su",
    "/su/bin/su",
)

MAGISK_PATHS = (
    "/sbin/magisk",
    "/data/adb/magisk",
    "/cache/magisk.log",
    "/data/adb/magisk.img",
    "/data/adb/modules",
)

MAP_RE = re.compile(
    r"^([0-9a-fA-F]+)-([0-9a-fA-F]+)\s+([-rwxps]{4})\s+"
    r"([0-9a-fA-F]+)\s+\S+\s+\d+\s*(.*)$"
)
STATUS_RE = re.compile(r"^(\w+):\s*(.*)$")
SOCKET_RE = re.compile(r"^socket:\[(\d+)]$")
HEX_BYTE_RE = re.compile(r"\b[0-9a-fA-F]{2}\b")


def parse_int(value: str) -> int:
    return int(value, 0)


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds")


class Device:
    def __init__(self, adb: Path, serial: str):
        self.adb = str(adb)
        self.serial = serial
        self.su = ""

    def command(
        self,
        *args: str,
        check: bool = True,
        timeout: float = 30.0,
    ) -> subprocess.CompletedProcess[str]:
        result = subprocess.run(
            [self.adb, "-s", self.serial, *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if check and result.returncode:
            message = (result.stderr + result.stdout).strip()
            raise RuntimeError(message or f"adb exited with {result.returncode}")
        return result

    def root(
        self,
        command: str,
        check: bool = True,
        timeout: float = 30.0,
    ) -> subprocess.CompletedProcess[str]:
        shell_command = shlex.join([self.su, "-c", command])
        return self.command("shell", shell_command, check=check, timeout=timeout)

    def select_root(self) -> None:
        failures = []
        for candidate in ("/system/xbin/bstk/su", "su"):
            self.su = candidate
            result = self.root("id -u", check=False)
            if result.returncode == 0 and result.stdout.strip() == "0":
                return
            failures.append(f"{candidate}: {(result.stderr + result.stdout).strip()}")
        raise RuntimeError("Root unavailable; " + "; ".join(failures))

    def exact_pid(self, package: str) -> int | None:
        result = self.root("pidof " + shlex.quote(package), check=False)
        for value in result.stdout.split():
            if not value.isdecimal():
                continue
            pid = int(value)
            cmdline = self.root(f"cat /proc/{pid}/cmdline", check=False)
            if cmdline.returncode == 0 and cmdline.stdout.split("\0", 1)[0] == package:
                return pid
        return None


def parse_status(text: str) -> dict[str, object]:
    wanted = {
        "Name",
        "State",
        "Pid",
        "PPid",
        "TracerPid",
        "Uid",
        "Gid",
        "Threads",
        "VmPeak",
        "VmSize",
        "VmRSS",
        "voluntary_ctxt_switches",
        "nonvoluntary_ctxt_switches",
    }
    fields: dict[str, object] = {}
    for line in text.splitlines():
        match = STATUS_RE.match(line)
        if not match or match.group(1) not in wanted:
            continue
        key, value = match.groups()
        if key in {"Pid", "PPid", "TracerPid", "Threads"}:
            token = value.split()[0] if value.split() else "0"
            fields[key] = int(token) if token.isdecimal() else value
        else:
            fields[key] = value
    return fields


def parse_maps(text: str) -> list[dict[str, object]]:
    records = []
    for line in text.splitlines():
        match = MAP_RE.match(line)
        if not match:
            continue
        start, end, perms, offset, path = match.groups()
        records.append(
            {
                "start": int(start, 16),
                "end": int(end, 16),
                "perms": perms,
                "offset": int(offset, 16),
                "path": path.strip(),
                "raw": line,
            }
        )
    return records


def containing_map(
    maps: list[dict[str, object]], address: int, length: int = 1
) -> dict[str, object] | None:
    for entry in maps:
        if int(entry["start"]) <= address and address + length <= int(entry["end"]):
            return entry
    return None


def classify_maps(
    maps: list[dict[str, object]], helper_name: str
) -> dict[str, object]:
    helper = []
    anonymous_exec = []
    writable_exec = []
    unity = []
    for entry in maps:
        path = str(entry["path"])
        perms = str(entry["perms"])
        item = {
            "range": f"0x{int(entry['start']):x}-0x{int(entry['end']):x}",
            "size": int(entry["end"]) - int(entry["start"]),
            "perms": perms,
            "offset": f"0x{int(entry['offset']):x}",
            "path": path,
        }
        if helper_name in path:
            helper.append(item)
        if "x" in perms and (not path or path.startswith("[")):
            anonymous_exec.append(item)
        if all(flag in perms[:3] for flag in "rwx"):
            writable_exec.append(item)
        if path.endswith("/libunity.so") or path == "libunity.so":
            unity.append(item)
    return {
        "total": len(maps),
        "helper": helper,
        "anonymous_executable": anonymous_exec,
        "writable_executable": writable_exec,
        "libunity": unity,
    }


def derive_hook_targets(
    maps: list[dict[str, object]], hook_rva: int, explicit: list[int]
) -> list[int]:
    targets = set(explicit)
    for entry in maps:
        path = str(entry["path"])
        if not (path.endswith("/libunity.so") or path == "libunity.so"):
            continue
        if int(entry["offset"]) != 0:
            continue
        start = int(entry["start"])
        offset = int(entry["offset"])
        if start < offset:
            continue
        candidate = start - offset + hook_rva
        mapping = containing_map(maps, candidate, 16)
        if mapping is not None and "r" in str(mapping["perms"]):
            targets.add(candidate)
    return sorted(targets)


def read_memory(device: Device, pid: int, address: int, length: int) -> bytes | None:
    command = (
        f"dd if=/proc/{pid}/mem bs=1 skip={address} count={length} 2>/dev/null "
        "| od -An -v -tx1"
    )
    result = device.root(command, check=False, timeout=10)
    if result.returncode:
        return None
    values = HEX_BYTE_RE.findall(result.stdout)
    if len(values) != length:
        return None
    return bytes(int(value, 16) for value in values)


def hash_memory_page(device: Device, pid: int, address: int) -> str | None:
    page = address & ~0xFFF
    command = (
        f"dd if=/proc/{pid}/mem bs=4096 skip={page // 4096} count=1 2>/dev/null "
        "| od -An -v -tx1"
    )
    result = device.root(command, check=False, timeout=10)
    values = HEX_BYTE_RE.findall(result.stdout)
    if len(values) != 4096:
        return None
    data = bytes(int(value, 16) for value in values)
    return hashlib.sha256(data).hexdigest()


def inspect_hooks(
    device: Device,
    pid: int,
    maps: list[dict[str, object]],
    hook_rva: int,
    explicit: list[int],
) -> list[dict[str, object]]:
    records = []
    for address in derive_hook_targets(maps, hook_rva, explicit):
        data = read_memory(device, pid, address, 16)
        mapping = containing_map(maps, address, 16)
        state = "unreadable"
        destination = None
        if data == ORIGINAL_HOOK_BYTES:
            state = "original"
        elif data and len(data) == 16 and data[:8] == LITERAL_JUMP_PREFIX:
            destination = struct.unpack_from("<Q", data, 8)[0]
            state = "literal_jump" if destination else "invalid_literal_jump"
        elif data:
            state = "other"
        candidate_match = state in {"original", "literal_jump"}
        destination_mapping = (
            containing_map(maps, destination, 1) if destination is not None else None
        )
        records.append(
            {
                "address": f"0x{address:x}",
                "bytes": data.hex(" ") if data else None,
                "state": state,
                "candidate_match": candidate_match,
                "jump_destination": f"0x{destination:x}" if destination else None,
                "jump_destination_mapping": (
                    destination_mapping["raw"] if destination_mapping else None
                ),
                "page_sha256": (
                    hash_memory_page(device, pid, address) if candidate_match else None
                ),
                "mapping": mapping["raw"] if mapping else None,
            }
        )
    return records


def build_detection_signals(
    map_summary: dict[str, object],
    hooks: list[dict[str, object]],
) -> dict[str, object]:
    literal_hooks = [
        str(record["address"])
        for record in hooks
        if record.get("state") == "literal_jump"
    ]
    invalid_hooks = [
        str(record["address"])
        for record in hooks
        if record.get("state") in {"invalid_literal_jump", "other"}
    ]
    helper_mappings = list(map_summary.get("helper", []))
    anonymous_exec = list(map_summary.get("anonymous_executable", []))
    writable_exec = list(map_summary.get("writable_executable", []))
    return {
        "inline_hook_detected": bool(literal_hooks),
        "inline_hook_addresses": literal_hooks,
        "modified_hook_addresses": invalid_hooks,
        "helper_mapping_detected": bool(helper_mappings),
        "helper_mapping_count": len(helper_mappings),
        "anonymous_executable_count": len(anonymous_exec),
        "writable_executable_count": len(writable_exec),
        "high_confidence_client_tamper": bool(literal_hooks and helper_mappings),
    }


def collect_tasks(device: Device, pid: int) -> list[dict[str, object]]:
    command = f"""
for d in /proc/{pid}/task/[0-9]*; do
  [ -d \"$d\" ] || continue
  tid=${{d##*/}}
  comm=$(cat \"$d/comm\" 2>/dev/null)
  wchan=$(cat \"$d/wchan\" 2>/dev/null)
  syscall=$(cat \"$d/syscall\" 2>/dev/null)
  printf '%s\\t%s\\t%s\\t%s\\n' \"$tid\" \"$comm\" \"$wchan\" \"$syscall\"
done
""".strip()
    result = device.root(command, check=False, timeout=15)
    tasks = []
    for line in result.stdout.splitlines():
        parts = line.split("\t", 3)
        if len(parts) != 4 or not parts[0].isdecimal():
            continue
        tasks.append(
            {
                "tid": int(parts[0]),
                "comm": parts[1],
                "wchan": parts[2],
                "syscall": parts[3],
            }
        )
    return tasks


def collect_fd_targets(device: Device, pid: int) -> dict[int, str]:
    command = f"""
for f in /proc/{pid}/fd/[0-9]*; do
  [ -e \"$f\" ] || [ -L \"$f\" ] || continue
  printf '%s\\t%s\\n' \"${{f##*/}}\" \"$(readlink \"$f\" 2>/dev/null)\"
done
""".strip()
    result = device.root(command, check=False, timeout=15)
    records = {}
    for line in result.stdout.splitlines():
        fd, separator, target = line.partition("\t")
        if separator and fd.isdecimal():
            records[int(fd)] = target
    return records


def decode_endpoint(raw: str, ipv6: bool) -> str:
    address_hex, port_hex = raw.split(":", 1)
    try:
        if ipv6:
            packed = b"".join(
                bytes.fromhex(address_hex[index : index + 8])[::-1]
                for index in range(0, 32, 8)
            )
            parsed = ipaddress.IPv6Address(packed)
            address = (
                f"::ffff:{parsed.ipv4_mapped}"
                if parsed.ipv4_mapped is not None
                else str(parsed)
            )
        else:
            address = str(ipaddress.IPv4Address(bytes.fromhex(address_hex)[::-1]))
        port = int(port_hex, 16)
        return f"[{address}]:{port}" if ipv6 else f"{address}:{port}"
    except (ValueError, IndexError):
        return raw


def parse_tcp_table(text: str, ipv6: bool) -> list[dict[str, object]]:
    states = {
        "01": "ESTABLISHED",
        "02": "SYN_SENT",
        "03": "SYN_RECV",
        "04": "FIN_WAIT1",
        "05": "FIN_WAIT2",
        "06": "TIME_WAIT",
        "07": "CLOSE",
        "08": "CLOSE_WAIT",
        "09": "LAST_ACK",
        "0A": "LISTEN",
        "0B": "CLOSING",
    }
    records = []
    for line in text.splitlines()[1:]:
        parts = line.split()
        if len(parts) < 10:
            continue
        try:
            inode = int(parts[9])
        except ValueError:
            continue
        records.append(
            {
                "local": decode_endpoint(parts[1], ipv6),
                "remote": decode_endpoint(parts[2], ipv6),
                "state": states.get(parts[3].upper(), parts[3]),
                "uid": int(parts[7]) if parts[7].isdecimal() else parts[7],
                "inode": inode,
                "family": "tcp6" if ipv6 else "tcp",
            }
        )
    return records


def collect_sockets(device: Device, pid: int) -> dict[str, object]:
    fd_targets = collect_fd_targets(device, pid)
    inode_to_fds: dict[int, list[int]] = {}
    for fd, target in fd_targets.items():
        match = SOCKET_RE.match(target)
        if match:
            inode_to_fds.setdefault(int(match.group(1)), []).append(fd)

    records = []
    for name, ipv6 in (("tcp", False), ("tcp6", True)):
        result = device.root(f"cat /proc/{pid}/net/{name}", check=False)
        for socket in parse_tcp_table(result.stdout, ipv6):
            fds = inode_to_fds.get(int(socket["inode"]))
            if fds:
                socket["fds"] = sorted(fds)
                records.append(socket)
    return {
        "socket_fd_count": sum(len(value) for value in inode_to_fds.values()),
        "tcp": records,
        "all_fd_targets": {str(key): value for key, value in sorted(fd_targets.items())},
    }


def app_helper_path(device: Device, package: str, helper_name: str) -> str | None:
    result = device.root("pm path " + shlex.quote(package), check=False)
    match = re.search(r"^package:(.+)/base\.apk$", result.stdout, re.M)
    if not match:
        return None
    return posixpath.join(match.group(1), "lib", "arm64", helper_name)


def inspect_remote_file(device: Device, path: str) -> dict[str, object]:
    quoted = shlex.quote(path)
    command = (
        f"if [ -e {quoted} ]; then "
        f"stat -c '%s|%a|%u|%g|%Y|%F' {quoted}; "
        f"sha256sum {quoted}; "
        "else printf 'MISSING\\n'; fi"
    )
    result = device.root(command, check=False, timeout=15)
    lines = result.stdout.splitlines()
    if not lines or lines[0] == "MISSING":
        return {"path": path, "exists": False}
    stat_parts = lines[0].split("|", 5)
    digest = None
    if len(lines) > 1:
        match = re.match(r"^([0-9a-fA-F]{64})\b", lines[1])
        digest = match.group(1).lower() if match else None
    record: dict[str, object] = {"path": path, "exists": True, "sha256": digest}
    if len(stat_parts) == 6:
        record.update(
            {
                "size": int(stat_parts[0]),
                "mode": stat_parts[1],
                "uid": int(stat_parts[2]),
                "gid": int(stat_parts[3]),
                "mtime_epoch": int(stat_parts[4]),
                "type": stat_parts[5],
            }
        )
    return record


def collect_files(
    device: Device, package: str, helper_name: str
) -> list[dict[str, object]]:
    paths = [REMOTE_INJECTOR, REMOTE_HELPER]
    installed = app_helper_path(device, package, helper_name)
    if installed:
        paths.append(installed)
    return [inspect_remote_file(device, path) for path in paths]


def existing_paths(device: Device, paths: tuple[str, ...]) -> list[str]:
    command = "\n".join(
        f"[ -e {shlex.quote(path)} ] && printf '%s\\n' {shlex.quote(path)}"
        for path in paths
    )
    result = device.root(command, check=False)
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


def collect_root_inputs(device: Device) -> dict[str, object]:
    tags = device.command("shell", "getprop", "ro.build.tags", check=False).stdout.strip()
    su_present = existing_paths(device, SU_PATHS)
    magisk_present = existing_paths(device, MAGISK_PATHS)
    flags = {
        "test_keys": "test-keys" in tags,
        "su_path": bool(su_present),
        "magisk_path": bool(magisk_present),
    }
    return {
        "build_tags": tags,
        "present_su_paths": su_present,
        "present_magisk_paths": magisk_present,
        "flags": flags,
        "root_score": sum(1 for value in flags.values() if value),
    }


class LogcatDelta:
    def __init__(self, device: Device, limit: int):
        self.device = device
        self.limit = limit
        self._seen = set()
        self._order: deque[str] = deque()

    def collect(self, pid: int) -> list[str]:
        result = self.device.command(
            "logcat",
            "-d",
            "--pid",
            str(pid),
            "-v",
            "epoch",
            "-t",
            str(self.limit),
            check=False,
            timeout=15,
        )
        if result.returncode:
            fallback = self.device.command(
                "shell",
                "logcat",
                "-d",
                "-v",
                "epoch",
                "-t",
                str(self.limit),
                check=False,
                timeout=15,
            )
            text = fallback.stdout
            pid_pattern = re.compile(rf"\b{pid}\b")
            lines = [line for line in text.splitlines() if pid_pattern.search(line)]
        else:
            lines = result.stdout.splitlines()

        fresh = []
        for line in lines:
            fingerprint = hashlib.sha256(line.encode("utf-8", "replace")).hexdigest()
            if fingerprint in self._seen:
                continue
            self._seen.add(fingerprint)
            self._order.append(fingerprint)
            fresh.append(line)
        while len(self._order) > self.limit * 4:
            self._seen.discard(self._order.popleft())
        return fresh


class Observer:
    def __init__(self, device: Device, args: argparse.Namespace):
        self.device = device
        self.args = args
        self.logcat = LogcatDelta(device, args.logcat_lines)
        self.last_maps_hash: str | None = None
        self.previous_monotonic: float | None = None

    def sample(self, pid: int, sequence: int) -> dict[str, object]:
        started = time.monotonic()
        started_utc = utc_now()
        source_offsets: dict[str, float] = {}
        status_result = self.device.root(f"cat /proc/{pid}/status", check=False)
        source_offsets["status"] = time.monotonic() - started
        maps_result = self.device.root(f"cat /proc/{pid}/maps", check=False, timeout=15)
        source_offsets["maps"] = time.monotonic() - started
        if status_result.returncode or maps_result.returncode:
            raise RuntimeError(f"Process {pid} disappeared or procfs became unreadable")

        maps_text = maps_result.stdout
        maps_hash = hashlib.sha256(maps_text.encode("utf-8", "replace")).hexdigest()
        maps_changed = maps_hash != self.last_maps_hash
        parsed_maps = parse_maps(maps_text)
        root_inputs = collect_root_inputs(self.device)
        source_offsets["root_inputs"] = time.monotonic() - started
        hooks = inspect_hooks(
            self.device,
            pid,
            parsed_maps,
            self.args.hook_rva,
            self.args.target,
        )
        source_offsets["hooks"] = time.monotonic() - started
        map_summary = classify_maps(parsed_maps, self.args.helper_name)
        detection_signals = build_detection_signals(map_summary, hooks)
        tasks = collect_tasks(self.device, pid)
        source_offsets["tasks"] = time.monotonic() - started
        sockets = collect_sockets(self.device, pid)
        source_offsets["sockets"] = time.monotonic() - started
        files = collect_files(self.device, self.args.package, self.args.helper_name)
        source_offsets["files"] = time.monotonic() - started
        logcat_delta = self.logcat.collect(pid)
        source_offsets["logcat"] = time.monotonic() - started
        finished = time.monotonic()
        record: dict[str, object] = {
            "record_type": "sample",
            "phase": self.args.phase,
            "sequence": sequence,
            "timestamp_utc": started_utc,
            "collection_finished_utc": utc_now(),
            "monotonic_seconds": started,
            "actual_interval_seconds": (
                None
                if self.previous_monotonic is None
                else started - self.previous_monotonic
            ),
            "pid": pid,
            "status": parse_status(status_result.stdout),
            "root_inputs": root_inputs,
            "maps_sha256": maps_hash,
            "maps_changed": maps_changed,
            "map_summary": map_summary,
            "detection_signals": detection_signals,
            "hooks": hooks,
            "tasks": tasks,
            "sockets": sockets,
            "files": files,
            "logcat_delta": logcat_delta,
            "source_offsets_seconds": source_offsets,
        }
        if maps_changed or self.args.full_maps_every_sample:
            record["maps"] = maps_text.splitlines()
        record["collection_seconds"] = finished - started
        self.last_maps_hash = maps_hash
        self.previous_monotonic = started
        return record


def wait_for_pid(device: Device, package: str, timeout: float) -> int:
    deadline = time.monotonic() + timeout
    while True:
        pid = device.exact_pid(package)
        if pid is not None:
            return pid
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Exact process is not running: {package}")
        time.sleep(0.25)


def default_output(phase: str) -> Path:
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    return Path(__file__).parent / "out-observer" / f"{stamp}-{phase}.jsonl"


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", type=Path, default=DEFAULT_ADB)
    parser.add_argument("--serial", default=DEFAULT_SERIAL)
    parser.add_argument("--package", default=DEFAULT_PACKAGE)
    parser.add_argument("--phase", default="snapshot")
    parser.add_argument(
        "--output",
        type=Path,
        help="JSONL output path; defaults to guest/out-observer/<time>-<phase>.jsonl",
    )
    parser.add_argument(
        "--append",
        action="store_true",
        help="Append to an existing output instead of protecting it from overwrite",
    )
    parser.add_argument(
        "--duration",
        type=float,
        default=0.0,
        help="Watch duration in seconds; zero captures one sample",
    )
    parser.add_argument("--interval", type=float, default=1.0)
    parser.add_argument("--wait-process", type=float, default=0.0)
    parser.add_argument("--hook-rva", type=parse_int, default=DEFAULT_HOOK_RVA)
    parser.add_argument(
        "--target",
        type=parse_int,
        action="append",
        default=[],
        help="Additional absolute target address; repeat as needed",
    )
    parser.add_argument("--helper-name", default=DEFAULT_HELPER_NAME)
    parser.add_argument("--logcat-lines", type=int, default=300)
    parser.add_argument("--full-maps-every-sample", action="store_true")
    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    if args.duration < 0:
        parser.error("--duration must be non-negative")
    if args.interval < 0.05:
        parser.error("--interval must be at least 0.05 seconds")
    if args.wait_process < 0:
        parser.error("--wait-process must be non-negative")
    if args.logcat_lines < 1:
        parser.error("--logcat-lines must be positive")

    output = (args.output or default_output(args.phase)).resolve()
    device = Device(args.adb.resolve(), args.serial)
    try:
        device.select_root()
        pid = wait_for_pid(device, args.package, args.wait_process)
        output.parent.mkdir(parents=True, exist_ok=True)
        observer = Observer(device, args)
        meta = {
            "record_type": "meta",
            "timestamp_utc": utc_now(),
            "phase": args.phase,
            "package": args.package,
            "pid": pid,
            "serial": args.serial,
            "root_binary": device.su,
            "hook_rva": f"0x{args.hook_rva:x}",
            "observer_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        }
        sequence = 0
        started = time.monotonic()
        mode = "a" if args.append else "x"
        with output.open(mode, encoding="utf-8", newline="\n") as stream:
            stream.write(json.dumps(meta, ensure_ascii=True) + "\n")
            stream.flush()
            while True:
                record = observer.sample(pid, sequence)
                stream.write(json.dumps(record, ensure_ascii=True) + "\n")
                stream.flush()
                sequence += 1
                if args.duration == 0 or time.monotonic() - started >= args.duration:
                    break
                deadline = started + sequence * args.interval
                time.sleep(max(0.0, deadline - time.monotonic()))
        print(
            json.dumps(
                {"output": str(output), "pid": pid, "samples": sequence},
                ensure_ascii=True,
            )
        )
        return 0
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(json.dumps({"error": str(error)}, ensure_ascii=True), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
