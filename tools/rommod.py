#!/usr/bin/env python3
"""Name the ROM module holding each address: rommod.py <rom dir> <hex addr>..."""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).parent))
from romscan import ROM_BASE, load_rom, find_chain, module_info

rom = load_rom(sys.argv[1])
modules = [module_info(rom, offset) for offset in find_chain(rom)]
for text in sys.argv[2:]:
    offset = int(text, 16) & 0x7FFFFF
    name = next((m["title"] for m in modules if m["offset"] <= offset < m["offset"] + m["length"]), "before the modules")
    print(f"{ROM_BASE + offset:07X} {name}")
