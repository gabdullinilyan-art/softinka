#!/usr/bin/env python3
"""Static checks for the x86_64 Android remote injector."""

from __future__ import annotations

import argparse
import struct
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--manual-only", action="store_true")
    parser.add_argument("elf", type=Path)
    args = parser.parse_args()
    data = args.elf.read_bytes()
    if len(data) < 64 or data[:7] != b"\x7fELF\x02\x01\x01":
        raise SystemExit("expected ELF64 little-endian")
    elf_type, machine = struct.unpack_from("<HH", data, 16)
    entry = struct.unpack_from("<Q", data, 24)[0]
    if machine != 62:
        raise SystemExit(f"expected x86_64 e_machine=62, got {machine}")
    if elf_type not in (2, 3) or entry == 0:
        raise SystemExit("expected executable/shared-object with nonzero entry")
    required = {
        b"--probe-target",
        b"--detach-trace",
        b"--attach-trace",
        b"--manual-map",
        b"--probe-map",
        b"manual_map ok base=",
        b"manual_map hook target=",
        b"register restore failed",
    }
    if not args.manual_only:
        required.add(b"NativeBridge silent install ok")
    missing = sorted(item.decode("ascii") for item in required if item not in data)
    if missing:
        raise SystemExit("missing injector markers: " + ", ".join(missing))
    if args.manual_only:
        forbidden = (b"NativeBridge", b"dlopen\0", b"dlsym\0")
        present = [item.decode("ascii", "replace") for item in forbidden
                   if item in data]
        if present:
            raise SystemExit("manual-only binary retains bridge/dynamic-loader "
                             "references: " + ", ".join(present))
    print(f"remote injector: {args.elf.resolve()}")
    print("elf_x86_64: PASS")
    print("manual_only_without_nativebridge: PASS" if args.manual_only
          else "nativebridge_ptrace_restore_markers: PASS")
    print("runtime: NOT VERIFIED (requires root/debuggable Android target)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
