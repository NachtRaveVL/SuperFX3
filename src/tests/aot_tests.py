#!/usr/bin/env python3
from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

BENCHMARK = "--benchmark" in sys.argv
if BENCHMARK:
    sys.argv.remove("--benchmark")

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import gsu_aot as aot
import make_snes_rom_image as mapper


def canonical_rom(code: bytes) -> bytes:
    rom = bytearray(1024 * 1024)
    rom[0x8100:0x8100 + len(code)] = code
    rom[0x7FC0:0x7FD5] = b"AOT TEST             "
    rom[0x7FD5:0x7FDE] = bytes((0x20, 0x17, 10, 0, 1, 0x33, 0, 0xFF, 0xFF))
    rom[0x7FFC:0x7FFE] = bytes((0, 0x80))
    return bytes(rom)


class AotTests(unittest.TestCase):
    def test_generated_c_against_core(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            program = aot.Program(bytes(65536), (1, 0))
            nodes = [aot.Instruction(1, 0x9000, opcode) for opcode in range(256)]
            single = build / "single.c"
            single.write_text(aot.emit(program, nodes, "single"))
            code = bytes.fromhex(
                "F1 34 12 F2 11 00 B1 13 52 3E F3 20 00 "
                "A0 03 E0 08 FD 01 A0 7F 05 02 D0 00 00 F0 5A A5 00 01 01")
            binary = build / "kernel.bin"
            image = bytearray(0x100)
            image[:len(code)] = code
            image[0x40:0x40 + 22] = bytes.fromhex("F1 00 00 F2 00 00 F0 5A 00 4E 4C F1 00 00 23 3D 4C 00 01 01 01 01")
            image[0x80:0x86] = bytes.fromhex("3F 00 01 00 01 01")
            image[0xA0:0xAA] = bytes.fromhex("AC 03 FD A5 01 D0 3C 01 00 01")
            image[0xC0:0xCA] = bytes.fromhex("F8 C8 01 98 01 00 00 00 00 01")
            binary.write_bytes(image)
            labels = build / "kernel.lbl"
            labels.write_text("al 000100 .FxKernel_AluAdd\n")
            kernel = build / "kernel.c"
            self.tool("binary", binary, kernel, "--base", "01:0100", "--symbols", labels,
                      "--entry", "FxKernel_AluAdd", "--entry", "01:0140",
                      "--entry", "01:0180", "--entry", "01:01A0", "--entry", "01:01C0",
                      "--entry", "01:01C8", "--name", "kernel")
            manifest = json.loads(kernel.with_suffix(".json").read_text())
            self.assertGreater(manifest["instruction_count"], 15)
            self.assertFalse(manifest["identity_enforced_at_runtime"])
            wrap = build / "wrap.c"
            data = bytearray(65536)
            data[0xFFFF] = 0xA0
            data[0:2] = bytes((0x81, 0))
            wrapped = aot.Program(bytes(data), (0x40, 0))
            nodes, _ = aot.discover(wrapped, [wrapped.entry(0x40, 0xFFFF)], 16)
            wrap.write_text(aot.emit(wrapped, nodes, "wrap"))
            objects = []
            for source in (single, kernel, wrap):
                obj = source.with_suffix(".o")
                subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-O2", "-Wall", "-Wextra",
                                "-Wpedantic", "-Werror", "-Wconversion", "-Wsign-conversion",
                                "-I", str(ROOT), "-c", str(source), "-o", str(obj)], check=True)
                objects.append(str(obj))
            sources = ["fx_core", "fx_decode", "fx_ops_control", "fx_ops_alu", "fx_ops_data",
                       "fx_memory", "fx_registers", "fx_graphics", "fx3_graphics", "fx3_commands", "fx_aot"]
            exe = build / "aot_tests"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
                            "-Wpedantic", "-Werror", "-Wconversion", "-Wsign-conversion", "-DSUPERFX3_TEST",
                            "-I", str(ROOT / "tests/sdk_stubs"), "-I", str(ROOT / "tests/stubs"),
                            "-I", str(ROOT), str(ROOT / "tests/aot_tests.cpp"),
                            *(str(ROOT / "fx" / (name + ".cpp")) for name in sources),
                            *objects, "-o", str(exe)], check=True)
            subprocess.run([str(exe), str(binary)], check=True)

    def tool(self, *args, success=True):
        result = subprocess.run([sys.executable, str(ROOT / "tools/gsu_aot.py"), *map(str, args)],
                                text=True, capture_output=True)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result

    def test_rom_frontend_and_determinism(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            rom = canonical_rom(bytes.fromhex("A0 7F D0 00 01"))
            source = build / "test.sfc"
            source.write_bytes(rom)
            first, second = build / "one.c", build / "two.c"
            for output in (first, second):
                self.tool("rom", source, output, "--entry", "01:0100")
            self.assertEqual(first.read_bytes(), second.read_bytes())
            self.assertEqual(first.with_suffix(".json").read_bytes(), second.with_suffix(".json").read_bytes())
            raw = build / "test.bin"
            raw.write_bytes(rom[0x8100:0x8105])
            binary = build / "binary.c"
            self.tool("binary", raw, binary, "--base", "01:0100", "--entry", "01:0100")
            self.assertEqual(first.read_text().split("const FxAotModule")[0],
                             binary.read_text().split("const FxAotModule")[0])
            manifest = json.loads(first.with_suffix(".json").read_text())
            self.assertEqual(manifest["gsu_visible_sha256"], aot.hashlib.sha256(mapper.fx3_payload(bytes(rom))).hexdigest())

    def test_runtime_identity_and_core1_dispatch(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            code = bytes.fromhex("F1 34 12 F2 11 00 B1 13 52 3E F3 20 00 A0 03 E0 08 FD 01 A0 7F 05 02 D0 00 00")
            image = bytearray(0x84)
            image[:len(code)] = code
            image[0x80:0x84] = bytes.fromhex("3F 00 01 01")
            code = bytes(image)
            rom = build / "runtime.sfc"
            rom.write_bytes(canonical_rom(code))
            payload = build / "payload.bin"
            payload.write_bytes(mapper.fx3_payload(rom.read_bytes()))
            source = build / "runtime.c"
            self.tool("rom", rom, source, "--entry", "01:0100", "--entry", "01:0180", "--name", "runtime")
            binary = build / "runtime.bin"
            binary.write_bytes(code)
            bound = build / "bound.c"
            self.tool("binary", binary, bound, "--base", "01:0100", "--entry", "01:0100",
                      "--identity-rom", rom, "--entry", "01:0180", "--name", "runtime")
            self.assertEqual(source.read_bytes(), bound.read_bytes())
            binary.write_bytes(b"\x01" + code[1:])
            self.tool("binary", binary, bound, "--base", "01:0100", "--entry", "01:0100",
                      "--identity-rom", rom, success=False)
            obj = build / "runtime.o"
            subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT), "-c", str(source), "-o", str(obj)], check=True)
            sources = ["fx_core", "fx_decode", "fx_ops_control", "fx_ops_alu", "fx_ops_data", "fx_memory",
                       "fx_registers", "fx_graphics", "fx3_graphics", "fx3_commands", "fx_aot"]
            exe = build / "runtime_tests"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O2", "-Wall", "-Wextra", "-Wpedantic",
                            "-Werror", "-Wconversion", "-Wsign-conversion", "-DSUPERFX3_TEST", "-DSUPERFX3_AOT=1",
                            "-I", str(ROOT / "tests/sdk_stubs"), "-I", str(ROOT / "tests/stubs"), "-I", str(ROOT),
                            str(ROOT / "tests/aot_runtime_tests.cpp"), str(ROOT / "platform/rp2350/fx_sync.cpp"),
                            *(str(ROOT / "fx" / (name + ".cpp")) for name in sources), str(obj), "-o", str(exe)], check=True)
            subprocess.run([str(exe), str(payload)], check=True)
            if BENCHMARK:
                benchmark = build / "aot_benchmark"
                subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O2", "-DSUPERFX3_TEST",
                                "-DSUPERFX3_AOT=1", "-I", str(ROOT / "tests/sdk_stubs"),
                                "-I", str(ROOT / "tests/stubs"), "-I", str(ROOT),
                                str(ROOT / "tests/aot_benchmark.cpp"),
                                *(str(ROOT / "fx" / (name + ".cpp")) for name in sources),
                                str(obj), "-o", str(benchmark)], check=True)
                subprocess.run([str(benchmark), str(payload)], check=True)

    def test_malformed_inputs_limits_and_trace(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            binary, output = build / "test.bin", build / "test.c"
            binary.write_bytes(bytes.fromhex("05 FE 01 00"))
            self.tool("binary", binary, output, "--entry", "01:0000", success=False)
            self.tool("binary", binary, output, "--base", "70:0000", "--entry", "70:0000", success=False)
            self.tool("binary", binary, output, "--base", "01:0000", success=False)
            self.tool("binary", binary, output, "--base", "01:0000", "--entry", "01:0000", "--name", "x;bad", success=False)
            self.tool("binary", binary, output, "--base", "01:0000", "--entry", "01:0000", "--max-instructions", "1")
            manifest = json.loads(output.with_suffix(".json").read_text())
            self.assertEqual(manifest["instruction_count"], 1)
            self.assertTrue(manifest["fallback_boundaries"])
            trace = build / "trace.json"
            trace.write_text(json.dumps({"format": "superfx3-aot-trace-1", "records": [{"pbr": 1, "r15": 1, "opcode": 5}]}))
            self.tool("binary", binary, output, "--base", "01:0000", "--trace", trace)
            self.tool("rom", binary, output, "--entry", "01:0000", success=False)


if __name__ == "__main__":
    unittest.main()
