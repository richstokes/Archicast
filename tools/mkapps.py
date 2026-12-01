#!/usr/bin/env python3
"""Build rom.bin: the ROM, a module that registers bundled apps, and a file pack.

The pack follows the 2MB ROM in rom.bin and is mapped at PACK_BASE by mach.c, one
cold page at a time. ResourceFS only ever sees ordinary memory.
"""
import hashlib
import json
import struct
import sys
import urllib.request
from pathlib import Path

import basic
from romscan import find_chain, load_rom, module_info, word
from scorpress import unpack

PACK_BASE = 0x3C00000
PAGE = 0x8000
MODULE_AT = 0x1FFD00  # padding after the credits text, before the checksum words
ROM_END = 0x1FFFE0
# RISC OS 3.71 (--machine rpc) is 4MB with ~350KB unused before its checksum
# words. Its kernel maps a second image of the ROM at PACK_BASE, and
# src/rpc/mach.c shows the pack there instead.
RPC_MODULE_AT = 0x3A8D10
RPC_ROM_END = 0x3FFFF0
ROOT = Path(__file__).resolve().parent.parent


def fetch(app, cache):
    """Download the app's pinned upstream files once."""
    paths = {}
    upstream = app.get("upstream", {})
    for key, entry in upstream.get("files", {}).items():
        path = cache / app["name"] / key
        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            url = upstream["base"] + urllib.request.quote(entry["path"])
            print(f"fetching {url}")
            with urllib.request.urlopen(url) as reply:
                path.write_bytes(reply.read())
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        if digest != entry["sha256"]:
            sys.exit(f"{path}: sha256 {digest} is not the pinned {entry['sha256']}")
        paths[key] = path
    return paths


def sprite_file(art):
    """A sprite file from text art: the name, then a hex Wimp colour or . per pixel."""
    name, *rows = art.split()
    width, height = len(rows[0]), len(rows)
    image, mask = bytearray(), bytearray()
    for row in rows:
        pixels = [int(c, 16) if c != "." else 0 for c in row]
        solid = [15 if c != "." else 0 for c in row]
        for source, dest in ((pixels, image), (solid, mask)):
            line = bytes(source[n] | (source[n + 1] << 4 if n + 1 < width else 0) for n in range(0, width, 2))
            dest += line + bytes(-len(line) & 3)
    words = len(image) // height // 4
    head = struct.pack("<I12s", 44 + len(image) * 2, name.encode())
    head += struct.pack("<8I", words - 1, height - 1, 0, (width * 4 - 1) & 31, 44, 44 + len(image), 12, 0)[:28]
    area = struct.pack("<III", 1, 16, 16 + len(head) + len(image) * 2)
    return area + head + image + mask


def load_apps(cache):
    apps = []
    for manifest in sorted((ROOT / "apps").glob("*/app.json")):
        app = json.loads(manifest.read_text())
        paths = fetch(app, cache)
        for entry in app["files"]:
            if "basic" in entry:
                source = manifest.parent / entry["basic"]
                entry["data"] = basic.tokenise(source.read_text(encoding="latin-1"))
                continue
            if "art" in entry:
                entry["data"] = sprite_file((manifest.parent / entry["art"]).read_text())
                continue
            source = paths[entry["upstream"]] if "upstream" in entry else manifest.parent / entry["local"]
            entry["data"] = source.read_bytes()
            if entry.get("unpack") == "scorpress":
                entry["data"] = unpack(entry["data"])
        apps.append(app)
    return apps


def file_record(app, entry):
    """One ResourceFS file, minus the leading link to the next one."""
    if "type" in entry:
        load, exec_addr = 0xFFF00043 | int(entry["type"], 16) << 8, 0
    else:
        load, exec_addr = int(entry["load"], 16), int(entry["exec"], 16)
    data = entry["data"]
    path = entry.get("path") or f"Apps.{app['name']}.{entry['name']}"
    name = path.encode() + b"\0"
    name += bytes(-len(name) & 3)
    head = struct.pack("<IIII", load, exec_addr, len(data), 3) + name
    return head + struct.pack("<I", len(data) + 4) + data + bytes(-len(data) & 3)


def build_pack(apps):
    """Files ascending by size, so headers share as few pages as possible.

    Every ResourceFS lookup walks every header. The last file links back to a
    zero word ahead of it rather than on past its data, so that walk does not
    pull in the page where the largest file ends.
    """
    records = sorted((file_record(app, e) for app in apps for e in app["files"]), key=len)
    pack = bytearray()
    for index, record in enumerate(records):
        link = 4 + len(record)
        if index == len(records) - 2:
            link += 4
        elif index == len(records) - 1:
            pack += bytes(4)
            link = -4 & 0xFFFFFFFF
        pack += struct.pack("<I", link) + record
    return bytes(pack)


DUMPER_NUMBER = 40      # no Acorn dumper uses it
PDRIVER_DP = 7          # PDriverDP's number with the PDriver sharer
PDRIVER_VERSION = 0x148 # the newest PDriverDP takes; has to fit a MOV
XDREAM_PRINT_DUMP = 0xEF0EDC19  # X form of DreamNet SWI +25
XDREAM_BOX_FS = 0xEF0EDC21      # +33, src/dreambox.c
XDREAM_BOX_INIT = 0xEF0EDC22    # +34
XDREAM_BOX_TASK = 0xEF0EDC23    # +35
XDREAM_RESET = 0xEF0EDC24       # +36
BOX_FS_NUMBER = 0xDC            # BOX_FS_NUMBER in src/dreambox.h
BOX_FILES = 4                   # HANDLES there; FileSwitch refuses a fifth open
BOX_WORKSPACE = 576             # RMA for the error block, the icon bar task's blocks and the boot commands
SCRAP_CMD2 = 480                # SCRAP_FILE_CMD in src/net.c
SYSTEM_CMD = 512                # SYSTEM_PATH_CMD in src/net.c
BOX_ENTRIES = ["fs_open", "fs_get", "fs_put", "fs_args", "fs_close", "fs_file", "fs_func"]
# The SWIs the icon bar task asks for, in the order of TASK_* in src/dreambox.h
TASK_SWIS = [
    0xEF0600C0,  # XWimp_Initialise
    0xEF0600C2,  # XWimp_CreateIcon
    0xEF0600C7,  # XWimp_Poll
    0xEF0600D4,  # XWimp_CreateMenu
    0xEF02000C,  # XOS_GBPB
    0xEF0600DF,  # XWimp_ReportError
    0xEF020005,  # XOS_CLI
    0xEF0600DD,  # XWimp_CloseDown
]
PRINT_ERROR = b"The network printer failed. See !NetPrint for why.\0"


def assemble(items, want_labels=False):
    """Words, or functions of (address, labels) giving a word; strings are labels, bytes data."""
    labels, at = {}, 0
    for item in items:
        if isinstance(item, str):
            labels[item] = at
        elif isinstance(item, bytes):
            at += len(item) + (-len(item) & 3)
        else:
            at += 4
    out, at = bytearray(), 0
    for item in items:
        if isinstance(item, str):
            continue
        if isinstance(item, bytes):
            data = item + bytes(-len(item) & 3)
        else:
            data = struct.pack("<I", item(at, labels) if callable(item) else item)
        out += data
        at += len(data)
    return labels if want_labels else bytes(out)


def adr(reg, label):
    def encode(at, labels):
        offset = labels[label] - (at + 8)
        if offset < 0:
            assert -offset < 256
            return 0xE24F0000 | reg << 12 | -offset  # SUB reg,pc,#
        assert offset < 256
        return 0xE28F0000 | reg << 12 | offset
    return encode


def mov_offset(reg, label):
    """MOV reg,#label's offset from the module start, as a rotated immediate"""
    def encode(at, labels):
        value = labels[label]
        for rot in range(16):
            imm = (value << 2 * rot | value >> (32 - 2 * rot)) & 0xFFFFFFFF
            if imm < 256:
                return 0xE3A00000 | reg << 12 | rot << 8 | imm
        raise AssertionError(f"{label} at {value:#x} doesn't fit a MOV")
    return encode


def branch(cond, label):
    return lambda at, labels: cond << 28 | 0x0A000000 | ((labels[label] - (at + 8)) >> 2 & 0xFFFFFF)


def offset(label):
    return lambda at, labels: labels[label]


EQ, CC, HI, VS, AL = 0, 3, 8, 6, 14


def arm_module():
    return assemble(module_items())


def box_entries():
    """ROM offsets of the Dreambox veneers and the task's SWI table. FileSwitch
    reaches the veneers only through the filing system block, and the table only
    through a computed jump, so the recompiler needs telling (tools/armxlat.py)."""
    labels = assemble(module_items(), want_labels=True)
    names = BOX_ENTRIES + [f"task_{n}" for n in range(len(TASK_SWIS) + 1)]
    return [MODULE_AT + 4 + labels[name] for name in names]


# 3.71 keeps its printer modules in ROM but dormant, for !Printers to start.
# The dumper registers with PDriverDP and uses PDumperSupport, so on that
# machine the module starts them itself, before anything else.
DORMANT_PRINTERS = [b"RMReInit PDumperSupport\0", b"RMReInit PDriverDP\0"]
WAKE_PRINTERS = False


def wake_printers():
    if not WAKE_PRINTERS:
        return []
    items = []
    for n in range(len(DORMANT_PRINTERS)):
        items += [adr(0, f"wake_{n}"), 0xEF020005]  # ADR r0,command; SWI XOS_CLI
    return items


def printer_commands():
    if not WAKE_PRINTERS:
        return []
    items = []
    for n, command in enumerate(DORMANT_PRINTERS):
        items += [f"wake_{n}", command]
    return items + ["modefile", MODEFILE_COMMAND]


# 3.71 only offers mode selectors, and so 16 and 32 bit colour, with a mode
# definition file loaded, which a Risc PC's !Boot would do. Ours is in the pack.
MODEFILE_PATH = "Resources.Archicast.Modes"
MODEFILE_COMMAND = b"LoadModeFile Resources:$." + MODEFILE_PATH.encode() + b"\0"
# The desktop then starts in the most colours the Dreamcast can show at 640x480.
# 16 million needs more screen memory than a machine with no VRAM gets.
WIMPMODE_COMMAND = b"WimpMode X640 Y480 C32K\0"


def load_modefile():
    if not WAKE_PRINTERS:
        return []
    return [adr(0, "modefile"), 0xEF020005,  # ADR r0,command; SWI XOS_CLI
            adr(0, "wimpmode"), 0xEF020005]


def wimpmode_command():
    """After init, where its ADR reaches it and the strings before init stay in range"""
    if not WAKE_PRINTERS:
        return []
    return ["wimpmode", WIMPMODE_COMMAND]


def module_items():
    """Registers the pack, the printer dumper and the scrap variables !Scrap would set.

    Also answers ResourceFS restarting. The dumper is a veneer PDriverDP calls with a
    reason in r11. Colours are PDumperSupport's, as in PDumperDM, and for 1 bit strips
    that's just arithmetic. We skip its StartJob, which insists on a palette file off
    a printer definition disc. The rest goes to src/net.c, which says 1 to be called
    again while the ring drains.
    It registers in init because PDumperDM just took this same path, so boot stays
    free of overlays.

    It also adds the Dreambox filing system. Each FileSwitch entry puts its number
    in r12, which FileSwitch doesn't need back, and calls DreamNet_BoxFS until r12
    stops saying 1 (call again). 2 means r0 points at an error.

    *Desktop_Dreambox enters the module as the Dreambox icon bar task. Its code
    is a loop that issues whichever SWI DreamNet_BoxTask names in r10, so all
    the decisions are in src/dreambox.c and it needs no memory of its own.

    Ctrl+Break is a soft reset: the RMA and system variables stay, init does not
    run again, and modules only get Service_Reset. No task survives it, so that
    tells src/net.c to forget the ones it knew were running.
    """
    title = b"DreamApps\0"
    help_text = b"DreamApps\t0.06 (3 Nov 2026)\0"
    return [
        "start",
        offset("task"),
        offset("init"),
        0,                 # final
        offset("service"),
        offset("title"),
        offset("help"),
        offset("commands"),
        *printer_commands(),  # here, where ADR reaches them from init
        "init",
        0xE92D4100,        # STMFD sp!,{r8,lr}
        *wake_printers(),
        0xE3A0050F,        # MOV r0,#PACK_BASE
        0xEF061B40,        # SWI XResourceFS_RegisterFiles
        *load_modefile(),
        0xE3A00102,        # MOV r0,#&80000000 (add a dumper)
        0xE3A01000 | DUMPER_NUMBER,  # MOV r1,#number
        0xE3A02F00 | PDRIVER_VERSION >> 2,  # MOV r2,#version
        0xE3A03000,        # MOV r3,#0
        adr(4, "dumper"),  # ADR r4,dumper
        0xE3A050FF,        # MOV r5,#255 (branches)
        0xE3A06007,        # MOV r6,#7 (strip types)
        0xE3A08000 | PDRIVER_DP,  # MOV r8,#PDriverDP
        0xEF0A015B,        # SWI XPDriver_MiscOpForDriver
        0xE3A00006,        # MOV r0,#6 (claim)
        0xE3A03000 | BOX_WORKSPACE >> 2 | 15 << 8,  # MOV r3,#workspace
        0xEF02001E,        # SWI XOS_Module
        XDREAM_BOX_INIT,   # SWI XDreamNet_BoxInit (r2 -> workspace, out r0 -> first command)
        0xEF020005,        # SWI XOS_CLI (set Wimp$ScrapDir)
        0xE2820F00 | SCRAP_CMD2 >> 2,  # ADD r0,r2,#second command
        0xEF020005,        # SWI XOS_CLI (set Wimp$Scrap)
        0xE2820F00 | SYSTEM_CMD >> 2,  # ADD r0,r2,#third command
        0xEF020005,        # SWI XOS_CLI (set System$Path)
        0xE3A0000C,        # MOV r0,#12 (add a filing system)
        adr(1, "start"),   # ADR r1,start (the module base)
        mov_offset(2, "fsinfo"),  # MOV r2,#fsinfo
        0xE3A03000,        # MOV r3,#0 (private word)
        0xEF020029,        # SWI XOS_FSControl
        0xE1500000,        # CMP r0,r0 (a failure must not fail the boot)
        0xE8BD8100,        # LDMFD sp!,{r8,pc}
        *wimpmode_command(),
        "service",
        0xE3310027,        # TEQ r1,#&27 (Service_Reset)
        branch(EQ, "reset"),
        0xE3510060,        # CMP r1,#&60 (Service_ResourceFSStarting)
        0x11A0F00E,        # MOVNE pc,lr
        0xE92D4001,        # STMFD sp!,{r0,lr}
        0xE3A0050F,        # MOV r0,#PACK_BASE
        0xE1A0E00F,        # MOV lr,pc
        0xE1A0F002,        # MOV pc,r2
        0xE8BD8001,        # LDMFD sp!,{r0,pc}
        "reset",
        0xE92D4001,        # STMFD sp!,{r0,lr}
        XDREAM_RESET,      # SWI XDreamNet_Reset
        0xE8BD8001,        # LDMFD sp!,{r0,pc}
        "dumper",
        0xE33B0002,        # TEQ r11,#2
        branch(EQ, "colour"),
        0xE92D4001,        # STMFD sp!,{r0,lr}
        "again",
        0xE59D0000,        # LDR r0,[sp]
        XDREAM_PRINT_DUMP, # SWI XDreamNet_PrintDump
        0xE3500001,        # CMP r0,#1
        branch(EQ, "again"),
        branch(HI, "failed"),
        0xE8FD8001,        # LDMFD sp!,{r0,pc}^
        "failed",
        adr(0, "error"),   # ADR r0,error
        0xE28DD004,        # ADD sp,sp,#4
        0xE8BD4000,        # LDMFD sp!,{lr}
        0xE39EF201,        # ORRS pc,lr,#V
        "colour",
        0xE92D4C07,        # STMFD sp!,{r0-r2,r10,r11,lr}
        0xE1A01000,        # MOV r1,r0
        0xE1A00003,        # MOV r0,r3
        0xEF061B06,        # SWI XPDumper_SetColour
        branch(VS, "bad"),
        0xE8FD8C07,        # LDMFD sp!,{r0-r2,r10,r11,pc}^
        "bad",
        0xE28DD004,        # ADD sp,sp,#4
        0xE8BD4C06,        # LDMFD sp!,{r1,r2,r10,r11,lr}
        0xE39EF201,        # ORRS pc,lr,#V
        0,                 # end of service
        "error",
        0x00CDC000,        # error number
        PRINT_ERROR,
        "fsinfo",
        offset("fsname"),  # name
        offset("fsname"),  # startup text
        *(offset(name) for name in BOX_ENTRIES[:6]),
        BOX_FS_NUMBER | BOX_FILES << 16,
        offset("fs_func"),
        0,                 # GBPB: files are buffered
        0,                 # extra information word
        *(item for n, name in enumerate(BOX_ENTRIES) for item in (
            name,
            0xE3A0C000 | n,  # MOV r12,#entry
            branch(AL, "box"))),
        "box",
        0xE92D4000,        # STMFD sp!,{lr}
        "box_again",
        XDREAM_BOX_FS,     # SWI XDreamNet_BoxFS
        0xE35C0001,        # CMP r12,#1
        branch(EQ, "box_again"),
        0xE8BD4000,        # LDMFD sp!,{lr}
        0x33DEF201,        # BICCCS pc,lr,#V (r12 = 0, done)
        0xE39EF201,        # ORRS pc,lr,#V (r12 = 2, r0 -> error)
        "commands",
        b"Desktop_Dreambox\0",
        offset("desktop"),
        0x00FF0000,        # 0 to 255 parameters
        0,                 # syntax
        0,                 # help
        0,                 # end of commands
        "desktop",
        0xE1A02000,        # MOV r2,r0 (the tail)
        0xE3A00002,        # MOV r0,#2 (enter)
        adr(1, "title"),   # ADR r1,title
        0xEF02001E,        # SWI XOS_Module
        0xE1A0F00E,        # MOV pc,lr
        "task",
        0xE3E0A000,        # MVN r10,#0 (just started)
        "task_loop",
        XDREAM_BOX_TASK,   # SWI XDreamNet_BoxTask
        0xE08FF18A,        # ADD pc,pc,r10,LSL #3
        0xE1A00000,        # NOP (skipped)
        *(item for n, swi in enumerate(TASK_SWIS) for item in (
            f"task_{n}",
            swi,
            branch(AL, "task_loop"))),
        f"task_{len(TASK_SWIS)}",
        0xEF000011,        # SWI OS_Exit
        "fsname",
        b"Dreambox\0",
        "title",
        title,
        "help",
        help_text,
    ]


def patch_rom(rom):
    """Hang the module off the end of the chain, which is full of credits text."""
    rom = bytearray(rom)
    chain = find_chain(bytes(rom))
    last = chain[-1]
    if word(rom, last + word(rom, last)) != 0 or rom[MODULE_AT:ROM_END] != b"\xff" * (ROM_END - MODULE_AT):
        sys.exit("this ROM's layout is not the expected image")
    module = arm_module()
    if MODULE_AT + 8 + len(module) > ROM_END:
        sys.exit(f"the module is {len(module)} bytes, too big for the gap")
    struct.pack_into("<I", rom, last, MODULE_AT - last)
    rom[MODULE_AT:MODULE_AT + 4 + len(module) + 4] = struct.pack("<I", len(module) + 4) + module + bytes(4)
    if len(rom) == 0x400000:
        # The Risc PC self test adds up every word bar the last two and wants
        # zero, or it blinks a fault code for most of a minute before going on
        words = struct.unpack(f"<{len(rom) // 4}I", rom)
        total = sum(words[:-2]) & 0xFFFFFFFF
        struct.pack_into("<I", rom, len(rom) - 12, (words[-3] - total) & 0xFFFFFFFF)
    return bytes(rom)


def encode_imm(value):
    """An ARM data processing immediate for value, or None."""
    for rot in range(16):
        v = ((value << (rot * 2)) | (value >> (32 - rot * 2))) & 0xFFFFFFFF if rot else value
        if v < 256:
            return rot << 8 | v
    return None


def patch_screen_base(data, top, size):
    """Point an Archimedes game's reads of the 3.11 kernel's &164 at its screen.

    3.11 keeps the start of screen memory at &164, and games that bank switch
    read it directly (MOV rX,#&164 then LDR rY,[rX]). 3.71 keeps a physical
    address there, which aborts. The screen's logical start is top-size once
    the game's !Run has fixed the size, so each pair becomes MOV rX,#top and
    SUB rY,rX,#size. Every read has to be that pattern, or the build stops.
    """
    data = bytearray(data)
    w = lambda o: struct.unpack_from("<I", data, o)[0]
    mov_top, sub_size = encode_imm(top), encode_imm(size)
    assert mov_top is not None and sub_size is not None
    count = 0
    for o in range(0, len(data) - 7, 4):
        i = w(o)
        if i & 0xFFEF0FFF != 0xE3A00F59:
            continue
        rx = (i >> 12) & 15
        for k in range(1, 6):
            j = w(o + 4 * k)
            ldr = j & 0xFFF00FFF == 0xE5900000 and (j >> 16) & 15 == rx
            ldm = j & 0xFFFF0000 == 0xE8900000 | rx << 16 and bin(j & 0xFFFF).count("1") == 1
            if ldr or ldm:
                ry = (j >> 12) & 15 if ldr else (j & 0xFFFF).bit_length() - 1
                struct.pack_into("<I", data, o, 0xE3A00000 | rx << 12 | mov_top)
                struct.pack_into("<I", data, o + 4 * k, 0xE2400000 | rx << 16 | ry << 12 | sub_size)
                count += 1
                break
            if rx in ((j >> 16) & 15, j & 15, (j >> 12) & 15, (j >> 8) & 15) or (j >> 25) & 7 == 5:
                sys.exit(f"read of &164 at offset {o:#x} is not a plain load")
        else:
            sys.exit(f"read of &164 at offset {o:#x} has no load after it")
    return bytes(data), count


def move_words(data, lo, hi, delta):
    """Add delta to every aligned word in [lo, hi): fixed screen addresses that a
    game keeps as literals. The range has to be narrow enough to hit only those."""
    data = bytearray(data)
    count = 0
    for o in range(0, len(data) - 3, 4):
        v = struct.unpack_from("<I", data, o)[0]
        if lo <= v < hi:
            struct.pack_into("<I", data, o, (v + delta) & 0xFFFFFFFF)
            count += 1
    return bytes(data), count


def rpc_patch(app):
    """Changes an Archimedes app needs to run on 3.71, from its app.json."""
    rpc = app.get("rpc", {})
    if "move_words" in rpc:
        lo, hi, delta = (int(v, 16) for v in rpc["move_words"])
        for entry in app["files"]:
            if entry["name"] == app["code"]["file"]:
                entry["data"], count = move_words(entry["data"], lo, hi, delta)
                print(f"{app['name']}: {count} screen addresses moved for 3.71")
    if "screen_base" in rpc:
        top, size = (int(v, 16) for v in rpc["screen_base"])
        for entry in app["files"]:
            if entry["name"] == app["code"]["file"]:
                entry["data"], count = patch_screen_base(entry["data"], top, size)
                print(f"{app['name']}: {count} reads of the screen base patched for 3.71")


def main():
    global MODULE_AT, ROM_END
    rom_dir, out = sys.argv[1], Path(sys.argv[2])
    apps = load_apps(ROOT / "build" / "upstream")
    if "--machine=rpc" in sys.argv[3:]:
        global WAKE_PRINTERS
        MODULE_AT, ROM_END, WAKE_PRINTERS = RPC_MODULE_AT, RPC_ROM_END, True
        # Games go in only with the changes a Risc PC needs ("rpc" in app.json)
        apps = [app for app in apps if "code" not in app or "rpc" in app]
        for app in apps:
            rpc_patch(app)
        modes = (ROOT / "assets" / "modes37.mdf").read_bytes()
        apps.append({"name": "", "files": [{"name": "", "path": MODEFILE_PATH, "type": "fff", "data": modes}]})
    pack = build_pack(apps)
    patched = patch_rom(load_rom(rom_dir))
    out.mkdir(exist_ok=True)
    (out / "rom.bin").write_bytes(patched + pack + bytes(-len(pack) & (PAGE - 1)))
    print(f"{len([a for a in apps if a['name']])} bundled apps, pack {len(pack)} bytes")


if __name__ == "__main__":
    main()
