#!/usr/bin/env python3
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

from make_fx3_qspi_image import MIB, layout, parse_size

RP2350_SRAM_SIZE = 520 * 1024


def colors() -> tuple[str, str, str, str]:
    if sys.stdout.isatty() and not os.environ.get("NO_COLOR") and \
            os.environ.get("TERM", "dumb") != "dumb":
        return "\033[1m", "\033[32m", "\033[31m", "\033[0m"
    return "", "", "", ""


def format_size(size: int) -> str:
    return f"{size:,} bytes ({size / 1024:.1f} KiB)"


def ram_sections(output: str) -> dict[str, tuple[int, int]]:
    sections = {}
    for line in output.splitlines():
        fields = line.split()
        if len(fields) != 3 or not fields[0].startswith("."):
            continue
        try:
            size, address = int(fields[1], 0), int(fields[2], 0)
        except ValueError:
            continue
        if 0x20000000 <= address < 0x20000000 + RP2350_SRAM_SIZE:
            sections[fields[0]] = size, address
    return sections


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Report SuperFX3 firmware size and verify the QSPI firmware partition."
    )
    parser.add_argument("firmware", type=Path, help="Built superfx3.bin")
    parser.add_argument("elf", type=Path, help="Built superfx3.elf")
    parser.add_argument("--size-tool", default="arm-none-eabi-size",
                        help="GNU size executable")
    parser.add_argument("--flash-size", type=parse_size, default=512 * 1024,
                        help="smallest supported fitted QSPI size in bytes (default 512 KiB)")
    args = parser.parse_args()
    try:
        limit, _, _ = layout(args.flash_size, MIB)
    except ValueError as exc:
        parser.error(str(exc))

    if not args.firmware.is_file():
        parser.error(f"firmware binary not found: {args.firmware}")
    if not args.elf.is_file():
        parser.error(f"ELF file not found: {args.elf}")

    bold, green, red, reset = colors()

    print()
    print("== SuperFX3 firmware sizing ==")

    size_output = ""
    try:
        result = subprocess.run(
            [args.size_tool, str(args.elf)],
            check=False,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        size_output = result.stdout
        if size_output:
            print(size_output.rstrip())
        if result.returncode != 0 and result.stderr:
            print(result.stderr.rstrip(), file=sys.stderr)
    except OSError as exc:
        print(f"Warning: unable to run {args.size_tool}: {exc}")

    ram_ok = True
    try:
        sections_result = subprocess.run([args.size_tool, "-A", str(args.elf)],
                                        check=False, text=True, capture_output=True)
        sections = ram_sections(sections_result.stdout)
    except OSError:
        sections = {}
    if sections:
        # GNU's Berkeley summary can classify SRAM code as text and omit dummy
        # stack sections. Count by runtime address, including stack/heap reserves.
        reserved = sum(size for size, _ in sections.values())
        remaining_ram = RP2350_SRAM_SIZE - reserved
        main_end = max((address + size for size, address in sections.values()
                        if address < 0x20080000), default=0x20000000)
        ram_ok = remaining_ram >= 0 and main_end <= 0x20080000 and all(
            address + size <= 0x20000000 + RP2350_SRAM_SIZE for size, address in sections.values())
        print()
        print(f"SRAM sections  : {format_size(reserved)} (includes code, heap and stacks)")
        print(f"RP2350 SRAM    : {format_size(RP2350_SRAM_SIZE)}")
        print(f"Main RAM margin: {format_size(0x20080000 - main_end)} beyond reserved heap")
        if ".heap" in sections:
            print(f"Main heap space: {format_size(0x20080000 - sections['.heap'][1])}")
        for name, label in ((".stack_dummy", "Core 0 stack"), (".stack1_dummy", "Core 1 stack")):
            if name in sections:
                print(f"{label:<15}: {format_size(sections[name][0])}")
        print(f"{bold}{green if ram_ok else red}SRAM reservation: {'PASS' if ram_ok else 'FAIL'}{reset}")

    actual = args.firmware.stat().st_size
    remaining = limit - actual
    percent = actual * 100.0 / limit

    print()
    print(f"Firmware binary : {format_size(actual)}")
    print(f"Partition limit : {format_size(limit)}")
    print(f"Partition used  : {percent:.1f}%")

    if remaining >= 0 and ram_ok:
        print(f"Headroom        : {format_size(remaining)}")
        print(f"{bold}{green}Firmware size: PASS{reset}")
        return 0

    if remaining < 0:
        print(f"Overflow        : {format_size(-remaining)}")
    print(f"{bold}{red}Firmware size: FAIL{reset}")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
