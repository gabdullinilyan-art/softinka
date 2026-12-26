"""Check both hook entry points and native targets in the combined ARM ELF."""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from silent.verify_hook_abi import exported_names, section_table, symbol_value

COMMAND_PROFILES = {
    0x9456D10: bytes.fromhex(
        "FF 43 02 D1 E9 23 04 6D FE 2B 00 F9 F8 5F 06 A9"),
    0x94558AC: bytes.fromhex(
        "FF 03 03 D1 EB 2B 04 6D E9 23 05 6D FD 7B 06 A9"),
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--no-serializer-observers", action="store_true")
    args = parser.parse_args()
    no_serializers = args.no_serializer_observers
    data = args.binary.read_bytes()
    section_table(data)
    exports = exported_names(data)
    required = {
        "Java_com_codex_silent_Bridge_installAt",
        "Java_com_codex_assets_Bridge_installAt",
    }
    missing = required - exports
    if missing:
        raise ValueError(f"Missing JNI exports: {sorted(missing)}")
    required_hooks = ["hook_owsv", "hook_hit_request",
                      "so2_asset_execute_tasks"]
    if not no_serializers:
        required_hooks.extend(("hook_command_write", "hook_command_compress"))
    for name in required_hooks:
        value = symbol_value(data, name)
        if value <= 0:
            raise ValueError(f"Invalid {name} address")
        print(f"{name}=0x{value:x}")
    if not no_serializers:
        for rva, signature in COMMAND_PROFILES.items():
            if data.count(signature) != 1:
                raise ValueError(f"Command writer signature missing/duplicate at 0x{rva:x}")
            print(f"embedded_command_signature=0x{rva:x} PASS")
    if no_serializers:
        print("Combined ARM64 helper: serializer observers disabled by build")
    else:
        print("Combined ARM64 helper: JNI entries and hook targets present")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
