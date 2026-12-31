#!/usr/bin/env python3
"""Prove the variable-capacity in-place installer preserves mapped source pages."""

import importlib.util
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MIB = 1024 * 1024
PAGE = 4096
SECTOR = 128 * 1024
BUS_SIZE = 16 * MIB

spec = importlib.util.spec_from_file_location(
    "make_snes_rom_image", ROOT / "tools" / "make_snes_rom_image.py"
)
image_tool = importlib.util.module_from_spec(spec)
assert spec.loader
spec.loader.exec_module(image_tool)


def geometry(capacity: int, region_sizes: tuple[tuple[int, int], ...]) -> list[tuple[int, int]]:
    sectors = []
    address = 0
    for size, count in region_sizes:
        for _ in range(count):
            sectors.append((address, size))
            address += size
    assert address == capacity
    return sectors


def sector_range(sectors: list[tuple[int, int]], begin: int, end: int,
                 descending: bool = False) -> list[tuple[int, int]]:
    selected = [(base, size) for base, size in sectors if begin <= base < end]
    assert sum(size for _, size in selected) == end - begin, "phase splits a physical sector"
    return list(reversed(selected)) if descending else selected


def program_order(mode: image_tool.RomMap, capacity: int, data_offset: int,
                  sectors: list[tuple[int, int]]) -> list[tuple[int, int]]:
    half = capacity // 2

    def span(begin: int, end: int, descending: bool = False) -> list[tuple[int, int]]:
        return sector_range(sectors, begin, end, descending)

    if mode == image_tool.RomMap.LOROM:
        return span(0, capacity, True)
    if mode == image_tool.RomMap.HIROM and capacity > 4 * MIB:
        order = span(4 * MIB, 8 * MIB)
        if capacity > 8 * MIB:
            order += span(12 * MIB, capacity)
        order += span(0, 4 * MIB)
        if capacity > 8 * MIB:
            order += span(8 * MIB, 12 * MIB)
        return order
    if mode in (image_tool.RomMap.EXLOROM, image_tool.RomMap.EXHIROM):
        return span(half, capacity) + span(0, half)
    if mode == image_tool.RomMap.FX3:
        return span(0, half) + span(half, capacity) if data_offset >= half else \
            span(half, capacity) + span(0, half)
    return span(0, capacity)


def simulate_install(mapping: str, size: int, capacity: int, data_offset: int = 0,
                     regions: tuple[tuple[int, int], ...] = ()) -> None:
    mode = image_tool.RomMap(mapping)
    sectors = geometry(capacity, regions or ((SECTOR, capacity // SECTOR),))
    representatives: dict[int, int] = {}
    mapped_pages: set[int] = set()
    final_pages: set[int] = set()

    for destination_sector, sector_size in program_order(mode, capacity, data_offset, sectors):
        sector_pages: list[tuple[int, int]] = []
        for destination in range(destination_sector, destination_sector + sector_size, PAGE):
            for alias in range(destination, BUS_SIZE, capacity):
                source = image_tool.rom_offset(mode, alias, size)
                if source is None:
                    continue
                source_page = source // PAGE * PAGE
                mapped_pages.add(source_page)
                staged_page = (data_offset + source_page) // PAGE
                if staged_page in final_pages:
                    assert source_page in representatives, (
                        f"{mapping} {size:#x}/{capacity:#x}: source {source_page:#x} "
                        f"lost before sector {destination_sector:#x}"
                    )
                sector_pages.append((source_page, destination))

        for source_page, destination in sector_pages:
            representatives[source_page] = destination
        final_pages.update(range(destination_sector // PAGE,
                                 (destination_sector + sector_size) // PAGE))

    assert mapped_pages and mapped_pages <= representatives.keys()


def patterned_rom(size: int, fx3: bool = False) -> bytes:
    rom = bytearray()
    for page in range(size // PAGE):
        rom.extend(bytes([page % 251]) * PAGE)
    if fx3:
        rom[0x7FC0:0x7FD5] = b" " * 21
        rom[0x7FD5] = 0x20
        rom[0x7FD6] = 0x17
        rom[0x7FD7] = (size - 1).bit_length() - 10
        rom[0x7FDC:0x7FE0] = b"\xCB\xED\x34\x12"
        rom[0x7FFC:0x7FFE] = b"\x00\x80"
    return bytes(rom)


def test_all_capacities() -> None:
    cases = {
        "lorom": (512 * 1024, 1 * MIB, 2 * MIB, 4 * MIB),
        "hirom": (1 * MIB, 2 * MIB, 3 * MIB, 4 * MIB),
        "exlorom": (5 * MIB, 6 * MIB, 8 * MIB),
        "exhirom": (5 * MIB, 6 * MIB, 8 * MIB),
        "fx3": (1 * MIB, 2 * MIB, 3 * MIB, 4 * MIB),
    }
    for capacity in (1 * MIB, 2 * MIB, 4 * MIB, 8 * MIB, 16 * MIB):
        for mapping, sizes in cases.items():
            mode = image_tool.RomMap(mapping)
            for size in sizes:
                rom = patterned_rom(size, mapping == "fx3")
                try:
                    image_tool.build_chip_image(rom, mode, capacity)
                except image_tool.ImageCapacityError:
                    continue
                simulate_install(mapping, size, capacity)
                # Uniform 64 KiB sectors and 8/64 KiB bottom/top boot geometry.
                main = capacity // (64 * 1024)
                for regions in (
                    ((64 * 1024, main),),
                    ((8 * 1024, 8), (64 * 1024, main - 1)),
                    ((64 * 1024, main - 1), (8 * 1024, 8)),
                ):
                    simulate_install(mapping, size, capacity, regions=regions)

    for regions in (
        ((SECTOR, 8 * MIB // SECTOR),),
        ((8 * 1024, 8), (64 * 1024, 127)),
        ((64 * 1024, 127), (8 * 1024, 8)),
    ):
        simulate_install("fx3", 4 * MIB, 8 * MIB, 4 * MIB, regions)


def test_source_contract() -> None:
    source = (ROOT / "storage" / "snes_rom_installer.cpp").read_text()
    for contract in (
        "program_range(0, capacity_, true",
        "alias < ParallelRomProgrammer::MAX_CAPACITY",
        "source_info.map == SnesRomMap::HiRom",
        "source_info.data_offset >= half",
        "capacity_ == ParallelRomProgrammer::MAX_CAPACITY",
    ):
        assert contract in source, f"missing installer contract: {contract}"


def main() -> None:
    test_all_capacities()
    test_source_contract()
    print("usb_installer_plan_tests: PASS")


if __name__ == "__main__":
    main()
