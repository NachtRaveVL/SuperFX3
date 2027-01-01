#!/usr/bin/env python3
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
PIO = ROOT / "platform/rp2350/snes_bus.pio"
PIO_CPP = ROOT / "platform/rp2350/snes_pio.cpp"
BUS_CPP = ROOT / "platform/rp2350/snes_bus.cpp"
LAYOUT_H = ROOT / "platform/rp2350/snes_bus_layout.h"
BOARD_H = ROOT.parent / "boards/snes_fx3.h"
CMAKE = ROOT.parent / "CMakeLists.txt"


def fail(message: str) -> None:
    print(f"FAIL: {message}", file=sys.stderr)
    raise SystemExit(1)


def define(name: str) -> int:
    match = re.search(
        rf"^#define\s+{re.escape(name)}\s+(0x[0-9A-Fa-f]+|\d+)\s*$",
        BOARD_H.read_text(), re.MULTILINE,
    )
    if not match:
        fail(f"board definition is missing numeric {name}")
    return int(match.group(1), 0)


def parse_programs(text: str) -> dict[str, list[str]]:
    programs: dict[str, list[str]] = {}
    current: list[str] | None = None
    for raw in text.splitlines():
        line = raw.split(";", 1)[0].strip()
        if not line:
            continue
        if line.startswith(".program "):
            name = line.split()[1]
            current = programs.setdefault(name, [])
        elif current is not None and not line.startswith(".") and not line.endswith(":"):
            current.append(re.sub(r"\s+\[\d+\]\s*$", "", line))
    return programs


def test_pin_map() -> None:
    expected = {
        "SNES_SD_CS_N_PIN": 0,
        "SNES_ROM_RD_N_PIN": 1, "SNES_ROM_WR_N_PIN": 2, "SNES_ROM_CE_N_PIN": 3,
        "SNES_ADDR_OE_N_PIN": 4, "SNES_CONTROL_OE_N_PIN": 5,
        "SNES_DATA_DIR_PIN": 6, "SNES_DATA_OE_N_PIN": 7,
        "SNES_A12_PIN": 8, "SNES_A11_PIN": 9, "SNES_A13_PIN": 10,
        "SNES_A10_PIN": 11, "SNES_A14_PIN": 12, "SNES_A9_PIN": 13,
        "SNES_A15_PIN": 14, "SNES_A8_PIN": 15, "SNES_A16_PIN": 16,
        "SNES_A7_PIN": 17, "SNES_A17_PIN": 18, "SNES_A6_PIN": 19,
        "SNES_A18_PIN": 20, "SNES_A5_PIN": 21, "SNES_A19_PIN": 22,
        "SNES_A4_PIN": 23, "SNES_A20_PIN": 24, "SNES_A3_PIN": 25,
        "SNES_A21_PIN": 26, "SNES_A2_PIN": 27, "SNES_A22_PIN": 28,
        "SNES_A1_PIN": 29, "SNES_A23_PIN": 30, "SNES_A0_PIN": 31,
        "SNES_PRES_PIN": 32, "SNES_I_CART_N_PIN": 33,
        "SNES_I_RD_N_PIN": 34, "SNES_I_WR_N_PIN": 35,
        "SNES_I_RESET_N_PIN": 36, "SNES_I_SRAM_SEL_N_PIN": 37,
        "SNES_O_IRQ_N_PIN": 38, "SNES_O_RESET_N_PIN": 39,
        "SNES_D4_PIN": 40, "SNES_D0_PIN": 41, "SNES_D5_PIN": 42,
        "SNES_D1_PIN": 43, "SNES_D6_PIN": 44, "SNES_D2_PIN": 45,
        "SNES_D7_PIN": 46, "SNES_D3_PIN": 47,
    }
    actual = {name: define(name) for name in expected}
    if actual != expected:
        fail("production GPIO map does not match the routed production board")
    if len(set(actual.values())) != 48:
        fail("production GPIO map contains a duplicate pin")

    if define("SNES_PRES_ACTIVE_LEVEL") != 1 or define("SNES_I_CONTROL_BASE") != 33 or define("SNES_I_CONTROL_COUNT") != 5:
        fail("presence polarity or translated control pin group changed")

    controls = {
        "SNES_CONTROL_CONSOLE_IDLE": 0x07,
        "SNES_CONTROL_DIRECT_READ": 0x22,
        "SNES_CONTROL_NOR_IDLE": 0x67,
        "SNES_CONTROL_SERVICE_READ": 0x27,
        "SNES_CONTROL_BUS_ISOLATED": 0x4F,
        "SNES_CONTROL_ROM_READ": 0x4A,
        "SNES_CONTROL_ROM_VERIFY": 0x5A,
        "SNES_CONTROL_ROM_WRITE": 0x59,
        "SNES_CONTROL_ROM_WRITE_SETUP": 0x5B,
        "SNES_CONTROL_STANDALONE": 0x5F,
    }
    if any(define(name) != value for name, value in controls.items()):
        fail("local GPIO1-GPIO7 control words no longer match the hardware truth table")


def test_instruction_ram(programs: dict[str, list[str]]) -> None:
    read = programs["snes_read"]
    release = read.index("wait 1 gpio 34")
    if read[release + 1:release + 3] != ["mov osr, null", "out pindirs, 8"]:
        fail("read release must clear all eight OUT pin directions, not a five-pin SET group")
    expected = {
        "snes_control_output", "snes_write_address", "snes_write_trigger",
        "snes_write_capture", "snes_reset", "snes_read", "snes_nor_read",
        "snes_nor_select", "snes_nor_ce", "snes_nor_output",
        "snes_priority_select", "snes_priority_ce", "snes_priority_data", "snes_priority_route", "snes_priority_read",
    }
    if any(ins.startswith(("pull", "push", "irq wait")) for ins in programs["snes_priority_route"]):
        fail("autonomous ROM route can stall on a CPU transaction")
    write_capture = programs["snes_write_capture"]
    if write_capture.index("mov y, pins") > write_capture.index("pull block"):
        fail("write data sampling waits for the DMA address")
    if set(programs) != expected:
        fail(f"unexpected PIO program set: {sorted(programs)}")

    loads = {
        "PIO0": ("snes_control_output", "snes_write_address"),
        "PIO1": ("snes_write_trigger", "snes_write_capture", "snes_reset"),
        "PIO2 (full)": ("snes_read",),
        "PIO0 (priority)": ("snes_write_address", "snes_nor_output", "snes_priority_ce", "snes_priority_data"),
        "PIO1 (priority)": ("snes_write_trigger", "snes_write_capture", "snes_reset", "snes_priority_select"),
        "PIO2 (priority)": ("snes_priority_route", "snes_priority_read"),
        "PIO0 (NOR-only)": ("snes_nor_ce", "snes_nor_output"),
        "PIO1 (NOR-only)": ("snes_reset",),
        "PIO2 (NOR-only)": ("snes_nor_read", "snes_nor_select"),
    }
    for pio, names in loads.items():
        count = sum(len(programs[name]) for name in names)
        if count > 32:
            fail(f"{pio} needs {count} PIO instructions")
        print(f"{pio}: {count}/32 instructions")

    for name, instructions in programs.items():
        for instruction in instructions:
            match = re.match(r"set\s+\w+,\s*(0x[0-9A-Fa-f]+|\d+)$", instruction)
            if match and int(match.group(1), 0) > 31:
                fail(f"{name} uses an unencodable SET immediate: {instruction}")


def test_input_strobes(programs: dict[str, list[str]]) -> None:
    expected_waits = {
        "snes_write_trigger": define("SNES_I_WR_N_PIN"),
        "snes_write_capture": define("SNES_I_WR_N_PIN"),
        "snes_reset": define("SNES_I_RESET_N_PIN"),
        "snes_read": define("SNES_I_RD_N_PIN"),
    }
    wait_re = re.compile(r"wait\s+[01]\s+gpio\s+(\d+)")
    for name, pin in expected_waits.items():
        waits = [int(match.group(1)) for insn in programs[name]
                 if (match := wait_re.match(insn))]
        if not waits or any(wait != pin for wait in waits):
            fail(f"{name} waits on {waits}, expected translated input GPIO{pin}")

    nor_waits = {int(match.group(1)) for insn in programs["snes_nor_select"]
                 if (match := wait_re.match(insn))}
    if nor_waits != {define("SNES_I_CART_N_PIN")}:
        fail("NOR-only program uses incorrect read/selection strobes")

    all_waits = [int(match.group(1)) for instructions in programs.values() for insn in instructions
                 if (match := wait_re.match(insn))]
    if define("SNES_ROM_RD_N_PIN") in all_waits or define("SNES_ROM_WR_N_PIN") in all_waits:
        fail("PIO is sampling ROM output strobes instead of /I_RD and /I_WR")

    bus = BUS_CPP.read_text()
    forbidden = [
        "gpio_set_dir(SNES_I_RD_N_PIN, GPIO_OUT)",
        "gpio_set_dir(SNES_I_WR_N_PIN, GPIO_OUT)",
        "gpio_put(SNES_I_RD_N_PIN",
        "gpio_put(SNES_I_WR_N_PIN",
    ]
    for token in forbidden:
        if token in bus:
            fail(f"translated console strobe is no longer input-only: {token}")
    required = [
        "gpio_set_dir_masked64(SNES_I_CONTROL_MASK, 0)",
        "gpio_put(SNES_I_RESET_N_PIN, 0)",
        "gpio_put(SNES_I_RESET_N_PIN, 1)",
        "gpio_set_dir(SNES_I_RESET_N_PIN, GPIO_OUT)",
        "gpio_put(SNES_O_RESET_N_PIN, 1)",
        "gpio_put(SNES_O_RESET_N_PIN, 0)",
        "gpio_disable_pulls(SNES_PRES_PIN)",
        "gpio_put(SNES_SD_CS_N_PIN, 1)",
        "gpio_set_dir(SNES_SD_CS_N_PIN, GPIO_OUT)",
        "snes_local_control(SNES_CONTROL_STANDALONE)",
        "snes_local_control(SNES_CONTROL_ROM_READ)",
    ]
    for token in required:
        if token not in bus:
            fail(f"bus ownership sequencing is missing {token}")

    programmer = (ROOT / "platform/rp2350/parallel_rom_gpio.cpp").read_text()
    if programmer.count("gpio_set_dir_masked64(SNES_ADDR_MASK, 0)") < 2:
        fail("USB ROM read/write cycles do not release every address GPIO")


def test_pio_source_contract(pio_text: str) -> None:
    required = [
        "out pins, 7", "in pins, 24", "mov y, pins", "in y, 8",
        "irq wait 1", "irq 2", "irq 0", "out pindirs, 8",
        "wait 0 gpio 34", "wait 0 gpio 35", "wait 0 gpio 36",
    ]
    for token in required:
        if token not in pio_text:
            fail(f"routed PIO source is missing {token}")
    if "dual" in pio_text.lower() or "ROM0" in pio_text or "ROM1" in pio_text:
        fail("dual-ROM terminology remains in the production PIO source")


def test_cpp_setup() -> None:
    text = PIO_CPP.read_text()
    required = [
        "pio_set_gpio_base(pio0, SNES_PIO_LOWER_BASE)",
        "pio_set_gpio_base(pio1, SNES_PIO_UPPER_BASE)",
        "pio_set_gpio_base(pio2, SNES_PIO_UPPER_BASE)",
        "sm_config_set_out_pins(&g_control_config, SNES_LOCAL_CONTROL_BASE, SNES_LOCAL_CONTROL_COUNT)",
        "sm_config_set_in_pins(&g_write_address_config, SNES_ADDR_RAW_BASE)",
        "sm_config_set_in_pins(&g_write_capture_config, SNES_DATA_RAW_BASE)",
        "sm_config_set_jmp_pin(&g_read_config, SNES_I_CART_N_PIN)",
        "sm_config_set_out_pins(&g_read_config, SNES_DATA_RAW_BASE, SNES_DATA_RAW_COUNT)",
        "&pio0->txf[g_control_sm], &pio2->rxf[g_read_sm]",
        "&pio0->txf[g_write_address_sm], &pio1->rxf[g_write_trigger_sm]",
        "&pio1->txf[g_write_capture_sm], &pio0->rxf[g_write_address_sm]",
        "static_assert(NUM_BANK0_GPIOS >= 48",
        "static_assert(NUM_PIOS >= 3",
        "static_assert(PICO_PIO_USE_GPIO_BASE == 1",
    ]
    for token in required:
        if token not in text:
            fail(f"PIO C++ setup is missing {token}")


def test_layout_and_response() -> None:
    layout = LAYOUT_H.read_text()
    for name in (
        "snes_unpack_address_raw", "snes_pack_address_raw",
        "snes_unpack_data_raw", "snes_pack_data_raw",
    ):
        if name not in layout:
            fail(f"routed bus helper is missing {name}")

    cpp = PIO_CPP.read_text()
    if "READ_RESPONSE_CONTROL_SHIFT = 9" not in cpp or \
            "READ_RESPONSE_PINDIRS_SHIFT = 16" not in cpp:
        fail("read response word fields drifted from the PIO consumer")


def test_cmake() -> None:
    text = CMAKE.read_text()
    required = [
        'list(APPEND PICO_BOARD_HEADER_DIRS "${CMAKE_CURRENT_LIST_DIR}/boards")',
        'set(PICO_BOARD snes_fx3 CACHE STRING "Pico board")',
        "pico_generate_pio_header(",
        "${CMAKE_CURRENT_LIST_DIR}/src/platform/rp2350/snes_bus.pio",
        "tinyusb_device",
        "PARAM_ASSERTIONS_ENABLED_HARDWARE_PIO=0",
        "PICO_NO_RAM_VECTOR_TABLE=0",
        "check_qspi_sd_sram.py",
        "-fno-jump-tables;-fno-tree-switch-conversion;-fno-lto",
        "src/usb/usb_rom_loader.cpp",
    ]
    for token in required:
        if token not in text:
            fail(f"CMake setup is missing {token}")
    if "SNES_PARALLEL_ROM_COUNT" in text:
        fail("CMake still exposes removed dual-ROM configuration")



def test_nor_only_sequence(pio_text: str) -> None:
    programs = parse_programs(pio_text)
    assert define("SNES_I_RD_N_PIN") == define("SNES_I_CART_N_PIN") + 1
    assert define("SNES_I_WR_N_PIN") == define("SNES_I_CART_N_PIN") + 2
    assert define("SNES_I_RESET_N_PIN") == define("SNES_I_CART_N_PIN") + 3
    assert ".program snes_nor_read\n.in 4" in pio_text
    assert ".program snes_nor_ce\n.mov_status irq prev set 4" in pio_text
    assert ".program snes_nor_output\n.mov_status irq prev set 5" in pio_text
    assert programs["snes_nor_select"] == [
        "wait 0 gpio 33", "irq 4", "wait 1 gpio 33", "irq clear 4"]
    assert programs["snes_nor_read"] == [
        "set y, 12", "mov x, pins", "jmp x!=y snes_nor_inactive",
        "irq 5", "jmp snes_nor_sample", "irq clear 5"]
    assert programs["snes_nor_ce"] == programs["snes_nor_output"] == ["mov pins, ~status"]
    cpp = PIO_CPP.read_text()
    for token in (
        "sm_config_set_in_pins(&g_read_config, SNES_I_CART_N_PIN)",
        "sm_config_set_out_pins(&g_control_config, SNES_ROM_RD_N_PIN, 1)",
        "sm_config_set_out_pins(&g_nor_ce_config, SNES_ROM_CE_N_PIN, 1)",
        "sm_config_set_out_pins(&g_nor_data_oe_config, SNES_DATA_OE_N_PIN, 1)",
    ):
        assert token in cpp, token
    # Cycle-level model: outputs sample the previous cycle's IRQ levels.
    # Exercise repeated reads, early CART release, late CART, and unselected RD.
    # Test every phase relative to the 3/4-cycle polling loop.
    for phase in range(8):
        ce_pc = rd_pc = x = 0
        flags = [False, False]
        def pins(t):
            t -= phase
            cart = not any(a <= t < b for a,b in [(20,110),(151,170),(200,240),(265,290)])
            rd = not any(a <= t < b for a,b in [(30,55),(65,85),(105,125),(130,150),
                                                  (160,180),(190,225),(270,280)])
            wr = not (37 <= t < 46)
            rst = not (207 <= t < 218)
            return cart, rd, wr, rst
        def read_selected(sample):
            c, r, w, reset = sample
            return not c and not r and w and reset
        for t in range(320):
            ce, oe = flags[:]
            cart, rd, wr, rst = pins(t)
            insn = programs["snes_nor_select"][ce_pc]
            if insn.startswith("wait"):
                if cart == bool(int(insn.split()[1])):
                    ce_pc = (ce_pc + 1) % 4
            else:
                flags[0] = insn == "irq 4"
                ce_pc = (ce_pc + 1) % 4
            insn = programs["snes_nor_read"][rd_pc]
            if insn == "set y, 12":
                rd_pc = 1
            elif insn == "mov x, pins":
                x = int(cart) | (int(rd) << 1) | (int(wr) << 2) | (int(rst) << 3)
                rd_pc = 2
            elif insn == "jmp x!=y snes_nor_inactive":
                rd_pc = 5 if x != 12 else 3
            elif insn == "irq clear 5":
                flags[1] = False
                rd_pc = 1
            elif insn == "jmp snes_nor_sample":
                rd_pc = 1
            elif insn == "irq 5":
                flags[1] = True
                rd_pc = 4
            if t >= 8:
                history = [pins(i) for i in range(t-7, t+1)]
                if len({sample[0] for sample in history}) == 1:
                    assert ce == (not cart), (phase,t,"CART-to-CE")
                if len({read_selected(sample) for sample in history}) == 1:
                    assert oe == read_selected((cart, rd, wr, rst)), (phase,t,"qualified read")
    print("NOR-only cross-PIO level model: early select, read qualification, release PASS")


def test_priority_sequence(pio_text: str) -> None:
    """Execute the native PIO programs against synchronized pin/IRQ samples."""
    class Machine:
        def __init__(self, name: str):
            self.code = []
            self.labels = {}
            self.pc = self.x = self.y = self.osr = self.delay = 0
            self.wrap_target = 0
            self.end = 0
            self.tx = []
            self.pins = self.dirs = 0
            self.waiting = False
            inside = False
            for raw in pio_text.splitlines():
                line = raw.split(";", 1)[0].strip()
                if line.startswith(".program"):
                    if inside:
                        break
                    inside = line.split()[1] == name
                elif inside and line:
                    if line == ".wrap_target":
                        self.wrap_target = len(self.code)
                    elif line == ".wrap":
                        self.end = len(self.code)
                    elif line.endswith(":"):
                        self.labels[line[:-1]] = len(self.code)
                    elif not line.startswith("."):
                        self.code.append(line)
            self.end = self.end or len(self.code)

        def step(self, sample, jmp_pin, flags, next_flags, status=False, flag_base=0):
            if self.delay:
                self.delay -= 1
                return
            line = self.code[self.pc]
            match = re.search(r"\[(\d+)\]$", line)
            delay = int(match[1]) if match else 0
            if match:
                line = line[:match.start()].strip()
            words = line.replace(",", "").split()
            op = words[0]
            args = words[1:]
            dest = self.pc + 1
            if op == "wait":
                if args[1] == "irq":
                    flag = flag_base + int(args[2])
                    if flags[flag] != bool(int(args[0])):
                        return
                    if int(args[0]):
                        next_flags[flag] = False
                else:
                    assert args[1:] == ["gpio", "34"], line
                    if bool((sample >> 1) & 1) != bool(int(args[0])):
                        return
            elif op == "jmp":
                condition = True
                if len(args) == 2:
                    condition = {"!x": self.x == 0, "x!=y": self.x != self.y,
                                 "pin": jmp_pin}[args[0]]
                if condition:
                    dest = self.labels[args[-1]]
            elif op == "mov":
                values = {"pins": sample, "status": -int(status), "~status": ~(-int(status)),
                          "osr": self.osr, "null": 0, "~null": 0xFFFFFFFF}
                setattr(self, args[0], values[args[1]] & 0xFFFFFFFF)
            elif op == "set":
                setattr(self, args[0], int(args[1]))
            elif op == "irq":
                flag = flag_base + int(args[-1])
                if args[0] == "wait":
                    if not self.waiting:
                        next_flags[flag] = True
                        self.waiting = True
                        return
                    if flags[flag]:
                        return
                    self.waiting = False
                else:
                    next_flags[flag] = args[0] != "clear"
            elif op == "pull":
                assert args == ["noblock"]
                self.osr = self.tx.pop(0) if self.tx else self.x
            elif op == "out":
                count = int(args[1])
                setattr(self, args[0] if args[0] != "pindirs" else "dirs",
                        self.osr & ((1 << count) - 1))
                self.osr >>= count
            else:
                fail(f"unsupported priority PIO instruction: {line}")
            self.pc = self.wrap_target if dest == self.end else dest
            self.delay = delay

    nor_cycles = []
    sram_cycles = []
    for phase in range(4):
        select = Machine("snes_priority_select")
        route = Machine("snes_priority_route")
        read = Machine("snes_priority_read")
        data = Machine("snes_priority_data")
        flags = [False] * 8
        # 4=early NOR CE (PIO1), 5=NOR OE, 6=read direction (PIO2).
        def tick(cart, rd, wr=1, rst=1, sram=1, response=None, clear_late=False):
            nonlocal flags
            if clear_late:
                flags[1] = False
                read.tx.clear()
            if response is not None:
                flags[0] = False
                read.tx.append(response)
            nxt = flags[:]
            select.step(cart, bool(sram), flags, nxt)
            route.step(cart | (rd << 1) | (wr << 2) | (rst << 3) | (sram << 4),
                       bool(rd), flags, nxt)
            read.step(rd << 1, bool(rd), flags, nxt)
            data.step(0, False, flags, nxt, flags[6])
            flags = nxt
            # A native service request never overlaps NOR output or RP data output.
            assert not (flags[5] and read.dirs), "simultaneous NOR and RP2350 data drive"
            if data.pins == 1:
                assert data.dirs == 0  # direction uses SET, not MCU data direction.

        for _ in range(phase + 12):
            tick(0, 1)
        assert flags[4] and not flags[5] and not flags[0], "NOR CE not preselected"
        nor_ready = 0
        for cycle in range(1, 25):
            tick(0, 0)
            if flags[5] and data.pins == 1 and not nor_ready:
                nor_ready = cycle
        assert 0 < nor_ready <= 13, "native NOR route exceeded the modeled cycle budget"
        nor_cycles.append(nor_ready)
        assert flags[4] and flags[5] and flags[6] and data.pins == 1
        assert not flags[0] and not read.dirs, "ordinary NOR read involved CPU"
        for _ in range(24):
            tick(1, 1)
        assert not any(flags[i] for i in (0, 4, 5, 6)) and data.pins == 0

        # Selected SRAM, with the CPU's encoded byte response.
        for _ in range(12):
            tick(0, 1, sram=0)
        assert not flags[4]
        for _ in range(8):
            tick(0, 0, sram=0)
        assert flags[0] and not flags[5]
        tick(0, 0, sram=0, response=0x80000000 | (0xFF << 9) | (0xA5 << 1) | 1)
        sram_ready = 0
        for cycle in range(1, 25):
            tick(0, 0, sram=0)
            if read.dirs == 0xFF and data.pins == 1 and not sram_ready:
                sram_ready = cycle + 1  # Include the response-insertion tick.
        assert 0 < sram_ready <= 17, "native response exceeded the modeled cycle budget"
        sram_cycles.append(sram_ready)
        assert read.pins == 0xA5 and read.dirs == 0xFF and data.pins == 1
        for _ in range(24):
            tick(1, 1)
        assert not read.dirs and not flags[6] and data.pins == 0

        # A no-drive acknowledgement must not enable the translator or leave outputs armed.
        for _ in range(10):
            tick(1, 0)
        assert flags[0]
        tick(1, 0, response=0x80000000)
        for _ in range(10):
            tick(1, 0)
        assert not read.dirs and not flags[6] and data.pins == 0
        for _ in range(8):
            tick(1, 1)
        for _ in range(24):
            tick(0, 0)
        assert flags[5] and flags[6] and data.pins == 1 and not read.dirs
        for _ in range(16):
            tick(1, 1)
        # Withhold the response past release. Flush late data before rearming.
        for _ in range(10):
            tick(1, 0)
        assert flags[0]
        for _ in range(12):
            tick(1, 1)
        assert flags[1] and not read.dirs and not flags[6]
        read.tx.append(0x8001FFFF)
        # A stalled software request must not hold the autonomous NOR route.
        for _ in range(12):
            tick(0, 1)
        for _ in range(24):
            tick(0, 0)
        assert flags[5] and flags[6] and data.pins == 1 and not read.dirs
        assert flags[1], "NOR read retired the CPU timeout"
        for _ in range(24):
            tick(1, 1)
        assert not read.dirs and not flags[5], "late data drove the bus"
        flags[0] = False
        tick(1, 1, clear_late=True)
        for _ in range(12):
            tick(1, 1)
        assert not read.tx and not flags[1] and not read.dirs
    print("Native priority PIO model: independent NOR, SRAM response, late-response isolation PASS")
    print(f"Native PIO model: NOR qualification + direction <= {max(nor_cycles)} PIO cycles; "
          f"FIFO response to SRAM direction <= {max(sram_cycles)} PIO cycles")

def main() -> None:
    pio_text = PIO.read_text()
    if ".pio_version 1" not in pio_text:
        fail("RP2350 PIO source must declare .pio_version 1")
    programs = parse_programs(pio_text)
    test_pin_map()
    test_instruction_ram(programs)
    test_input_strobes(programs)
    test_pio_source_contract(pio_text)
    test_cpp_setup()
    test_layout_and_response()
    test_cmake()
    test_nor_only_sequence(pio_text)
    test_priority_sequence(pio_text)
    print("pio_static_tests: PASS")


if __name__ == "__main__":
    main()
