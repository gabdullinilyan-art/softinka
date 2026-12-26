"""Start the existing Android executable through BlueStacks' bundled su.

This is a process launcher, not an in-process library injector. It never sets
wrap/LD_PRELOAD, changes emulator configuration, or restarts the target app.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys
import time
import uuid


REMOTE = "/data/local/tmp/so2-root-agent"
PROGRAM = REMOTE + "/agent"
STATE = REMOTE + "/process"
LOG = REMOTE + "/stdout.log"
PACKAGE = "com.axlebolt.standoff2"


class Device:
    def __init__(self, adb, serial):
        self.adb = str(adb)
        self.serial = serial
        self.su = None

    def command(self, *args, check=True):
        result = subprocess.run(
            [self.adb, "-s", self.serial, *args], capture_output=True,
            text=True, encoding="utf-8", errors="replace", timeout=30,
        )
        if check and result.returncode:
            raise RuntimeError((result.stderr + result.stdout).strip())
        return result

    def root(self, command, check=True):
        # adb shell joins arguments into a remote shell command. Quote both the
        # su executable and the entire -c argument for that shell, not Windows.
        return self.command(
            "shell", shlex.join([self.su, "-c", command]), check=check
        )

    def select_root(self):
        failures = []
        for candidate in ("/system/xbin/bstk/su", "su"):
            self.su = candidate
            result = self.root("id -u", check=False)
            if result.returncode == 0 and result.stdout.strip() == "0":
                return
            failures.append(f"{candidate}: {(result.stderr + result.stdout).strip()}")
        self.su = None
        raise RuntimeError("Root unavailable; " + "; ".join(failures))

    def targets(self):
        result = self.root("pidof " + shlex.quote(PACKAGE), check=False)
        found = []
        for item in result.stdout.split():
            if not item.isdecimal():
                continue
            target = int(item)
            cmdline = self.root(f"cat /proc/{target}/cmdline", check=False)
            if cmdline.returncode or cmdline.stdout.split("\0")[0] != PACKAGE:
                continue
            status = self.root(f"cat /proc/{target}/status", check=False)
            fields = dict(re.findall(r"^(\w+):\s*([^\n]*)", status.stdout, re.M))
            if not fields:
                continue
            found.append({
                "pid": target,
                "uid": int(fields["Uid"].split()[0]),
                "tracer_pid": int(fields.get("TracerPid", "0")),
                "rss_kb": int(fields.get("VmRSS", "0").split()[0]),
            })
        return sorted(found, key=lambda item: item["rss_kb"], reverse=True)

    def snapshot(self):
        return {
            "root_shell": self.su,
            "uid": int(self.root("id -u").stdout.strip()),
            "abi": self.root("getprop ro.product.cpu.abi").stdout.strip(),
            "native_bridge": self.root("getprop ro.dalvik.vm.native.bridge").stdout.strip(),
            "wrapper": self.root("getprop wrap." + PACKAGE).stdout.strip(),
            "targets": self.targets(),
        }

    def running(self):
        record = self.root("cat " + STATE, check=False)
        if record.returncode:
            return None
        parts = record.stdout.strip().split()
        if len(parts) != 2 or not all(part.isdecimal() for part in parts):
            raise RuntimeError("Malformed launcher process record")
        agent_pid, start_time = parts
        stat = self.root(f"cat /proc/{agent_pid}/stat", check=False)
        if stat.returncode:
            return None
        fields = stat.stdout.rsplit(")", 1)[-1].split()
        if len(fields) < 20 or fields[0] == "Z" or fields[19] != start_time:
            return None
        executable = self.root(f"readlink /proc/{agent_pid}/exe", check=False)
        if executable.returncode or executable.stdout.strip() != PROGRAM:
            return None
        return int(agent_pid)

    def log(self):
        return self.root("tail -n 30 " + LOG, check=False).stdout.strip()


def check_payload(path):
    with path.open("rb") as stream:
        header = stream.read(64)
    if len(header) < 64 or header[:6] != b"\x7fELF\x02\x01":
        raise RuntimeError("Payload must be an ELF64 little-endian executable")
    kind, machine = struct.unpack_from("<HH", header, 16)
    entry = struct.unpack_from("<Q", header, 24)[0]
    if machine != 62 or kind not in (2, 3) or entry == 0:
        raise RuntimeError("Expected executable x86_64 ELF, not an ARM64 helper or .so")
    with path.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    return digest


def start(device, payload, target_pid):
    existing = device.running()
    if existing:
        raise RuntimeError(f"Managed agent already running: pid={existing}; use status or stop")
    snapshot = device.snapshot()
    if snapshot["abi"] != "x86_64":
        raise RuntimeError("This build requires an x86_64 Android runtime")
    targets = snapshot["targets"]
    if not targets:
        raise RuntimeError("Game process is not running; open the game before starting the agent")
    target = next((item for item in targets if item["pid"] == target_pid), None) if target_pid else targets[0]
    if target is None:
        raise RuntimeError("Requested PID does not match the game's current cmdline")
    expected = check_payload(payload)
    stage = "/data/local/tmp/so2-agent-upload-" + uuid.uuid4().hex
    try:
        device.command("push", str(payload), stage)
        actual = device.root("sha256sum " + stage).stdout.split()[0].lower()
        if actual != expected:
            raise RuntimeError("Uploaded payload hash mismatch")
        device.root(
            "umask 077; mkdir -p " + REMOTE + " && chmod 700 " + REMOTE
            + " && cp " + stage + " " + PROGRAM + " && chmod 700 " + PROGRAM
        )
        # New executable is a separate process. A start-time token prevents a
        # stale PID file from making stop() terminate a different process.
        device.root(
            f"SO2_AGENT_STDOUT=1 nohup {PROGRAM} {target['pid']} > {LOG} 2>&1 < /dev/null & "
            "child=$!; "
            'token=$(awk \'{print $22}\' /proc/$child/stat); '
            f'printf "%s %s\\n" "$child" "$token" > {STATE}'
        )
    finally:
        device.root("rm -f " + stage, check=False)
    time.sleep(1)
    agent_pid = device.running()
    if not agent_pid:
        raise RuntimeError("Agent exited during startup: " + device.log())
    snapshot.update({
        "agent_pid": agent_pid, "target_pid": target["pid"],
        "payload_sha256": expected, "log": LOG,
        "in_process_hook_verified": False,
    })
    return snapshot


def stop(device):
    agent_pid = device.running()
    if not agent_pid:
        return {"stopped": False, "reason": "managed agent is not running"}
    device.root(f"kill -TERM {agent_pid}")
    for _ in range(20):
        if not device.running():
            return {"stopped": True, "agent_pid": agent_pid}
        time.sleep(0.1)
    raise RuntimeError(f"Agent {agent_pid} did not stop after SIGTERM; no SIGKILL sent")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("probe", "start", "status", "stop"))
    parser.add_argument("--adb", default=r"C:\Program Files\BlueStacks_nxt\HD-Adb.exe")
    parser.add_argument("--serial", default="emulator-5554")
    parser.add_argument("--payload", type=Path, default=Path(__file__).parent / "out-root" / "agent")
    parser.add_argument("--target-pid", type=int)
    args = parser.parse_args()
    device = Device(args.adb, args.serial)
    try:
        device.select_root()
        if args.action == "probe":
            result = device.snapshot()
        elif args.action == "start":
            result = start(device, args.payload.resolve(), args.target_pid)
        elif args.action == "stop":
            result = stop(device)
        else:
            result = {"agent_pid": device.running(), "log": device.log()}
        print(json.dumps(result, indent=2, ensure_ascii=True))
        return 0
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(json.dumps({"error": str(error)}, ensure_ascii=True), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
