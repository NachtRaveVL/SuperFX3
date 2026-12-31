#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parent
TOOLS = ROOT / "tools"
_QSPI_PACKER = runpy.run_path(str(REPO / "src/tools/make_fx3_qspi_image.py"))
_SNES_PACKER = runpy.run_path(str(REPO / "src/tools/make_snes_rom_image.py"))
FX3_KERNEL_BANK = int(runpy.run_path(str(TOOLS / "gen_entries.py"))["FX_BANK"])
FX3_KERNEL_OFFSET = FX3_KERNEL_BANK * 0x8000
KIB = 1024
MIB = 1024 * KIB
MAX_GSU_ROM = 3 * MIB
DEFAULT_QSPI_MBIT = 32
DEFAULT_NOR_MBIT = 128
SYMBOL_RE = re.compile(r"\b([0-9A-Fa-f]{6,8})\s+\.?([A-Za-z_][A-Za-z0-9_]*)\s*$")


def diagnostic_layout(qspi_mbit: int, nor_mbit: int) -> dict:
    physical = qspi_mbit * MIB // 8
    nor = _SNES_PACKER["chip_size_bytes"](nor_mbit)
    firmware, offset, accessible = _QSPI_PACKER["layout"](physical, nor)
    capacity = accessible - offset
    # Choose the largest complete diagnostic ROM supported by both devices.
    for size in (MAX_GSU_ROM, 2*MIB, MIB, 512*KIB, 256*KIB, 128*KIB, 64*KIB):
        if size > capacity:
            continue
        minimum = _SNES_PACKER["minimum_mapping_size_mbit"](size, _SNES_PACKER["RomMap"].FX3)
        if minimum is not None and minimum <= nor_mbit:
            break
    else:
        raise ValueError("no diagnostic ROM fits the selected NOR mapping and QSPI capacity")
    if size == MAX_GSU_ROM:
        probes = {0x1FFFFF: 0x5F, 0x200000: 0x60, 0x2FFFFF: 0x6F}
    elif size == 64*KIB:
        probes = {0xFFFD: 0x5F, 0xFFFE: 0x60, 0xFFFF: 0x6F}
    else:
        probes = {0xFFFD: 0x5F, max(0x10000, size // 2): 0x60, size-1: 0x6F}
    return dict(qspi_mbit=qspi_mbit, nor_mbit=nor_mbit, physical=physical,
                accessible=accessible, firmware=firmware, offset=offset,
                capacity=capacity, canonical=size, probes=probes)


def write_geometry_include(geometry: dict) -> None:
    (ROOT / "generated").mkdir(parents=True, exist_ok=True)
    lines = ["; Generated from the target flash geometry.",
             f"DIAG_ROM_HEADER_SIZE = ${(geometry['canonical']-1).bit_length()-10:02X}"]
    for i, (offset, value) in enumerate(geometry["probes"].items()):
        lines += [f"DIAG_PROBE_{i}_BANK = ${0x40 + (offset >> 16):02X}",
                  f"DIAG_PROBE_{i}_ADDR = ${offset & 0xFFFF:04X}",
                  f"DIAG_PROBE_{i}_VALUE = ${value:02X}"]
    (ROOT / "generated/geometry.inc").write_text("\n".join(lines) + "\n")


def run(command: list[str], cwd: Path = ROOT) -> None:
    print("+", " ".join(command))
    subprocess.run(command, cwd=cwd, check=True)


def color_status(result: str, stream) -> str:
    if stream.isatty() and not os.environ.get("NO_COLOR") and \
            os.environ.get("TERM", "dumb") != "dumb":
        color = "\033[32m" if result == "PASS" else "\033[31m"
        return f"\033[1m{color}{result}\033[0m"
    return result


def find_cc65_tool(name: str) -> str:
    candidates: list[Path] = []
    for env_name in ("CC65_HOME", "CC65_PATH"):
        base = os.environ.get(env_name)
        if base:
            candidates += [Path(base) / "bin" / name, Path(base) / name]
            if os.name == "nt":
                candidates += [Path(base) / "bin" / f"{name}.exe", Path(base) / f"{name}.exe"]
    found = shutil.which(name)
    if found:
        return found
    for candidate in candidates:
        if candidate.is_file():
            return str(candidate)
    raise SystemExit(
        f"{name} was not found. Install cc65 and put its bin directory on PATH, "
        "or set CC65_HOME. No DOS or DOSBox toolchain is required."
    )


def patch_snes_checksum(path: Path) -> None:
    data = bytearray(path.read_bytes())
    complement_offset = 0x7FDC
    checksum_offset = 0x7FDE
    data[complement_offset:checksum_offset + 2] = b"\x00\x00\x00\x00"
    checksum = (sum(data) + (sum(data[2*MIB:]) if len(data) == MAX_GSU_ROM else 0) + 0x1FE) & 0xFFFF
    complement = checksum ^ 0xFFFF
    data[complement_offset:complement_offset + 2] = complement.to_bytes(2, "little")
    data[checksum_offset:checksum_offset + 2] = checksum.to_bytes(2, "little")
    path.write_bytes(data)


def validate_snes_rom(path: Path, geometry: dict) -> None:
    data = path.read_bytes()
    _SNES_PACKER["normalize_fx3_rom"](data)
    if len(data) != geometry["canonical"] or data[0x7FBD] != 0x07 or \
            data[0x7FD5:0x7FD8] != bytes((0x20, 0x18, (len(data)-1).bit_length()-10)):
        raise SystemExit("diagnostic ROM header does not match target FX3 geometry")
    reset = int.from_bytes(data[0x7FFC:0x7FFE], "little")
    if not 0x8000 <= reset <= 0xFFBF:
        raise SystemExit(f"reset vector points outside linked code: 0x{reset:04X}")
    checksum = int.from_bytes(data[0x7FDE:0x7FE0], "little")
    complement = int.from_bytes(data[0x7FDC:0x7FDE], "little")
    if (checksum ^ complement) != 0xFFFF:
        raise SystemExit("SNES checksum/complement pair is invalid")
    if checksum != (sum(data) + (sum(data[2*MIB:]) if len(data) == MAX_GSU_ROM else 0)) & 0xFFFF:
        raise SystemExit("SNES mirrored checksum is invalid")


def generate_sources(build_dir: Path, geometry: dict) -> None:
    write_geometry_include(geometry)
    run([sys.executable, str(TOOLS / "gsu_vectors.py"), "--host-header", str(build_dir / "gsu_vectors.h")])
    run([sys.executable, str(TOOLS / "verify.py"), "--root", str(REPO)])
    run([sys.executable, str(TOOLS / "gen_font.py"), str(ROOT / "generated/font4bpp.bin")])
    run([sys.executable, str(TOOLS / "gen_palette.py"), str(ROOT / "generated/palette.bin")])
    run([sys.executable, str(TOOLS / "gen_background.py"), str(ROOT / "generated/background.inc")])
    run([sys.executable, str(TOOLS / "gen_plot_pattern.py"), str(ROOT / "generated/plot_pattern8bpp.bin")])
    run([sys.executable, str(TOOLS / "gen_registry.py"), str(ROOT / "tests.json"), str(ROOT / "generated/test_registry.inc")])
    build_dir.mkdir(parents=True, exist_ok=True)
    run([sys.executable, str(TOOLS / "gen_av_fixtures.py"), str(build_dir / "sd")])


def build_fx(ca65: str, ld65: str, build_dir: Path) -> tuple[Path, Path]:
    obj = build_dir / "fx_kernels.o"
    image = build_dir / "fx3_test_fxrom.bin"
    labels = build_dir / "fx3_test_fxrom.sym"
    map_file = build_dir / "fx3_test_fxrom.map"
    run([
        ca65, "-g", "-I", "fx", "-I", "include", "-I", "generated", "-o", str(obj), "fx/main.asm"
    ])
    run([
        ld65, "-C", "linker/fxrom.cfg", "-o", str(image), "-Ln", str(labels),
        "-m", str(map_file), str(obj)
    ])
    run([
        sys.executable, str(TOOLS / "gen_entries.py"), str(labels),
        str(ROOT / "generated/fx_entries.inc"), "--source", str(ROOT / "fx/main.asm"), "--source", str(ROOT / "generated/gsu_vectors.inc")
    ])
    if image.stat().st_size != 0x8000:
        raise SystemExit(f"FX test image must be one 32 KiB GSU bank, got {image.stat().st_size} bytes")
    return image, labels


def build_cpu(ca65: str, ld65: str, build_dir: Path) -> Path:
    obj = build_dir / "supervisor.o"
    rom = build_dir / "supervisor.bin"
    labels = build_dir / "fx3_test.sym"
    map_file = build_dir / "fx3_test.map"
    run([
        ca65, "-g", "-I", "cpu", "-I", "include", "-I", "generated",
        "-o", str(obj), "cpu/main.asm"
    ])
    run([
        ld65, "-C", "linker/lorom.cfg", "-o", str(rom), "-Ln", str(labels),
        "-m", str(map_file), str(obj)
    ])
    return rom


def build_canonical_rom(supervisor: Path, fx_rom: Path, output: Path, geometry: dict) -> Path:
    cpu = supervisor.read_bytes()
    payload = fx_rom.read_bytes()
    if len(cpu) != 0x8000 or len(payload) != 0x8000:
        raise SystemExit("supervisor and compact GSU image must each link to 32 KiB")
    image = bytearray(b"\xFF" * geometry["canonical"])
    image[:len(cpu)] = cpu
    image[FX3_KERNEL_OFFSET:FX3_KERNEL_OFFSET + len(payload)] = payload
    for offset, value in geometry["probes"].items():
        if not 0 <= offset < len(image):
            raise SystemExit(f"FX3 diagnostic probe 0x{offset:X} is outside the canonical ROM")
        if offset < FX3_KERNEL_OFFSET + len(payload) and image[offset] != value:
            raise SystemExit(f"FX3 diagnostic probe 0x{offset:X} overlaps the linked payload")
        image[offset] = value
    output.write_bytes(image)
    patch_snes_checksum(output)
    validate_snes_rom(output, geometry)
    return output


def stage_fx_partition(rom: Path, output: Path, geometry: dict) -> Path:
    # Match the normal installer: architectural mirror, then erased unused space.
    output.write_bytes(_SNES_PACKER["fx3_payload"](rom.read_bytes())[:geometry["capacity"]])
    return output


def pack_parallel(rom: Path, output: Path, chip_size_mbit: int) -> Path:
    command = [
        sys.executable, str(REPO / "src/tools/make_snes_rom_image.py"), str(rom), str(output),
        "--map", "fx3", "--chip-size-mbit", str(chip_size_mbit),
    ]
    run(command, cwd=REPO)
    return output


def pack_qspi(firmware: Path, fx_rom: Path, output: Path, geometry: dict) -> None:
    run([
        sys.executable, str(REPO / "src/tools/make_fx3_qspi_image.py"),
        str(firmware), str(fx_rom), str(output),
        "--flash-size", str(geometry["physical"]), "--nor-size", str(geometry["nor_mbit"] * MIB // 8)
    ], cwd=REPO)


def parse_labels(path: Path) -> dict[str, int]:
    symbols: dict[str, int] = {}
    for raw in path.read_text().splitlines():
        line = raw.strip()
        match = SYMBOL_RE.search(line)
        if match:
            symbols[match.group(2)] = int(match.group(1), 16)
            continue
        fields = line.split()
        if len(fields) >= 3 and fields[0].lower() in {"al", "la"}:
            try:
                value = int(fields[1], 16)
            except ValueError:
                continue
            symbols[fields[2].lstrip(".")] = value
    return symbols


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def artifact_record(path: Path, role: str, *, flash_offset: int | None = None) -> dict:
    record = {
        "file": path.name,
        "role": role,
        "size": path.stat().st_size,
        "sha256": sha256_file(path),
    }
    if flash_offset is not None:
        record["flash_offset"] = flash_offset
        record["flash_offset_hex"] = f"0x{flash_offset:06X}"
    return record


def write_manifest(
    output: Path,
    snes_rom: Path,
    fx_rom: Path,
    fx_partition: Path,
    fx_labels: Path,
    extras: list[tuple[Path, str, int | None]],
    geometry: dict,
) -> None:
    tests = json.loads((ROOT / "tests.json").read_text())
    symbols = parse_labels(fx_labels)

    manifest_tests = []
    for index, test in enumerate(tests):
        entry: dict = {
            "index": index,
            "id": test["id"],
            "name": test["name"],
            "kernel": test["kernel"],
        }
        if test["kernel"]:
            address = symbols.get(test["kernel"])
            if address is None:
                raise SystemExit(f"manifest is missing linked symbol {test['kernel']}")
            if not 0 <= address < 0x8000:
                raise SystemExit(f"kernel {test['kernel']} is outside its canonical ROM bank")
            entry["fx_bank"] = FX3_KERNEL_BANK
            entry["canonical_offset"] = FX3_KERNEL_OFFSET + address
            entry["fx_address"] = address
            entry["fx_address_hex"] = f"0x{address:04X}"
        manifest_tests.append(entry)

    artifacts = {
        "canonical_rom": artifact_record(snes_rom, "authoritative canonical FX3 diagnostic ROM"),
        "fxrom_compact": artifact_record(fx_rom, "compact linked GSU kernels for development/debugging"),
        "fxrom_partition": artifact_record(
            fx_partition,
            "FX-visible ROM prefix derived from the canonical .sfc",
            flash_offset=geometry["offset"],
        ),
    }
    for path, role, flash_offset in extras:
        artifacts[path.stem] = artifact_record(path, role, flash_offset=flash_offset)

    pair_digest = hashlib.sha256()
    pair_digest.update(snes_rom.read_bytes())

    manifest = {
        "format": 1,
        "suite": "NR-RetroWorks FX3 Diagnostic ROM",
        "pair_id": pair_digest.hexdigest()[:16],
        "qspi_layout": {
            "physical_flash_size_bytes": geometry["physical"],
            "accessible_flash_size_bytes": geometry["accessible"],
            "parallel_nor_size_bytes": geometry["nor_mbit"] * MIB // 8,
            "save_offset": geometry["firmware"],
            "save_size": geometry["offset"] - geometry["firmware"],
            "fxrom_partition_size": geometry["capacity"],
            "fxrom_offset": geometry["offset"],
            "fxrom_offset_hex": f"0x{geometry['offset']:06X}",
            "canonical_rom_size_bytes": geometry["canonical"],
            "erased_fill": "0xFF",
            "diagnostic_probes": {
                f"0x{offset:06X}": f"0x{value:02X}"
                for offset, value in geometry["probes"].items()
            },
        },
        "artifacts": artifacts,
        "tests": manifest_tests,
        "sd_fixtures": {str(path.relative_to(output.parent / "sd")): artifact_record(path, "optional diagnostic fixture")
                        for path in sorted((output.parent / "sd").glob("*/*")) if path.is_file()},
    }
    output.write_text(json.dumps(manifest, indent=2) + "\n")


def self_test_build_helpers() -> None:
    tests = json.loads((ROOT / "tests.json").read_text())
    try:
        diagnostic_layout(4, 32)
    except ValueError:
        pass
    else:
        raise AssertionError("incompatible FX3 NOR mapping accepted")
    with tempfile.TemporaryDirectory(prefix="fx3-testrom-") as temp_name:
        temp = Path(temp_name)
        for qspi_mbit, nor_mbit in ((4, 64), (8, 64), (16, 64), (32, 64), (64, 128), (128, 128), (256, 128)):
            geometry = diagnostic_layout(qspi_mbit, nor_mbit)
            supervisor = temp / "supervisor.bin"
            snes_data = bytearray(b"\xFF" * 0x8000)
            snes_data[0x7FBD] = 0x07
            snes_data[0x7FD5:0x7FD8] = bytes((0x20, 0x18, (geometry["canonical"]-1).bit_length()-10))
            snes_data[0x7FFC:0x7FFE] = (0x8000).to_bytes(2, "little")
            supervisor.write_bytes(snes_data)
            fx_rom = temp / "fx3_test_fxrom.bin"
            fx_data = bytearray(b"\xFF" * 0x8000)
            fx_data[-3:] = b"\x5F\x60\x6F"
            fx_rom.write_bytes(fx_data)
            snes = build_canonical_rom(supervisor, fx_rom, temp / "fx3_test.sfc", geometry)
            partition = stage_fx_partition(snes, temp / "fx3_test_fxrom_partition.bin", geometry)
            expected = _SNES_PACKER["fx3_payload"](snes.read_bytes())[:geometry["capacity"]]
            assert partition.read_bytes() == expected
            assert partition.stat().st_size == min(MAX_GSU_ROM, geometry["capacity"])
            for offset, value in geometry["probes"].items():
                assert expected[offset] == value
            parallel = pack_parallel(snes, temp / "parallel.bin", nor_mbit)
            assert parallel.stat().st_size == nor_mbit * MIB // 8
            labels = temp / "fx3_test_fxrom.sym"
            kernels = list(dict.fromkeys(test["kernel"] for test in tests if test["kernel"]))
            labels.write_text("\n".join(f"al {0x0100+i*0x10:06X} .{kernel}" for i, kernel in enumerate(kernels)) + "\n")
            manifest_path = temp / "fx3_test_manifest.json"
            write_manifest(manifest_path, snes, fx_rom, partition, labels, [], geometry)
            manifest = json.loads(manifest_path.read_text())
            assert manifest["qspi_layout"]["fxrom_partition_size"] == geometry["capacity"]
            assert manifest["qspi_layout"]["fxrom_offset"] == geometry["offset"]
            assert len(manifest["tests"]) == len(tests)
            for test in manifest["tests"]:
                if test["kernel"]:
                    assert test["canonical_offset"] == FX3_KERNEL_OFFSET + test["fx_address"]
            firmware = temp / "superfx3.bin"
            firmware.write_bytes(b"FX3")
            combined = temp / "superfx3_test_qspi.bin"
            pack_qspi(firmware, partition, combined, geometry)
            data = combined.read_bytes()
            assert len(data) == geometry["physical"]
            assert data[geometry["offset"]:geometry["offset"]+len(expected)] == expected
            assert all(x == 0xFF for x in data[geometry["offset"]+len(expected):])


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Build the canonical SuperFX3 diagnostic ROM.")
    parser.add_argument("--build-dir", type=Path, default=REPO / "build/testrom")
    parser.add_argument("--check", action="store_true", help="validate sources and generate assets without requiring cc65")
    parser.add_argument("--pack-parallel", action="store_true", help="compatibility option; the parallel image is always generated")
    parser.add_argument("--chip-size-mbit", type=int, choices=(8,16,32,64,128), default=DEFAULT_NOR_MBIT, help="fitted parallel NOR capacity in Mbit")
    parser.add_argument("--qspi-size-mbit", type=int, choices=(4,8,16,32,64,128,256), default=DEFAULT_QSPI_MBIT, help="fitted QSPI capacity in Mbit")
    parser.add_argument("--firmware-bin", type=Path, help="also combine the FX test image with an RP2350 firmware .bin")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    build_dir = args.build_dir.resolve()

    try:
        geometry = diagnostic_layout(args.qspi_size_mbit, args.chip_size_mbit)
        generate_sources(build_dir, geometry)
        if args.check:
            self_test_build_helpers()
    except ValueError as exc:
        raise SystemExit(str(exc)) from exc
    except (subprocess.CalledProcessError, SystemExit):
        if args.check:
            print(
                f"Diagnostic ROM source/build-helper checks: {color_status('FAIL', sys.stderr)}",
                file=sys.stderr,
            )
        raise

    if args.check:
        print(f"Diagnostic ROM source/build-helper checks: {color_status('PASS', sys.stdout)}")
        return 0

    ca65 = find_cc65_tool("ca65")
    ld65 = find_cc65_tool("ld65")
    fx_rom, fx_labels = build_fx(ca65, ld65, build_dir)
    supervisor = build_cpu(ca65, ld65, build_dir)
    snes_rom = build_canonical_rom(supervisor, fx_rom, build_dir / "fx3_test.sfc", geometry)
    fx_partition = stage_fx_partition(snes_rom, build_dir / "fx3_test_fxrom_partition.bin", geometry)

    extras: list[tuple[Path, str, int | None]] = []
    parallel = pack_parallel(snes_rom, build_dir / "fx3_test_parallel_rom.bin", args.chip_size_mbit)
    extras.append((parallel, "parallel-ROM image derived from the canonical .sfc", None))

    if args.firmware_bin:
        firmware = args.firmware_bin.resolve()
        if not firmware.is_file():
            raise SystemExit(f"firmware binary does not exist: {firmware}")
        combined = build_dir / "superfx3_test_qspi.bin"
        pack_qspi(firmware, fx_partition, combined, geometry)
        extras.append((combined, "complete RP2350 QSPI image with firmware and FX3 test ROM", 0))

    manifest = build_dir / "fx3_test_manifest.json"
    write_manifest(manifest, snes_rom, fx_rom, fx_partition, fx_labels, extras, geometry)

    print(f"Canonical FX3 ROM    : {snes_rom}")
    print(f"FX3 linked payload   : {fx_rom}")
    print(f"FX3 QSPI partition   : {fx_partition}")
    print(f"Matched-set manifest : {manifest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
