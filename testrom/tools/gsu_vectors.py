#!/usr/bin/env python3
"""Independent GSU instruction-family vectors shared by the ROM and host execution test."""
from pathlib import Path

BASE = 0x2000
RESULT = 0x0400

class Kernel:
    def __init__(self, name, base):
        self.name, self.base = name, base
        self.code, self.expected = bytearray(), []

    def emit(self, *data):
        self.code.extend(data)

    def iwt(self, reg, value):
        self.emit(0xF0+reg, value & 255, value >> 8)

    def sm(self, reg, addr):
        self.emit(0x3E, 0xF0+reg, addr & 255, addr >> 8)

    def result(self, reg, expected):
        self.sm(reg, RESULT + 2*len(self.expected))
        self.expected.append(expected)

    def unary(self, opcode, value, expected, alt=0):
        self.iwt(0, value)
        if alt: self.emit(0x3C+alt)
        self.emit(opcode)
        self.result(0, expected)

    def binary(self, opcode, lhs, rhs, expected, alt=0):
        self.iwt(0, lhs)
        self.iwt(2, rhs)
        if alt: self.emit(0x3C+alt)
        self.emit(opcode+2)
        self.result(0, expected)

    def finish(self):
        self.emit(0, 1)


def kernels():
    result = []
    def group(name):
        base = BASE + sum(len(k.code) for k in result)
        k = Kernel(name, base)
        result.append(k)
        return k

    k = group("Arithmetic")
    k.binary(0x50, 0xFFFF, 1, 0)
    # ADD establishes carry; ADC consumes it.
    k.iwt(0, 1); k.iwt(2, 2); k.emit(0x3D, 0x52); k.result(0, 4)
    k.binary(0x50, 0x1000, 0, 0x1002, 2)
    k.iwt(0, 0xFFFF); k.iwt(2,1); k.emit(0x52)
    k.iwt(0, 1); k.emit(0x3F, 0x52); k.result(0, 4)
    k.binary(0x60, 0x0000, 1, 0xFFFF)
    k.iwt(0, 10); k.iwt(2, 3); k.emit(0x3D, 0x62); k.result(0, 6)
    k.binary(0x60, 10, 0, 8, 2)
    k.iwt(0, 0x1234); k.iwt(2, 0x1234); k.emit(0x3F, 0x62); k.result(0, 0x1234)
    k.iwt(3, 0xFFFF); k.emit(0xD3); k.result(3, 0)
    k.emit(0xE3); k.result(3, 0xFFFF); k.finish()

    k = group("Logic")
    for op, lhs, rhs, expected, alt in (
        (0x70, 0xA55A, 0x0FF0, 0x0550, 0), (0x70, 0xA55A, 0x0FF0, 0xA00A, 1),
        (0x70, 0xFFFF, 0, 2, 2), (0x70, 0xFFFF, 0, 0xFFFD, 3),
        (0xC0, 0xA500, 0x005A, 0xA55A, 0), (0xC0, 0xA55A, 0xFFFF, 0x5AA5, 1),
        (0xC0, 0x1000, 0, 0x1002, 2), (0xC0, 0x1002, 0, 0x1000, 3)):
        k.binary(op,lhs,rhs,expected,alt)
    k.unary(0x4F, 0xA55A, 0x5AA5)
    k.unary(0x4D, 0x1234, 0x3412)
    k.unary(0x95, 0x1280, 0xFF80)
    k.unary(0x9E, 0xABCD, 0x00CD)
    k.unary(0xC0, 0xABCD, 0x00AB); k.finish()

    k = group("Shifts")
    k.unary(0x03, 0x8001, 0x4000)
    k.unary(0x04, 0x8000, 1)
    k.unary(0x97, 2, 0x8001)
    k.unary(0x96, 0xFFFD, 0xFFFE)
    k.unary(0x96, 0xFFFF, 0, 1)
    k.unary(0x96, 0xFFFC, 0xFFFE, 1); k.finish()

    k = group("Multiply")
    for alt, value in enumerate((0xFFFA, 0x02FA, 0xFFFC, 0x01FC)):
        k.binary(0x80, 0xFE, 3, value, alt)
    k.iwt(0, 0x4001); k.iwt(6, 0x4000); k.emit(0x9F); k.result(0, 0x1000)
    k.iwt(0, 0x4001); k.emit(0x3D, 0x9F); k.result(0,0x1000); k.result(4,0x4000)
    k.finish()

    k = group("Registers")
    # MOVE and MOVES differ in flag updates, with nonzero source/destination.
    k.iwt(3,0xBEEF); k.emit(0x23,0x15); k.result(5,0xBEEF)
    k.emit(0x26,0xB3); k.result(6,0xBEEF)
    k.emit(0xA7,0x80); k.result(7,0xFF80)
    k.iwt(5,0x1111); k.iwt(6,0x2222); k.emit(0x17,0xB5,0x56); k.result(7,0x3333)
    k.finish()

    k = group("Memory")
    k.iwt(1,0x0500); k.iwt(0,0x1234); k.emit(0x31,0x41); k.result(0,0x1234)
    k.iwt(0,0x00AB); k.emit(0x3D,0x31,0x41); k.result(0,0x12AB)
    k.emit(0x3D,0x41); k.result(0,0x00AB)
    k.emit(0x41); k.iwt(0,0xBEEF); k.emit(0x90,0x41); k.result(0,0xBEEF)
    k.iwt(2,0x7654); k.emit(0x3E,0xA2,0x40,0x3D,0xA3,0x40); k.result(3,0x7654)
    k.sm(2,0x0502); k.emit(0x3D,0xF3,0x02,0x05); k.result(3,0x7654)
    # RAMB must keep distinct values in both physical banks.
    k.iwt(0,1); k.emit(0x3E,0xDF); k.iwt(2,0x9876); k.sm(2,0x0502)
    k.emit(0x3D,0xF3,0x02,0x05)
    k.iwt(0,0); k.emit(0x3E,0xDF); k.result(3,0x9876)
    k.emit(0x3D,0xF3,0x02,0x05); k.result(3,0x7654); k.finish()

    k = group("RomVariants")
    # The linker places these bytes within a mandatory 32 KiB kernel bank.
    k.iwt(0,1); k.emit(0x3F,0xDF); k.iwt(14,0x7FFF)
    k.emit(0xEF); k.result(0,0x006F)
    k.iwt(0,0x1234); k.emit(0x3D,0xEF); k.result(0,0x6F34)
    k.iwt(0,0x1234); k.emit(0x3E,0xEF); k.result(0,0x126F)
    k.iwt(14,0x7FFC); k.emit(0x3F,0xEF); k.result(0,0xFFFF)
    # GETC, CMODE and RPIX exercise the colour path independently.
    k.iwt(0,0); k.emit(0x3D,0x4E)
    k.iwt(14,0x7FFF); k.emit(0xDF)
    k.iwt(1,0); k.iwt(2,0); k.emit(0x4C)
    k.iwt(1,0); k.emit(0x3D,0x4C); k.result(0,0x6F)
    k.finish()

    k = group("Branches")
    # For each condition, exercise both paths; the delay slot is always NOP.
    # R0 arithmetic supplies Z/S/C/V independently of the branch opcode.
    for op, lhs, rhs, taken in (
        (0x05,0,0,True),
        (0x06,1,1,True),(0x06,0,1,False),
        (0x07,0,1,True),(0x07,1,1,False),
        (0x08,1,1,False),(0x08,0,1,True),
        (0x09,1,1,True),(0x09,0,1,False),
        (0x0A,1,1,True),(0x0A,0,1,False),
        (0x0B,0,1,True),(0x0B,1,1,False),
        (0x0C,0,1,True),(0x0C,1,1,False),
        (0x0D,1,1,True),(0x0D,0,1,False),
        (0x0E,1,1,True),(0x0E,0x8000,1,False),
        (0x0F,0x8000,1,True),(0x0F,1,1,False)):
        k.iwt(3,0x1111); k.iwt(0,lhs); k.iwt(2,rhs); k.emit(0x62)
        k.emit(op,4,1) # target is immediately after delay slot + 3-byte IWT.
        k.iwt(3,0x2222); k.result(3,0x1111 if taken else 0x2222)
    k.finish()

    k = group("Control")
    k.emit(0x02) # CACHE
    k.iwt(0,0); k.iwt(12,3)
    k.iwt(13,k.base+len(k.code)+3)
    k.emit(0xD0,0x3C,1)
    k.result(0,3); k.result(12,0)
    # LINK records PC at the pipeline's delay slot plus displacement.
    for n in range(1,5):
        pc = k.base + len(k.code)
        k.emit(0x90+n,1)
        k.result(11,pc+1+n)
    k.iwt(8,k.base+len(k.code)+3+1+1+3)
    k.emit(0x98,1); k.iwt(0,0xEEEE)
    k.result(0,3)
    k.iwt(8,1); target = k.base+len(k.code)+3+2+1+3
    k.iwt(0,target)
    k.emit(0x3D,0x98,1); k.iwt(0,0xEEEE)
    k.result(0,target)
    k.finish()

    return result


def pio_worker():
    """Run until the CPU writes the stop word; touch ROM and private shared RAM."""
    base = BASE + sum(len(group.code) for group in kernels())
    k = Kernel("PioWorker", base)
    k.iwt(0, 1); k.emit(0x3F, 0xDF)  # ROM bank 1
    k.iwt(2, 0); k.iwt(5, 0)
    loop = len(k.code)
    k.iwt(14, 0x7FFF); k.emit(0x23, 0xEF)
    k.sm(3, 0x0804)
    k.emit(0xD5); k.sm(5, 0x0802)
    k.emit(0x3D, 0xF0, 0x00, 0x08, 0x52)
    displacement = loop - (len(k.code) + 2)
    assert -128 <= displacement <= 127
    k.emit(0x09, displacement & 0xFF, 1)
    k.finish()
    return k


def emit(generated):
    generated.mkdir(parents=True, exist_ok=True)
    groups = kernels()
    fx = ['; Generated instruction vectors.', '.segment "FXVECTORS"']
    cpu = ['; Generated expected results.', '.segment "RODATA"', 'VectorExpected:']
    for k in groups + [pio_worker()]:
        fx += [f'.export FxKernel_{k.name}', f'FxKernel_{k.name}:']
        fx += ['    .byte ' + ','.join(f'${x:02X}' for x in k.code[i:i+16]) for i in range(0,len(k.code),16)]
        if k.expected:
            cpu += ['    .word ' + ','.join(f'${x:04X}' for x in k.expected)]
    (generated/'gsu_vectors.inc').write_text('\n'.join(fx)+'\n')
    (generated/'gsu_expected.inc').write_text('\n'.join(cpu)+'\n')


def emit_host_header(path):
    lines = ["// Generated from the same bytecode and expected words used by the ROM."]
    groups = kernels()
    for i,k in enumerate(groups):
        lines += [f"static const uint8_t code_{i}[] = {{" + ",".join(map(str,k.code)) + "};",
                  f"static const uint16_t expected_{i}[] = {{" + ",".join(map(str,k.expected)) + "};"]
    lines += ["static const struct { const char* name; unsigned base; const uint8_t* code;",
              "    size_t code_size; const uint16_t* expected; size_t count; } vectors[] = {"]
    for i,k in enumerate(groups):
        lines.append(f'    {{"{k.name}",{k.base},code_{i},sizeof(code_{i}),expected_{i},sizeof(expected_{i})/sizeof(uint16_t)}},')
    lines += ["};"]
    worker = pio_worker()
    lines += [f"static constexpr unsigned pio_worker_base = {worker.base};",
              "static const uint8_t pio_worker_code[] = {" + ",".join(map(str,worker.code)) + "};"]
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines)+"\n")


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument("--host-header", type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    emit(root/'generated')
    if args.host_header:
        emit_host_header(args.host_header)

