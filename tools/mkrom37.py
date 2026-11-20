#!/usr/bin/env python3
"""Write the RISC OS 3.70 or 3.71 image a build uses: mkrom37.py <rom dir> <rom.bin>.

The directory is named riscos370 or riscos371 and holds ROM370 or ROM371, which is
downloaded and checked if it is missing. Nothing is added to the image yet; the
3.11 build's tools/mkapps.py is where its bundled apps and module go in.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from romscan import load_rom

Path(sys.argv[2]).write_bytes(load_rom(sys.argv[1]))
