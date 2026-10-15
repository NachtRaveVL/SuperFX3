#!/usr/bin/env python3
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_firmware_size import ram_sections


class FirmwareSizeTests(unittest.TestCase):
    def test_ram_code_and_reserved_stacks(self):
        sections = ram_sections("""section size addr
.text 58236 268435456
.ram_vector_table 272 536870912
.data 16160 536871184
.bss 502652 536887344
.heap 2048 537389996
.stack1_dummy 2048 537395200
.stack_dummy 2048 537399296
.debug_info 1234 0
""")
        self.assertEqual(sum(size for size, _ in sections.values()), 525228)
        self.assertEqual(sections[".data"][0], 16160)
        self.assertNotIn(".text", sections)

    def test_main_ram_overflow_fails_even_below_total_sram_capacity(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "firmware.bin").write_bytes(bytes(16))
            (root / "firmware.elf").write_bytes(bytes(16))
            size = root / "fake_size"
            size.write_text(f"#!{sys.executable}\nimport sys\n"
                            "print('.bss 64 537395184' if '-A' in sys.argv else 'text data bss dec hex filename')\n")
            size.chmod(0o755)
            result = subprocess.run([sys.executable, str(Path(__file__).resolve().parents[1] /
                                     "tools/check_firmware_size.py"), str(root / "firmware.bin"),
                                     str(root / "firmware.elf"), "--size-tool", str(size)],
                                    capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("SRAM reservation: FAIL", result.stdout)


if __name__ == "__main__":
    unittest.main()
