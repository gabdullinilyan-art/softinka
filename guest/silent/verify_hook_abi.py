#!/usr/bin/env python3
"""Offline verifier for the ARM64 silent-hook shared object."""

from __future__ import annotations

import argparse
import struct
from pathlib import Path


EXPECTED = bytes.fromhex("FE 5F BD A9 F6 57 01 A9 F4 4F 02 A9 B6 72 01 D0")
EXPORT = "Java_com_codex_silent_Bridge_install"


def section_table(data: bytes):
    if data[:7] != b"\x7fELF\x02\x01\x01":
        raise ValueError("expected little-endian ELF64")
    if struct.unpack_from("<H", data, 18)[0] != 183:
        raise ValueError("expected AArch64 e_machine=183")
    shoff = struct.unpack_from("<Q", data, 40)[0]
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 58)
    if shentsize < 64 or shoff + shentsize * shnum > len(data):
        raise ValueError("invalid section table")
    raw = []
    for i in range(shnum):
        off = shoff + i * shentsize
        raw.append(struct.unpack_from("<IIQQQQIIQQ", data, off))
    names_section = raw[shstrndx]
    names = data[names_section[4] : names_section[4] + names_section[5]]
    named = {}
    for section in raw:
        end = names.find(b"\0", section[0])
        if end >= 0:
            named[names[section[0] : end].decode("ascii", "replace")] = section
    return named


def exported_names(data: bytes) -> set[str]:
    named = section_table(data)
    if ".dynsym" not in named or ".dynstr" not in named:
        return set()
    sym = named[".dynsym"]
    strings = named[".dynstr"]
    result = set()
    entry_size = sym[9] or 24
    for off in range(sym[4], sym[4] + sym[5], entry_size):
        if off + 24 > len(data):
            break
        name_off = struct.unpack_from("<I", data, off)[0]
        if name_off >= strings[5]:
            continue
        start = strings[4] + name_off
        end = data.find(b"\0", start, strings[4] + strings[5])
        if end >= 0:
            result.add(data[start:end].decode("utf-8", "replace"))
    return result


def symbol_value(data: bytes, symbol_name: str, symbol_type: int = 2) -> int:
    named = section_table(data)
    values = set()
    for symbol_section_name, string_section_name in (
        (".symtab", ".strtab"),
        (".dynsym", ".dynstr"),
    ):
        symbol_section = named.get(symbol_section_name)
        string_section = named.get(string_section_name)
        if symbol_section is None or string_section is None:
            continue
        entry_size = symbol_section[9] or 24
        for off in range(
            symbol_section[4],
            symbol_section[4] + symbol_section[5],
            entry_size,
        ):
            if off + 24 > len(data):
                break
            name_off, info, _, section_index, value, _ = struct.unpack_from(
                "<IBBHQQ", data, off
            )
            if (section_index == 0 or info & 0x0F != symbol_type
                    or name_off >= string_section[5]):
                continue
            start = string_section[4] + name_off
            end = data.find(b"\0", start, string_section[4] + string_section[5])
            if end < 0:
                continue
            name = data[start:end].decode("utf-8", "replace")
            if name == symbol_name:
                values.add(value)
    if len(values) != 1:
        raise ValueError(
            f"expected one defined ELF symbol {symbol_name!r}, found {sorted(values)}"
        )
    return values.pop()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("elf", type=Path)
    args = parser.parse_args()
    data = args.elf.read_bytes()
    section_table(data)
    exports = exported_names(data)
    hook_rva = symbol_value(data, "hook_owsv")
    checks = {
        "elf_aarch64": True,
        "jni_install_export": EXPORT in exports,
        "hook_signature_embedded": data.count(EXPECTED) == 1,
        "hook_symbol_rva_valid": hook_rva > 0,
    }
    print(f"hook ELF: {args.elf.resolve()}")
    for key, value in checks.items():
        print(f"{key}: {'PASS' if value else 'FAIL'}")
    print(f"hook_owsv_rva: 0x{hook_rva:x}")
    print("jni_shorty_contract: JJ (checked by NativeBridge loader)")
    print("runtime: NOT VERIFIED (requires ARM64 execution/NativeBridge host)")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
