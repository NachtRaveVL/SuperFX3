#!/usr/bin/env python3
"""Build a raw QSPI image matching the fitted-device partition geometry."""

from __future__ import annotations

import argparse
from pathlib import Path

KIB = 1024
MIB = 1024 * KIB
MAX_XIP_SIZE = 16 * MIB
QSPI_FLASH_SIZE = 4 * MIB
FX3_FIRMWARE_SIZE = 496 * KIB
SAVE_SLOT_SIZE = 132 * KIB


def parse_size(value: str) -> int:
    text = value.strip().lower()
    multiplier = 1
    if text.endswith("m"):
        multiplier = MIB
        text = text[:-1]
    elif text.endswith("k"):
        multiplier = KIB
        text = text[:-1]
    return int(text, 0) * multiplier


def layout(physical_size: int, nor_size: int, xip_limit: int = MAX_XIP_SIZE) -> tuple[int, int, int]:
    """Return firmware reservation, ROM offset, and accessible flash size in bytes."""
    if (not 512 * KIB <= physical_size <= 32 * MIB or physical_size & (physical_size - 1) or
            not MIB <= nor_size <= 16 * MIB or nor_size & (nor_size - 1) or
            xip_limit < 512 * KIB or xip_limit % (4 * KIB)):
        raise ValueError("unsupported QSPI/NOR capacity (bytes)")
    flash = min(physical_size, MAX_XIP_SIZE, xip_limit)
    firmware = FX3_FIRMWARE_SIZE if flash >= 2 * MIB else 128 * KIB
    system_minimum = MIB if flash >= 2 * MIB else firmware + 2 * SAVE_SLOT_SIZE
    if flash <= system_minimum:
        raise ValueError("not enough QSPI space for firmware, saves, and ROM")
    rom_size = min(nor_size, flash - system_minimum)
    return firmware, flash - rom_size, flash


# Default geometry retained for diagnostic ROM tooling.
FX3_SAVE_OFFSET, FX3_CODE_OFFSET, _DEFAULT_FLASH = layout(QSPI_FLASH_SIZE, 8 * MIB)
FX3_SAVE_SIZE = FX3_CODE_OFFSET - FX3_SAVE_OFFSET
FX3_CODE_SIZE = _DEFAULT_FLASH - FX3_CODE_OFFSET


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack firmware, save space, and a ROM prefix.")
    parser.add_argument("firmware", type=Path, help="RP2350 firmware .bin")
    parser.add_argument("fx_code", type=Path, help="linear ROM image")
    parser.add_argument("output", type=Path, help="combined raw flash image")
    parser.add_argument("--fx3-rom", action="store_true",
                        help="derive the GSU-visible mirror from a canonical or production FX3 ROM")
    parser.add_argument("--flash-size", type=parse_size, default=QSPI_FLASH_SIZE,
                        help="fitted QSPI capacity in bytes (K/M suffix means KiB/MiB)")
    parser.add_argument("--nor-size", type=parse_size, default=8 * MIB,
                        help="fitted NOR capacity in bytes (default 8 MiB)")
    parser.add_argument("--xip-limit", type=parse_size, default=MAX_XIP_SIZE,
                        help="firmware SDK XIP limit in bytes (default 16 MiB)")
    parser.add_argument("--rom-offset", type=parse_size,
                        help="check the calculated ROM start byte address")
    args = parser.parse_args()

    firmware = args.firmware.read_bytes()
    fx_code = args.fx_code.read_bytes()
    try:
        firmware_size, code_offset, flash = layout(args.flash_size, args.nor_size, args.xip_limit)
        if args.fx3_rom:
            from make_snes_rom_image import fx3_payload, normalize_fx3_rom
            canonical = normalize_fx3_rom(fx_code)
            fx_code = fx3_payload(canonical) + canonical[3 * MIB:]
    except ValueError as exc:
        parser.error(str(exc))

    if args.rom_offset is not None and args.rom_offset != code_offset:
        parser.error(f"calculated ROM offset is 0x{code_offset:X} (byte address)")
    if len(firmware) > firmware_size:
        parser.error(f"firmware is {len(firmware)} bytes; reservation is {firmware_size} bytes")

    rom_size = flash - code_offset
    prefix = fx_code[:rom_size]
    image = bytearray(b"\xFF" * args.flash_size)
    image[:len(firmware)] = firmware
    image[code_offset:code_offset + len(prefix)] = prefix
    args.output.write_bytes(image)

    print(f"Firmware : {len(firmware)} / {firmware_size} bytes")
    print(f"Saves    : {code_offset - firmware_size} bytes, "
          f"{(code_offset - firmware_size) // SAVE_SLOT_SIZE} journal slots")
    print(f"ROM      : {len(prefix)} / {rom_size} bytes at 0x{code_offset:X} (byte address)")
    if len(prefix) < len(fx_code):
        print(f"ROM tail : {len(fx_code) - len(prefix)} bytes not mirrored")
    print(f"QSPI     : {flash} / {args.flash_size} bytes XIP-accessible")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
