#!/usr/bin/env python3
"""Write the RISC OS 3.70 or 3.71 image a build uses: mkrom37.py <rom dir> <rom.bin>.

The directory is named riscos370 or riscos371 and holds ROM370 or ROM371, which is
downloaded and checked if it is missing. Nothing is added to the image yet; the
3.11 build's tools/mkapps.py is where its bundled apps and module go in.

The self test at power on adds up every word of the ROM bar the last two and
expects zero. 3.71 passes. The 3.70 image comes to 0x0625B2CD, the same in the
archive.org and 4corn copies, so the test fails, and it then spends 60 million
instructions blinking the fault out on the floppy drive's light before carrying
on: ~40s on a console. The word kept for balancing the sum is adjusted here so
the test passes, and nothing else changes.
"""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from romscan import load_rom

rom = bytearray(load_rom(sys.argv[1]))
words = struct.unpack(f"<{len(rom) // 4}I", rom)
total = sum(words[:-2]) & 0xFFFFFFFF
if total:
    struct.pack_into("<I", rom, len(rom) - 12, (words[-3] - total) & 0xFFFFFFFF)
    print(f"balanced the ROM's checksum (the sum was {total:#x})")
Path(sys.argv[2]).write_bytes(rom)
