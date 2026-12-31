"""Create deterministic read-only SD test assets; no media downloads required."""
import struct
import zlib
from pathlib import Path

def generate(directory: Path):
    audio = directory / "audio/FFFE.brr"
    video = directory / "video/FFFE.fmv"
    audio.parent.mkdir(parents=True, exist_ok=True)
    video.parent.mkdir(parents=True, exist_ok=True)
    # Non-musical BRR diagnostic bit pattern; enough blocks for sustained FIFO refills.
    brr = bytes((0, 0x12, 0x34, 0, 0, 0, 0, 0, 0))
    audio.write_bytes(brr * 32768)
    frame = b"\x5a\xa5" + bytes(32 + 32*28*2 + 32 - 2)
    duration = 1600
    header = struct.pack("<4sBBHHHIIIII", b"SFXV", 1, 0, 256, 224, 32, 1, duration, 0, 0, 0)
    frame_header = struct.pack("<IHBBIIII", 0, 1, 0, 0, len(frame), len(frame),
                               zlib.crc32(frame), duration)
    video.write_bytes(header + frame_header + frame)

if __name__ == "__main__":
    import sys
    generate(Path(sys.argv[1]))
