# FX3 Diagnostic ROM

GSU/FX3a hardware qualification. The SNES supervisor checks results independently of the GSU; visual output is not the pass/fail oracle.

## Build

Requires cc65 (`ca65`, `ld65`) on PATH or via `CC65_HOME`. Specify fitted capacities in Mbit:

```sh
python3 testrom/build.py --chip-size-mbit 64 --qspi-size-mbit 32
```

The production geometry calculation selects a compatible canonical ROM (64 KiB–3 MiB), QSPI offset and ROM probes. FX3 mapping requires at least 64 Mbit NOR. QSPI devices from 4–256 Mbit are supported, subject to the 16 MiB XIP limit and firmware reservation. Defaults are 128 Mbit NOR and 32 Mbit QSPI.

CMake: set `SUPERFX3_DIAG_NOR_MBIT` and `SUPERFX3_DIAG_QSPI_MBIT`, then build `fx3_testrom`.

Outputs in `build/testrom/`:

- `fx3_test.sfc`: canonical ROM for USB installation.
- `fx3_test_fxrom.bin`: linked GSU kernel bank.
- `fx3_test_fxrom_partition.bin`: fitted QSPI ROM prefix, with unused tail left erased when packing.
- `fx3_test_parallel_rom.bin`: fitted NOR bus image.
- `fx3_test_manifest.json`: geometry, hashes and entry points.
- `sd/audio/FFFE.brr`, `sd/video/FFFE.fmv`: optional diagnostic fixtures.

Add `--firmware-bin build/superfx3.bin` to produce a combined QSPI image at the selected geometry. Use only matching images.

## Manufacturing test

1. Load the canonical ROM on a dedicated test cartridge. This test writes the save journal.
2. Optional: copy the generated `sd/` contents onto a supported FAT16/FAT32 volume. A mounted volume must contain both fixtures.
3. Press START. Record the stage 1 result and hexadecimal save token; any required failure or timeout rejects the board. Unmountable SD media is reported as skipped.
4. Disconnect USB and console power completely. Cold boot the cartridge and press Y. Require PASS and the matching save token. A console reset alone is not a cold boot.
5. A selects individual tests; B returns to the menu.

The suite covers GSU opcode families and representative ALT variants, branch conditions, operands, registers, ROM buffering, RAM, cache/control flow, PLOT/RPIX, FX3 commands including exact ALT1+MERGE, and ALT3+STOP durable save. A/V checks validate the SD-to-HDMA and decoded-video page interfaces; they do not test SPC or PPU output.

## Validation

```sh
python3 testrom/build.py --check
bash src/tests/run_tests.sh
```

The source checks verify geometry and test ABI. Host tests execute the exact generated GSU vectors and A/V fixtures. Native ROM assembly and physical cartridge execution must also be validated before factory use.
