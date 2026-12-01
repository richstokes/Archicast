# Architecture

## Problem Statement

Dream-TOS could compile EmuTOS because it is C. RISC OS 3.11 only exists as 2MB of 26-bit ARM code, and the goal is a native port with no emulator or JIT.

11/1 update: that still holds for RISC OS and bundled apps, and there is still no JIT. Legacy software from disc is the one exception, and it runs through an ARM interpreter. See [Code that runs from RAM](#code-that-runs-from-ram).

## Proposal

1. `tools/romscan.py` maps the ROM (kernel plus 88 modules) and finds code
2. `tools/armxlat.py` turns every reachable ARM instruction into C. Blocks are functions joined by `musttail` calls, so ARM calls never use the host stack
3. `src/mach.c` is the machine layer: PSR and register banks, page tables, and native drivers behind the old MEMC, IOC, VIDC, keyboard and CMOS register addresses
4. `src/dc/main.c` is KOS video and Maple input. `src/host/main.c` is a Mac harness that runs the same generated C with deterministic time

## How code gets found

Boot traces come from a dev-only hook in Arculator (`ARC_PCMAP`). Static discovery adds module entry points, command tables, ADR targets, jump tables, stored ROM addresses and `lr`-saving prologues. Network and printer modules are skipped unless a trace proves they run.

A jump to code that was not recompiled stops the harness with its address. `tools/converge.sh` turns those stops into `trace/seeds.txt` and `trace/ramwords.txt`. Builds with the interpreter fall back to it instead, which is the Dreamcast default. With `INTERP=` the console raises a prefetch abort, so RISC OS reports an error and only the task dies.

## Code that runs from RAM

RISC OS copies and generates a little code at runtime (the IRQ head, SWI stubs, sound voices, BASIC's `SYS`, SharedCLibrary branch tables).

`src/interp.c` runs all of it, apart from recompiled apps. It fetches, decodes and executes one ARM instruction at a time, and shares machine state with recompiled code, so SWIs from a game land in the native ROM. It also catches ROM paths the static scan missed. The Dreamcast build carries it by default, and it's why unmodified Archimedes binaries run from disc.

**This is an emulated ARM CPU, so to be plain about it:** anything without a recompiled block runs this way. It's slow, as every instruction is decoded each time it runs. Nothing is generated at runtime, so it's not a JIT. RISC OS and bundled apps stay native.

11/3 update, speed on the console. `HW_PERF=<event>` builds count SH-4 cycles spent in the interpreter, plus one performance counter event, and report them per ARM instruction in the heartbeat (0x24 is I-cache stall cycles, 0x25 D-cache).

- The old switch took ~125 cycles per ARM instruction on Star Fighter 3000's title, ~1.25 ARM MIPS, so the game drew ~3.6 frames/s
- A rewrite with a case per opcode cut the SH-4 instructions a lot and gained nothing: at ~23KB of code, I-cache stalls went from ~3 to ~25 cycles per instruction. The 8KB I-cache is what matters here
- The version in tree dispatches on bits 27-20 through a table of label offsets (GCC's labels as values, as CPython and Lua's interpreters do), then data processing jumps through a second table by opcode. It shares operand and tail code, ~7KB. ~90-100 cycles per instruction on the same title, so ~25-30% faster. D-cache stalls are only ~4 cycles, so what's left is the SH-4 pipeline running decode code
- Lemmings needs far less: it ran 57 game seconds in 60 real ones before any of this, so its problems were display and sound, below
- Star Fighter's WFE splash sits for ~45-50s on the console with every version, and ~55s on the harness, where the interpreter is mostly idle. So that wait is the game's, not ours. A key or a click doesn't skip it

The next real step would be predecoding instructions so the hot loop does less work, which I'd guess is another 1.5x. Not tried yet. Every change here is checked against all replays through `archicast-interp` and `archicast-interpall`, whose screen sums must come out bit for bit the same, as the decode semantics and poll timing don't change.

The replays rarely reach odd corners like RSC, RRX without S, shifts by 32 or more, `LDM ^` or the pipeline quirk, so `make interp-test` (`tests/interp_test.c`) runs 306 cases on the host: ~50 hand-worked instructions, plus every condition code against every combination of flags. It includes `interp.c` directly with stub page tables and PSR writes. The original interpreter passes it too, and so that it doesn't just agree with itself, a dozen deliberately broken copies (a wrong carry, a lost writeback, RRX without the old carry) were each caught. `ship.sh` runs it.

Without the interpreter (`INTERP=`, or the default harness), each known instruction word gets one precompiled routine that takes its PC as an argument, looked up by word. SWI words, branch words and the `LDMIA r12!,{list}` that C apps build on the stack for SWI veneers share a routine each, since those read the word for their number, offset or register list. Unknown words do not run there, so new ARM binaries cannot either.

## Disc streaming

The disc holds `rom.bin` and `ov_N.bin`. Under dcload the console reads the same files over `/pc`.

- ROM data: hot pages load into RAM at boot; 12 cold pages stream through an 8-slot cache, using the page tables. Fewer are cold than you'd hope. The kernel walks module headers on every service call and ResourceFS scans Messages and ROMFonts. Those cold pages also go hot once `!Draw` runs (28k disc reads with 3 slots, 21 with 8), so only ~130KB leaves RAM
- Code: blocks outside the boot trace in `!Draw`, `!Paint` and a misc group (printer dumpers, network, DOSFS) become overlay units linked to one fixed region. A dispatch miss loads the unit. Blocks keep no native stack, so swapping at any dispatch is safe. Boot never loads code from disc
- SharedCLibrary, BASIC and FileCore stay resident on purpose, as every app uses them and paging them would mean a seek per task switch

Console check (10/31): the `tests/draw.replay` drawing session matched the harness at both checkpoints, with its two key events removed on both sides because hardware replays do not support keys yet.


Net saving is ~0.9MB. Running `!Draw` and `!Paint` together will reload a unit each time focus moves between them, ~1s each: untested and it will be ugly.

Machine state lives in r14 on SH-4 (`-ffixed-r14` is required, or GCC borrows the register) which saves ~0.5MB and gained ~14% idle throughput on the console.

## Bundled apps

A dropped ARM binary runs through the interpreter, which is far slower than native code, so a bundled app is recompiled like the ROM. `apps/` has one folder per app and [apps/README.md](../apps/README.md) covers the manifest. There are two parts, and neither loads at boot:

- Files: `tools/mkapps.py` appends a ResourceFS pack to `rom.bin`, mapped at `0x3C00000` through the cold page cache. A small `DreamApps` module, added to the ROM's module chain, registers it, so the app appears under `Apps` like any other. Every ResourceFS lookup walks every file header, so the pack keeps headers in its first page and files only cost a disc read when opened. Boot reads that one page
- Code: each app is an overlay unit. It runs at its load address, which other tasks share, so a unit only starts from its entry point with the right instruction there, and entries from outside are checked against the instruction they were compiled from

Decision: extend the Apps folder, not a new filing system. A virtual drive would need a FileSwitch filing system plus a Filer icon, and it would get us nothing until a game needs more than 2MB of files, the size of the pack window. Down the road a real drive is the way to go for that, and for the game's own save files.

App units are small enough to spend code on speed. Each is one file at `-O2`, memory access and `LDM`/`STM` are inline, and returns go through a direct map. On the console that took Lander's heavy scene from 25 to ~48 frames/s, worst case 17 to 40, for 47KB to 93KB of unit, which only exists in memory while the app runs.

Apps can be far bigger than Lander. Tertis has ~20k instructions, or ~840KB of unit against the 1.1MB region, and code from `ADD`/`SUB` address pairs and `STMFD ...,lr` prologues is walked as well. Everything translated flow dispatches to has to be an entry too, as one failed lookup marks the app as stopped.

Lander's physics run per frame, with only the vsync wait to limit them, so that speed made it far too fast. `code.frame_us` sets the app's vertical sync period, without touching OS timers. Lander uses 25Hz. An 8MHz ARM2 would manage ~15 frames/s going by ~150-290K ARM instructions a frame at ~4 MIPS, which is an estimate and not a measurement on real Acorn hardware, so it's probably still a bit quicker than the original. Open question: does it feel right on a pad?

BASIC apps skip all of that. `!Logo` is tokenised BASIC in the pack, run by the ROM's BASIC, so it has no unit and no `code` block. The cost is speed: it's an interpreter in an interpreter. The Tree demo took ~15-20s in Flycast, which is not a hardware timing. New BASIC statements can still reach ROM code that was never recompiled, so `tools/converge.sh` applies to BASIC apps as well.

The Logo canvas is a mode 27 sprite plotted into a window with no background. With a white background the Wimp clears the canvas before each plot, which flickered badly while a program ran. A running program polls the Wimp every 4cs from inside the interpreter, so the desktop and the Stop button stay live.

Flycast check (10/31): launched Logo and picked Tree from the menu from a disc image, matching the harness at all four checkpoints, and a full framebuffer dump looks right. One earlier dump showed the turtle still on screen after `HT` with matching checksums. Two more runs were clean and both buffers matched guest memory, so no idea why, but keep an eye on it. Not run on a real console yet, and typing has only run on the harness, which sometimes drops a key around the 15th character of a `type` line since the rebase. Cause unknown.

### Ctrl+Break (11/3)

Ctrl+Break is a soft reset on 3.11. RAM, the RMA and system variables all survive, module init doesn't run again, and modules only get Service_Reset to tidy up. The Wimp frees its tasks there, so nothing comes back on its own. **Anything that remembers "I'm running" outside the Wimp has to be cleared on Service_Reset**, or the app refuses to start again afterwards.

That bit `!Find`, whose `Find$Running` variable outlived the reset ("Find is already on the icon bar"), and Dreambox, whose native task handle did. Going by the code, starting Dreambox again would only open the drive and leave no icon. `DreamApps` now answers Service_Reset with `DreamNet_Reset`, which clears both, and Find's flag lives in `src/net.c` (`DN_FIND_RUNNING`).

The harness can't reproduce apps coming back by themselves after Ctrl+Break. 120 resets spread over 4.4s with five apps running, a second Ctrl+Break at 120 points through the reboot, one mid Lander, and the interpreter build all came back to the clean desktop. Open question: what was running when it happened on the console?

11/4 update: that was only ever a soft reset because of us. The kernel decides hard or soft after the reset, from the keys a freshly reset keyboard reports as still held, and ours forgot them, so it never saw Ctrl. `src/mach.c` now tracks the keys the kernel has seen go down and sends them again after the keyboard's HRST, as the real one does. Ctrl+Break (and Ctrl+Shift+Break) are now hard resets: system variables go, the RMA is rebuilt and modules start again, with the RISC OS 3 banner. Plain Break is Escape, as configured. The Service_Reset handling above still matters for a soft reset, which `*FX 247` can bring back.

It mattered for games off the archive. As a soft reset, Ctrl+Break kept whatever a game had hooked in. BIA Tetris inserts a module that stays in app space (`OS_Module 10`), so the next program loaded over it and the next service call jumped into garbage (`jump to unmapped pc=302FC6C` on the harness, BIA then Pac-Mania). Cannon Fodder points SoundDMA's channel handler at its own player in app space, so its music played on at the desktop. That is the likely source of the console's "undefined instruction" and "abort on data transfer" errors in Invasion, BIA, Pac-Mania and BlackZone: each launches cleanly on the harness and BIA ran ~3 minutes on the console from a fresh boot.

## Storage

`src/fdc.c` is a native driver behind the WD1772 registers, so RISC OS's own ADFS and FileCore run unchanged, including their FIQ byte transfers. The disc (`assets/adfs.adf.gz`) is an 800KB ADFS E image that RISC OS formatted itself on the harness via `tests/format.replay`. It loads into RAM at boot, so writes work but vanish at power off. Only 9 of its 800 sectors hold real data, so blank ones just record their fill byte and get memory when first written. That saves ~790KB.

Things that bit us, for whoever touches this next:

- IOC control bit 2 set means a disc is present
- Sector IDs have to arrive at about 40ms each. ADFS collects a track's IDs into a 512-byte stack buffer until a timer says one revolution passed, so answering instantly overruns the buffer and smashes the stack
- ADFS copies a different FIQ routine to the vector page per operation, and runs one from the SVC stack. Those words are in `trace/ramwords.txt`

Harness: `DREAM_ADF` loads an image (a missing file means blank), `DREAM_ADF_OUT` saves it on exit, and the replay verb `type` drives the keyboard.

Console check (10/31): opened `:0` in the Filer with the checksum matching the harness. Reading from a physical disc or GDEMU is untested, and writing has only run on the harness.

## Display

`assets/cmos.bin` sets MonitorType 3 (VGA), WimpMode 27 and clears the auto mode bit (logical `0xC3` bit 4), so the desktop boots at 640x480 and draws to the Dreamcast framebuffer 1:1. Hand patched and checksummed, as `*Configure` isn't in the recompiled code.

It also sets WimpFlags to 15 (physical byte `0x15`). The usual 111 lets a window be dragged fully off the bottom, where neither the pointer nor a click on its icon can get it back.

Colours follow Arculator's default Acorn black level, `(n-3)*255/12` per 4-bit VIDC level, so levels 0-3 are all black. A straight 4-bit expansion looks washed out next to a real machine.

There's no boot disc, so nothing runs !Scrap. `DreamApps` sets `Wimp$ScrapDir` and `Wimp$Scrap` at init instead, as the C library, Draw, Edit and Paint all expect them. They name the drive, `ADFS::4.$` with a card and `ADFS::0.$` without, with the file as `Scrap`. Plain `ADFS:$` follows the CSD, and plenty of old `!Run` files do `Dir <Obey$Dir>`, so after running something off the archive Edit's scrap save hit the read-only disc as `Disc error 20`. `src/net.c` writes the two commands into the end of the BoxInit workspace, as the ROM gap had no room for both pairs of strings. With a card the default drive also becomes `:4`, as the floppy isn't there. Scrap files land in the root of the disc, which is a bit untidy but needs no directory to exist. `tests/scrap-csd.replay` checks it, with `DREAM_HD` and `DREAM_HD_RO` set. The harness can save CMOS with `DREAM_CMOS_OUT`.

A framebuffer dump in Flycast (`HW_DUMP=1`) shows the desktop sharp at full size with the right colours.

The old mode 12 screen was only 256 lines, so this nearly doubles the lines summed per frame. Present stays ~4% of the frame budget in Flycast. It costs ~70KB of guest RAM for the bigger screen.

Things to watch out for:

- Windows sit ~16 pointer units lower than they did in mode 12, while the icon bar stays anchored to the bottom. The replays were moved to match
- On a TV cable KOS outputs 640x480 interlaced, so 1 pixel lines will flicker, where the line doubled 256 line modes did not. VGA is fine. Untested on a real TV, and if it's bad the answer is probably to pick mode 12 at boot by cable type
- VSync stays at 50Hz, though real mode 27 is 60Hz. Nothing seems to care

### Palette splits on a console (11/3)

Lemmings sets the playfield palette in its frame interrupt and switches to the panel's at line 178, from a 15ms timer it starts there. On the console the panel flashed and the whole screen would take the wrong colours, for reasons the harness can't show, since presenting takes no time there:

- `present()` runs inside the frame tick and took several ms, up to ~40ms per frame in Lemmings. The timers were then stepped through all of it, so the timer the frame interrupt had just started ran out early and the split landed anywhere from line 1 to 240
- A present longer than a frame brought the next frame interrupt due at once, so it arrived together with the timer's and one palette won for the whole screen
- Every moved split repainted those lines, so the presenter took ~50% of the CPU, which made it all worse

Now the machine stands still while the platform presents. `plat_frame()` returns how long it took, timers 1-3 skip it, the frame starts once it's done, and the next frame interrupt waits, if it has to, for one display period (~16.4ms). A 50Hz game only slows when a present overruns flyback (3.6ms), and Lander's 40ms frame only past ~23ms. Timer 0 keeps counting, as it's the OS clock and stopping it would make the time of day drift, and sound stays on real time.

Lander still holds 25 frames/s on the console with this (119-125 game frames per 5s).

Console results, Lemmings level 1, per 5s: splits went from ~240 frames at random lines to ~235 starting at line 178 (harness: 178), presenting from ~2.5s to ~0.45s, and game frames from 61 to 80. Some frames still split late, up to ~line 200-235, as a timer that runs out between two polls is only seen at the second, and a slow guest can be inside another interrupt handler by then. Two attempts at timing the write from when the interrupt was raised cut that to ~200-220, but were dropped: the gain was small for the bookkeeping, and the one using the exact expiry time hung at boot 3 times in 3 on the console, in the race below.

Of note:

- The vertical sync rate drops while presenting is slow. Games tied to it run slower, rather than glitching
- The presenter now widens 4bpp lines with a 256-entry table per byte, which is what Lemmings mostly needs

## Sound

The ROM's own SoundDMA, SoundChannels and voice modules run unchanged. A native driver in `src/mach.c` sits behind the MEMC sound registers: at each buffer swap it converts VIDC's log samples to 16-bit stereo using the stereo image registers and hands them to `plat_sound`. Several channels fold into one output frame, so 8 channels at a 6us period still output at 20.8kHz.

On the Dreamcast, a ring feeds a KOS `snd_stream` from its own thread, so sound keeps going while the machine blocks on disc, and a short gap holds the last frame instead of clicking. Latency is ~100-150ms. That thread runs inside KOS, where r14 is not the machine state, so it must never touch `C`.

Mid-buffer changes are not modelled, as buffers go out whole, and the VIDC clock is assumed to be 24MHz. SoundDMA's 48us period gives the right pitch in mode 27 regardless.

Harness: `DREAM_WAV` records output. `tests/sound.replay` plays middle C from BASIC and `tools/soundcheck.py` checks its pitch (258Hz measured, by counting zero crossings). Lander has no Sound SWIs at all, so it's silent, as it should be.

Console check (10/31, Flycast only): checkpoints matched the harness, and over 60s the ring stayed in step at 20.8kHz with no gaps after start up. Nobody has listened to it yet.

## SD hard disc

`src/ide.c` is a native ATA drive at the IDE registers ROM ADFS already drives (`0x30107C0`, IOC IRQB bit 3). Sectors map 1:1 onto SD blocks, read with KOS's `sd_read_blocks`. At boot, a detected card sets `IDEDiscs` in CMOS (top bits of byte 0x87, checksum at 0x3F) and the floppy image is not loaded.

ROM patch: ADFS only starts IDE on IOEB machines or if a podule claims it, and reporting IOEB would move the floppy to the 82C711 path. So `tools/armxlat.py` NOPs that one branch at recompile time, and checks the old word first.

`src/hdformat.c` writes the disc, as HForm is not in ROM: 120 zones, 1K map units, ~476MB. Map and directory checksums were checked against a disc RISC OS formatted itself. `*verify 4` passes, on the harness and on a real 4GB card.

Things that bit us:

- ADFS reads sector 1 by polling with nIEN set, then re-enables interrupts and waits. The drive has to latch an interrupt raised while masked, or the transfer hangs
- A read failure must never count as "unformatted". `hd_is_formatted()` returns -1 for that, and only a readable, wrong boot block offers to format

Console results (10/31): real card formatted, written, power cycled and read back, with `Work` still there and every checkpoint matching the harness. Boot block detection was stable over 4 more power cycles.

On the final merged build (sound, 640x480) the card test passed by eye from a console screen dump: `Work` persisted, spool wrote, `Verified OK`. Its checksum differed from the harness only because one scripted space was dropped (`*cdiradfs::4...`). That may be a real keyboard timing issue while the disc is busy, so check it if typing ever loses characters.

Unresolved: during bring-up the second boot looked freshly formatted, which suggests the first check said "not formatted" on a card that had just been formatted. That build could format unattended. I never found out why and it has not recurred, but treat it as open while the card holds anything you care about.

Not tested: the format prompt on a real controller or keyboard (hardware tests use `HW_AUTOFORMAT`), SD speed under load, and pulling the card out while running.

## Software archive

A second IDE drive carries Archimedes software as a read-only ADFS hard disc, `archive.hd` on the CD. `src/ide.c` now models master and slave: the SD card is the master when there is one and the archive the slave, otherwise the archive is the master on its own, and `IDEDiscs` in CMOS is set to however many are there. Writes to the archive fail with an abort error. On the Dreamcast, reads go through a 32KB chunk cache in `src/dc/main.c`, since ADFS asks for a sector at a time and the GD-ROM is slow to seek. The harness takes the image as `DREAM_HD_RO`.

`tools/archive-hd.py` builds the image from the TOSEC 2012 set plus `SOURCES`, five collections on archive.org in all, which between them hold ~1300 disc images and ~260 distinct titles. It downloads each file once into `/tmp/archimedes-archive`, reads the floppies with `tools/adfs.py` and lays them out under `Apps`, `Games`, `Demos` and `Compilatns`, one folder per title, split alphabetically past 77 entries. Multi-disk titles merge into one folder and a `ReadMe` in the root maps folders back to archive names.

Duplicates go in two passes, sound dumps first so a damaged copy only survives when nothing better exists. Same normalised title and disk number drops ~930 images. The rest are compared by SHA-1 of their files: 90% of a disk's bytes already on the image drops it, as does 50% when the title is also close (`Air Supremecy`, `Air Supremacy`) and carries the same numbers, since sequels reuse their predecessor's files. That catches ~85 more. Run the tool and read its stderr to see each decision.

A `!Sprites` of type FF9 that isn't sprite data gets a `Bad sprite file` box from the Filer every time the folder around it opens, so `prune_broken` deals with those before any of this. A blank one (Simon's `!Update`, a lost sector) becomes a valid file with no sprites, as its `!Boot` loads it by name. Anything else means the directory points at other files' bytes, and the app goes: the end of the Application Suite's disk 2 is mangled in every dump, which costs us `!Puzzle`, `!TinyDirs` and `!Usage`. Packed titles keep theirs under other types and are left alone.

The interpreter models one piece of the ARM pipeline for this software: a word store over the next instruction leaves the old instruction to run, which Elite's decrypter depends on.

Floppy software often names its own disc (`adfs::0.!Sp_Spell`), which fails from a hard disc. `relocate` rewrites those paths to the title's folder in Obey, Exec and BASIC files, ~90 of them, but only when the next name in the path exists there. Paths in compiled code can't change length so they stay, and Chocks Away still says `Drive empty`. A bare floppy root (`Set Floppy$Dir adfs::0.$`, `*Dir :0.$`) always becomes the title's folder, since that holds every disk. Cannon Fodder looks for `<Floppy$Dir>.Disk2.2/DSK` and loads missions from there, so with the floppy path its `Disk2` and `Disk3` beside `!Cannon` were never found. Heimdall, both Speedballs, Casino, Hoverbod, Missile Control and Minerva's accounts get the same treatment. Drive numbers other than 0 are left alone, as `RawInst` only mentions `adfs::4.$` as an example.

No boot disc means no `!System` either, and some apps refuse to start without `System$Path` (StartWrite's "System resources cannot be found"). `shared_system` builds `$.!System.Modules` from the titles' own `!System` folders, the newest copy of each module by its help string, 15 in all. ROM 3.11 already has newer CLib, FPEmulator and Colours, so what it adds is the rest: Basic64, ABCLib, IRQUtils, WimpUtils and so on. DreamApps sets `System$Path` to it at boot when the archive is there.

`!Find` searches a ~240KB `Index` file in the root of the disc, which `write_index` builds: every folder, then a line per title, app and file, ~11,600 in all, with files pointing at a folder number to save ~700KB. Scanning that in BASIC would take seconds, so `DN_FIND` does it natively and the app is only the windows. `DN_FIND_DRIVE` says which drive is the archive, as it's the one that can't be written, and asking for a disc by name that isn't there would prompt for it. SD and floppy have no index, so those are walked a folder per poll.

Most of the No-Intro set and some of TOSEC are JFD, a track dump that keeps copy protection. `read_jfd` takes the standard sectors by id and records which are missing, and a file on a missing sector counts as damage. Gods came through that way and runs, but anything that checks its protection at runtime will fail, as `fdc.c` has no protected tracks to show it.

Some later releases come as a zip on the floppy for SparkFS or SparkPlug to open, R-Comp's Risc PC Gods for one, and the archive has neither. `unzip_riscos` unpacks any zip whose files all carry the Acorn extra field (load, exec and attributes) into a folder named after it, and drops the zip. 10 of them on the current image; a zip packed with a method Python's zipfile lacks is left as it is.

`tools/adfs.py` writes the same new-map layout as `hdformat.c`, with the files in place. Things FileCore insists on, each found the hard way with `*CheckMap`:

- With map units smaller than a sector, every fragment has to start and end on a sector boundary, or directories read back broken
- Every zone needs a free fragment; a full zone makes the disc "not understood"
- Small objects may only share a fragment with their siblings. `*CheckMap` frees a whole fragment once no sibling shares it, then spins forever looking for it when the next directory's file turns up. So the builder bins small files by parent directory
- Reading floppies: free fragments' id fields are links, not ids, and object 2 starts at the map zone, as on an F disc the boot block is part of it too
- An empty file has disc address 1 (id 0) and no fragment

`*CheckMap 4` reports `Map good` on a 40-title disc. It has not finished on a full disc, since it rescans the whole map for each object, and an earlier 136-title disc was still walking the tree after 15 minutes.

## Clock

The desktop used to boot on 09 Nov 1992, the time the clock chip in `assets/cmos.bin` was stopped at. The chip is a PCF8583 on the IIC lines: registers 0x00-0x0F are its clock, the rest is the CMOS RAM, and `src/mach.c` modelled all 256 bytes as plain RAM.

Traced on the harness, the 3.11 kernel reads the clock once per reset, ~18.5s in: register 5 for its two year bits, checked against the year it keeps itself in CMOS bytes &80-&81 (physical 0xC0-0xC1, year in century then century, in binary, inside the checksum), then registers 1-6 in one go. It never reads them again, not even for `*Time`, and counts on from there off timer 0. So the registers are now worked out from the platform's clock as each read starts, in BCD, and the CMOS year is set at init with the checksum fixed up. A snapshot at init would not do: the boot read comes ~18s in, and Ctrl+Break reads the chip again.

On the Dreamcast that clock is KOS's `rtc_unix_secs()`, the AICA's 32-bit count from 1950 (so it runs out in 2086) that the BIOS menu sets. It's local time with no zone, and the CMOS has DST off and the UK territory, so RISC OS shows exactly what the BIOS says. Flycast seeds it from the Mac's clock. The harness returns a fixed 09 Nov 1992 14:16:19 so replays stay deterministic, or `DREAM_RTC=<unix seconds>` for another. `tests/clock.replay` checks `*Time` on the F12 line.

Setting the time works the other way too. OS_Word 15 writes the CMOS year first, then registers 1-4 and 5-6 as two bursts, and a date alone only the last two. So the first write of a burst into the time registers fills the rest from the live clock, each stop condition restarts the clock from the registers and the CMOS year, and a burst into the time registers also goes to the platform (`rtc_set_unix_secs()` on the console, a line on the harness). A year written on its own only moves the clock here, as the kernel rewrites it itself when the chip's two bits have passed it. Checked with `SYS "OS_Word",15` from BASIC for reasons 8, 15 and 24, with 1992 and 2026 dates: `*Time` and the harness's `rtc set to` both came out exact.

Of note is that BASIC 1.05's `TIME$=` quietly did nothing with a 2026 date or a time on its own, and turned `08:00:00` into `08:00:08`, while the same strings through OS_Word 15 were right. Not chased: it may be BASIC's own parsing. `I2C_TRACE` on `src/mach.c` logs every transaction on the lines.

Flycast check (11/4): the CDI booted and logged `clock 2026-11-04 18:20:26`, the Mac's local time.

Console check (11/4), `tests/clock-hw.replay` under dcload: `*Time` after boot, after a Ctrl+Break, after the time was read and written back from BASIC on one line, and after another Ctrl+Break. The console's clock reads 17 Nov, ~13 days and 3h ahead of the Mac, and RISC OS showed that. The first run also found RISC OS's clock falling behind the console's, ~4s by the first `*Time` and ~10s by the last, and the write-back then put the lag into the console's clock (by ~7s, on a clock that was already 13 days out).

The lag was timer 0, which `step_timer` let drop every whole period a step went past, as one step raises one interrupt. Timer 0 is the kernel's 100Hz clock, and a step covers many periods whenever a poll is late: a ROM page or disc read over dcload, a heartbeat line, a long present. With 25ms presents on the harness the kernel saw ~518 ticks per 10s instead of ~1008, so the clock ran at half speed. That predates this work and went unnoticed while the clock started in 1992. Those periods are now owed and handed over one per poll, ~990 per 10s with the same presents. Only periods of 1ms or more count, as the kernel also runs timer 0 at ~5us to time a loop before reading the chip, and the debt is forgotten when the kernel reads the clock chip. The harness never owes any at its 40us polls, so no replay moved.

Second console run with the fix, `*Time` against the console's clock printed at each checkpoint:

| Checkpoint | `*Time` | Console clock at the screenshot |
| --- | --- | --- |
| After boot | 22:05:11 | 22:05:14 |
| After Ctrl+Break | 22:06:21 | 22:06:24 |
| After the write-back | 22:07:00 | 22:07:04 |
| After Ctrl+Break | 22:08:15 | 22:08:17 |

The gap is how long the screenshot comes after Return, and it no longer grows. The write-back set 22:06:55, the console's own time at that moment, and KOS read it back. Nobody has looked at `!Alarm` on a console, or at how far the clock gets behind over a long session with lots of loading.

### NetTime (11/4)

`!NetTime` sets the clock from a time server, and the console's clock with it. It's BASIC on the socket SWIs: one 48 byte NTP request to port 123, then OS_Word 15 with the server's transmit time plus half the round trip, which the clock chip model above passes to `rtc_set_unix_secs()`. NTP gives UTC and the Dreamcast keeps local time, so it takes a UTC offset (`-8`, `+5:30`) and a Summer time option that adds an hour, rather than carrying DST rules. Save keeps the server and offset in `DRISCTIM` on a VMU through +38 and +39, like NetPrint's settings. Default server is `pool.ntp.org`.

- OS_Word 14 reason 3 gives centiseconds from 1900 in five bytes, more than a BASIC real holds exactly, so the app takes 1970 off in two parts before converting. NTP seconds wrap in 2036 and the app counts era 1 from there; the console's own clock lasts to 2086
- Of note is that a late DNS reply can land on the NTP socket. KOS gave the app's UDP socket the local port its resolver had just used, and in Flycast the first packet back was the answer for `pool.ntp.org`, from port 53. The app only takes a packet from the server's address and port 123
- A server name like `-8` resolves as an address in KOS, so a typo there ends in "No answer" rather than "Could not find"

`tests/nettime.replay` runs against `tests/ntpserver.py`, which always answers 18:00:00 UTC on 4 Nov 2026. With `-8` the clock goes to 10:00:00 and `*Time` reads 10:00:11 nine seconds later, the same on three runs. +5:30 with Summer time gave Thu 5 Nov 00:30:00, across midnight. No answer, an unknown name and the network not being up each say so in the window. It isn't in `tests/expected.txt` as it needs the server:

```bash
python3 tests/ntpserver.py 8123 1793815200 &
DREAM_NTP=127.0.0.1:8123 DREAM_REPLAY=tests/nettime.replay ./build/archicast-host build/rom.bin assets/cmos.bin 106 build/shot.ppm
```

Flycast (11/4), real `pool.ntp.org` over the emulated BBA with `-8` (`tests/nettime-hw.replay`): "The clock was already right, now Wed,04 Nov 2026.19:24:30", as Flycast seeds the console clock from the Mac's local time.

Console (11/4), real BBA under dcload, same replay: "Was 13 days 3:16:26 fast, now Wed,04 Nov 2026.19:42:46", and the console's clock read 19:43:07 at the last checkpoint against 19:43:08 on the Mac. So the console now keeps Pacific time. OS_Word 15's time and date bursts each reach `rtc_set_unix_secs()`, so for a few ms in between the console holds the new time on the old date. The first attempt printed nothing for 300s; another session was on the console around then, and the gate only knows `dc-hw.sh run`, `power` and `reset` and `dc-tool-ip`. The retry waited for a Dreamkarts benchmark and went through. Save has only run on the harness, so `DRISCTIM` on a real VMU is untested.

## Network

RISC OS 3.11 has no TCP/IP in ROM, and Acorn's Internet module was a disc-based ARM binary. So the stack is native (KOS) and the guest reaches it through DreamNet SWIs at `&CDC00`, a chunk from the range RISC OS leaves to users. `src/net.c` catches them in `swi_insn` before the kernel sees them. Results come back in r0 as a value or -errno, and there's no V-set error path, as nothing guest-side owns memory for an error block. We skipped Acorn's `Socket_*` numbers since no existing binary could call them anyway.

| SWI | Name | Registers |
|---|---|---|
| +0 | Status | r0 -> 80 byte block: state, link, ip, mask, gateway, dns, mac, device, text |
| +1 | Connect | r0 -> 80 byte config |
| +2 | Disconnect | |
| +3 | Ping | r0 = ip, r1 = seq |
| +4 | PingResult | r0 = seq; out r0 = 1 if answered, r1 = us, r2 = ttl |
| +5 | Resolve | r0 -> name |
| +6 | ResolveResult | out r0 = 1 ok, 0 waiting, -1 failed; r1 = ip |
| +7 | GetConfig | r0 -> 80 byte block |
| +8 | SaveConfig | r0 -> config, written to a VMU |
| +9 to +16 | SockOpen, Bind, Connect, Send, Recv, SendTo, RecvFrom, Close | non-blocking; -35 means try again |
| +25 | PrintDump | the dumper veneer, see Printing; out r0 = 0 ok, 1 call again, 2 failed |
| +26 to +28 | PrintGetConfig, PrintSetConfig, PrintSaveConfig | r0 -> 64 byte block: paper, host |
| +29 | PrintStatus | r0 -> 60 byte block: state, pages, bytes, text |
| +30 to +32 | Find, FindLine, FindDrive | !Find's index search, see Software archive |
| +33 | BoxFS | the Dreambox veneers, see Dreambox; out r12 = 0 done, 1 call again, 2 error in r0 |
| +34 | BoxInit | r2 -> 512 bytes of RMA for error blocks and the icon bar task |
| +35 | BoxTask | the icon bar task's next step: in r10 = the SWI just made (-1 on start), out r10 = the next one, r0-r7 its registers |
| +36, +37 | Reset, FindRunning | DreamApps on Service_Reset; !Find's claim on running |
| +38, +39 | TimeGetConfig, TimeSaveConfig | r0 -> 64 byte block: UTC offset in minutes, summer time, server; save writes a VMU |

Addresses are one word, most significant byte first. Blocks are laid out in `src/net.h`.

The abstraction is a table of links in `src/dc/net.c`. KOS's `netif_t` already hides the BBA, LAN Adapter and W5500, and PPP registers as a netif too, so a link only says how to bring itself up:

- Auto tries BBA then LAN, with DHCP, from power on. No setup needed. `!Ping` defaults to the gateway it got
- Modem dials, then runs PPP (`libppp`). A DreamPi is just a PPP peer, so `111-1111`, `dream`, `dreamcast` work OOTB. Never automatic, as it ties up a phone line. Pick it in `!NetSetup` and Save
- W5500 has to be picked by name. Its probe flips SCIF into SPI, which would upset a serial console, and it refuses outright if an SD card holds the port. One serial port, so it's W5500 or SD hard disc, not both

Things that bit us, for whoever touches this next:

- Everything blocking runs on one worker thread, which must never touch `C`: r14 only holds machine state on the main thread. `src/net.h` stays free of `cpu.h` for that reason
- `net_init` waits up to 10s for link, so it can't run at boot on the main thread. The exception is dcload-ip, where KOS has to take the BBA over before anything uses it. `arch_init_net_dcload_ip` then carries dcload's traffic, and `/pc` keeps working
- KOS's dialler stops at any character with no tone, so dashes are stripped
- Never print on the receive path, including the ICMP echo callback. Under dcload a `printf` travels through that same path and waits for itself, which froze the whole console at the first ping reply
- BASIC 1.05 only tokenises text from `*BASIC -load`, and prints "Program renumbered" over the desktop while it does. `tools/basic.py` tokenises at build time. Its output matched BASIC's own `SAVE` byte for byte on both apps

The harness has a scripted link in virtual time (`src/host/net.c`), so replays checksum the apps. Sockets are shared code in `src/net_sock.c`.

Memory: ~100KB of code, and ~120KB of heap once the BBA is up, leaving ~900KB free.

Console (10/31), real BBA under dcload-ip: the KOS takeover works, `/pc` and the log keep running, DHCP gave the address and gateway, and a native test pinged the gateway 12 of 12 times at 2-3.6ms. `!Ping` opened on the real desktop and filled in the gateway.

Open question: under dcload a scripted `!Ping` launch only opened 1 time in 3, with no error, and that one time Return then did nothing. ROM page sums matched Flycast, an SD card makes no difference on the harness, and the F12 line typed correctly, so it's not corrupt data or a bad command. I suspect dcload sharing the BBA, since nothing else here differs and it never happened in Flycast or on the harness, but that's unproven. Next step is booting the CDI from GDEMU with no dcload at all. `!Ping` driven by hand on a console, Modem on a real DreamPi, and the W5500 are all untested.

Flycast (10/31): `!Ping` launched by replay and ran through the real KOS driver against the emulated BBA (DHCP, ICMP replies at 2-22ms) and emulated modem (PPP at 33600, replies at 60-80ms).

## Browser

`!Web` is written from scratch. NetSurf is the obvious port, but it's far too big for 4MB of guest RAM, and every ARM binary it needs would have to go through the recompiler. A BASIC app can't lay out a page at a usable speed, so the split matches the network layer: `src/web.c` is native and runs on its own thread, and the app only draws lines it has already laid out, through SWIs +17 to +22 (Open, Back, Status, Info, Line, Click).

- Pages become a fixed grid in the system font, as lines of styled runs. Text, links, headings, lists, tables as rows, `pre`, entities, UTF-8 folded to Latin-1. No images, CSS or scripts
- HTTP/1.1 with redirects, meta refresh and chunked bodies, parsed as they arrive. Google's home page is ~87KB of mostly script, so buffering first left nothing visible. Now raw page size doesn't matter, only how much text there is. HTTPS is mbedTLS from kos-ports
- Forms: text boxes, hidden fields and buttons, GET and POST. Clicking a text box opens a small editor and Return submits. No checkboxes, radios or selects, and no cookies, so no logins
- Words in the address bar search with DuckDuckGo Lite. Google's results need JavaScript, which no browser here can run, so searches from its box go to DuckDuckGo too (`search_elsewhere`)
- Up and Down scroll a few lines, Page Up and Down a screen
- **Certificates are not checked.** There's no CA store and no trusted clock, so HTTPS stops a passive listener but doesn't prove who you're talking to. Fine for reading, not for anything private, and the home page says so
- Memory: mbedTLS adds ~410KB of code. Connections are set up first, then the page takes the largest of 256KB to 32KB of text that leaves room for the network, and a longer page stops with a note. Page loads in a row in Flycast showed no leak

The harness has no TLS, but its sockets are real: `tests/webserver.py` serves a redirect, chunked text, links, forms, a 300KB script and a very long page. Replays in the checked set only use the built-in `about:home`, so they need no server.

Things that bit us:

- KOS `malloc` isn't zeroed where the Mac's fresh memory happened to be. A missing `line_at[0] = 0` hung the console and not the harness
- KOS gives every TCP socket 64KB each way, ~130KB a connection, which failed with `ENOBUFS` when the floppy still filled the heap. `SO_RCVBUF` before connecting leaks, as `connect()` overwrites the pointer, so `--wrap=realloc` hands KOS a placeholder for that one call (`plat_sock_tune`). Sockets are now 16KB in and 4KB out
- newlib's errno values aren't BSD's, so `net_sock.c` maps the ones that drive control flow
- In BASIC an uppercase name starting with a keyword tokenises as that keyword, so `LINEH` is `LINE H`

Console (10/31), real BBA under dcload, with the fetch started natively: info.cern.ch, and over HTTPS example.com, text.npr.org and en.wikipedia.org (cut at 96KB, 352 lines), with the desktop running throughout. Without an SD card, Flycast fetched https://dcvmu.com/ (270 lines). One earlier Flycast run died in its own process during a fetch, which hasn't happened since.

Flycast (10/31), no SD card, the real internet: Google's home page with its search box, DuckDuckGo Lite, a typed search with full results and Hacker News. Wikipedia's Dreamcast article reached 734 lines before the floppy went sparse, on the smallest page size.

Open question: scripted typing in hardware replays loses bursts of characters while `!Web` runs (`news.ycombinator.com` arrived as `news.ynator.om`). Whether a real keyboard can do this is unknown.

Open question: this is the same launch problem as `!Ping`. Under dcload a scripted launch of `!Web` didn't come up in 2 of 2 runs (`Filer_Run` and `WimpTask` alike), so the app and the fetch have not yet run together on a console. Needs a run from GDEMU with no dcload.

`!Web` and `!NetSetup` sit on the icon bar: closing a window leaves them running, and the icon menu quits. `!NetSetup` doesn't need to stay running for anything, as TCP/IP is native and up from power on. The icon is only there for status.

## Printing

### Problem Statement

RISC OS has a full printing stack in ROM, but it ends at a parallel port and the printer definitions were on a disc. The printer on hand, a Brother HL-L2305, is on the network and takes no PostScript or PCL, only raster over IPP (`document-format-supported` is URF and PWG raster).

### Proposal

Keep everything up to the raster, as `PDriverDP` already renders pages with the ROM's own fonts and Draw module, so `!Edit` and `!Draw` print unchanged. Replace the last stage:

1. `PDriverDP` calls a dumper with a strip of 1 bit pixels and a reason in r11. Ours is ~30 words of ARM in the `DreamApps` module (`tools/mkapps.py`), registered as dumper 40 at init
2. The veneer hands everything but colours to the PrintDump SWI. `src/print.c` turns rows into URF in a 128KB ring, held only during a job
3. A worker thread streams the ring as one chunked HTTP POST, an IPP Print-Job. The SWI says "call again" while the ring is full, so a slow printer holds up the job and not the machine

300dpi 1 bit, not grey: strips live in the Wimp free pool, so 8 bits a pixel would cost 8x the redraws. The printer gets 8 bit lines either way, as W8 is all URF offers. They compress away, ~530KB for the test page. **Dithering is `PDriverDP`'s, not the printer's.**

`!NetPrint` calls `PDriver_SetDriver`, `SetInfo` and `SetPageSize`, then acts as the printer manager on the Wimp. That took a read of `!Printers`, which is BASIC inside the ROM:

- An application's Print sends `PrintSave`. If nothing answers that's "Printer application must be loaded"
- We reply with `PrintFile`. An application can answer `WillPrint`, and neither of ours does
- When that bounces we send `PrintTypeOdd`. `!Draw` answers `PrintTypeKnown` and prints through PDriver itself
- When that bounces too it's a file transfer. `!Edit` saves to `<Wimp$Scrap>` and `!NetPrint` typesets the text in Corpus. So printing from `!Edit` needs a writable disc, and any type other than text gets refused. Dropping a text file on the icon takes the same path

Decision: mono for now and no queue. Down the road a grey strip type would give nicer photos from `!Paint`, at the cost above.

### Considerations

- `PDriverDP` and `PDumperSupport` came out of the misc overlay. A print job calls them around every plot, and one overlay at a time means `!Draw` would swap a unit in for each, ~1s a go. Costs ~126KB of ELF
- `PDriverDP` takes r3 back from StartPage as rows still to send blank, so handling them and leaving r3 alone prints everything twice as low
- `PDumper_StartJob` insists on a palette file, even for 1 bit. Skip it: for type 0 `PDumper_SetColour` is arithmetic and never touches the job's block
- A URF page header is 32 bytes. Not 44, as the first go had it, and `tests/printserver.py` shared the mistake, so a fake printer passed what the real one rejected with `document-format-error`. libcups's `CUPS_RASTER_WRITE_APPLE` is the thing to compare against. The file header's page count is 0, as we don't know it yet, and the Brother doesn't care
- The Brother answers as soon as it has the job, then takes ~30s to print a page. `Sent to the printer` doesn't mean it worked: paper jams and the like aren't reported. `job-state` would tell us, if anyone wants to poll it
- An application prints with `printer:` open and nothing goes down it. The file is only PDriver's handle for the job

Open question: nothing resolves `.local`, and I doubt KOS can send multicast (untested), so the address is typed in and goes stale if DHCP moves the printer. A DHCP reservation is the easy fix.

### Results

11/1, Mac harness, real sockets: the test page printed on the HL-L2305 (job 931, `job-completed-successfully`, 1 impression). `!Edit` and `!Draw` printed to `tests/printserver.py`, which decodes URF to PNGs. The real printer has only had the test page.

11/1, Flycast, emulated BBA: the Dreamcast build sent the test page to `tests/printserver.py` through the KOS stack, with the same 1368 rows of ink. Used a temporary build with the address preset, as replays lose typed characters. Not tried on a console, and the VMU save has not run anywhere.

Page time on hardware is unknown. BASIC redraws a page once per strip, and the number of strips depends on free memory.

```bash
python3 tests/printserver.py 8631 build/job
```

```bash
DREAM_PRINTER=127.0.0.1:8631/ipp/print DREAM_REPLAY=tests/netprint.replay ./build/archicast-host build/rom.bin assets/cmos.bin 170 build/shot.ppm
```

## Dreambox

### Problem Statement

Saves only live on the console: the SD card, or a floppy that's gone at power off. Folks want work from `!Draw` or Pen Down somewhere they can get at from another console or a computer, and dcvmu.com already has accounts.

### Proposal

A filing system, `Dreambox:`, backed by an API on dcvmu.com. Once it's a real FileSwitch filing system, every app can save to it with no changes, and the Filer shows it like any other directory. `!Dreambox` in Apps just opens `Dreambox::Dreambox.$`.

1. The DreamApps module registers the filing system at init (`tools/mkapps.py`). Each of the 7 FileSwitch entries is two words: put its number in r12 and branch to a loop that calls DreamNet_BoxFS until r12 stops saying "call again". ~180 bytes of ARM in the ROM gap, which has ~170 left
2. `src/dreambox.c` does the rest natively. Each entry is a small state machine (protothreads) that hands one HTTP request at a time to a worker thread, so the desktop keeps its pointer while the network is busy
3. The server stages writes in 32KB blocks and only replaces a file on commit, with unwritten blocks either kept (a file opened for update) or zero

Linking: the first time, the error box says "log in at dcvmu.com, open Account, Archicast and enter ABCD-1234". Typing the code on the website links the console, and the token goes on the VMU (`DRISCBOX`, one block). It goes on whichever card already has it, else the first that takes it, and copies on other cards are removed so a load can't find an old one. KOS only writes a VMU file when it's closed, so a full card fails in `fs_close`, which the saves now check (the NetSetup and NetPrint settings had the same hole). With nowhere to save, the console stays linked until it's switched off, says so once, and tries again at most every 30s while the drive is used, so freeing a block or plugging in a card fixes it without linking again. A 401 removes the file from every card. Mainly because our TLS can't check certificates, so a password typed on the console would be readable by anyone who can sit in the middle. The token can only reach the drive, and Unlink on the website revokes it. Opening the drive reads one entry before `Filer_OpenDir`, so the link message comes up from Dreambox; through the Filer it gains "error when reading Dreambox::Dreambox.$". The listing is cached, so the Filer gets it without another request. Each console that runs it unlinked gets its own code (held in RAM for 15 minutes), and every linked console sees the same drive.

**No BASIC anywhere, and memory only while it's in use.** File data moves through one 32KB window shared by every open file and by whole-file loads and saves, freed once nothing is open. A directory listing is kept as the server's text, at most 16KB, so the Filer's paging and FileSwitch's constant "read catalogue info" calls don't each cost a round trip, and it goes once it's 5s stale. The keep-alive connection, with its TLS state, closes after 20s idle. Code is ~10KB of SH-4 and ~6KB of static buffers.

### Considerations

- Files are buffered by FileSwitch (1KB) and FileSwitch keeps the current directory, so we only see whole paths like `:Dreambox.$.Work.Note`. `*Cat`, `*Ex` and `*Info` all come through Func 15, so Func 2 to 6 are never called
- `*Spool` creates the file with File 7 and then opens it for update, not with openout
- 4 files open at once (FileSwitch enforces it from the information word). Opening a 5th says so
- Limits are the server's: 4MB a file, 16MB and 2000 objects an account, 255 entries a directory, names of 1-32 characters with no spaces
- Nothing is cached between sessions, so another machine's changes show up on the next look, within 5s
- Open question: the veneer spins in SVC mode with interrupts on, the same as the printer dumper. Escape can't stop an operation, though each request gives up after 30s
- Icon bar: `!Run` runs `*Desktop_Dreambox`, which enters DreamApps as a Wimp task with a 0K slot. The module's part is ~20 words that issue whichever SWI `DreamNet_BoxTask` names in r10 (Wimp_Initialise, CreateIcon, Poll, CreateMenu, OS_GBPB, ReportError, OS_CLI, CloseDown, OS_Exit), and `dreambox_task()` decides everything else. Its blocks sit in the BoxInit RMA, so the task costs ~256 bytes of RMA where a BASIC one would take a 32KB page of the 4MB. Click opens the drive, Menu gives Open and Quit, and running `!Dreambox` again while it's there just opens the drive. The ROM gap has 28 bytes left after this

### Results

11/2, Mac harness against the real service (`tests/boxserver.py`, plain HTTP): `tests/dreambox.replay` makes a directory, spools a file, types it, saves and loads 36KB, sets a type, renames, lists with wildcards and deletes, all correct. A BASIC program run straight off the drive wrote 80001 bytes through `BPUT#`, changed byte 40000 through an update handle and read it all back with the right sum. A load then save round trip came back byte for byte. Linking ran end to end: code in the error box, code accepted, token saved, listing shown. The Filer opens the drive with the right icons.

Not tested yet: anything on a Dreamcast, Flycast included, and TLS against dcvmu.com, which needs the service deployed first. TLS to dcvmu.com itself already works from `!Web`.

```bash
projects/dcvmu.com/service/.venv/bin/python tests/boxserver.py projects/dcvmu.com/service 8099 build/box.token
```

```bash
DREAM_DREAMBOX=http://127.0.0.1:8099 DREAM_DREAMBOX_TOKEN=build/box.token DREAM_REPLAY=tests/dreambox.replay ./build/archicast-host build/rom.bin assets/cmos.bin 150 build/shot.ppm
```

The service path is in the dreamcast-homebrew repo. Leave out `DREAM_DREAMBOX_TOKEN` to see the linking error. `tests/dreambox-iconbar.replay` runs the same way for 156 seconds and covers the icon bar: start, click, menu, Quit and starting twice.

11/2, icon bar on the harness: unlinked, the code comes up as "Error from Dreambox" with the icon already on the bar. A click after linking claimed the token and opened the drive on one listing request. Quit took the icon off, and two more starts left one icon. hd, scrap and sound moved sums with final screens identical to main, from the bigger RMA claim.

## Considerations

- Size: ~1.2MB of ARM becomes ~8.5MB of SH-4 plus ~1MB of tables, so ~7x. Out-of-line memory helpers and whole-ROM flag liveness are already in, and the latter only saved ~1%
- The old hardware registers are still the interface between ROM code and drivers. Replacing the kernel's drivers outright is a later step, not needed to reach the desktop
- Open question: Flycast timing is not hardware timing, and interpreter-free does not automatically mean fast. Needs a real console run

## Testing

Flycast's pointer can drift from the host mouse, so use scripted input on the harness.

Of note is that the sum reads screen memory in a straight line and ignores hardware scrolling. Once a command line has scrolled the screen, the sum covers RAM past the end of the screen, so an unrelated allocation can move it with every visible pixel the same. Compare frames before chasing one of those.

```bash
tools/converge.sh tests/apps.replay 136
```

Replays hold `move`, `button`, `key` and `shot` lines. Slam to a corner first for a fixed origin. Pointer scale is ~1.5px per unit across and down in mode 27, ~0.75 down in mode 12.

Presenting takes no time on the harness. `DREAM_PRESENT_US=n` makes each frame take n µs, as on a console where the machine stands still meanwhile, and `DREAM_PRESENT_RAND=1` makes that a random amount up to n.

The harness and the screen checksums read guest RAM, so neither one sees bugs in the Dreamcast display path in `src/dc/main.c`. Check that in Flycast by eye. A window capture goes stale while another window covers Flycast, so check an `HW_DUMP=1` framebuffer dump as well. `dump_screen` only fires on a replay's seventh `shot`, and serial is slow, so a dump takes a few minutes.

## Hardware Results (10/31)

The Good: 8 of 9 boots reached the desktop, checksum `C50F35BC`, same as the harness. The replay run matched all three checkpoints, so the Filer, BASIC and a C app behave identically on the SH-4. Boot is ~26-31s, at ~49 of 50 frames/s.

The Bad: boot 2 stuck at the 1bpp screen (`66733280`) for 90s+ with polls taking ~73us instead of ~15us. That looks like an interrupt or keyboard retry storm, but that's a guess: the run had no PC logging. 88 randomised clock runs on the harness and 6 more console boots did not reproduce it.

11/3 update: found and fixed. At reset the kernel times 1024 turns of a loop against IOC timer 0 (`3813520`), keeps 16384000 / ticks at `0x110`, and a mode change later divides by its low half (`3813C34`). A count of 250 or 125 leaves 0 there, and that division never ends. An ARM2 always counts ~160, as the harness does. The recompiled loop races the timer instead, which only moves at polls, so the count depends on the build and wobbles between boots: one build counted ~83 every time, and the one that hung did so on 4 boots in 4. `tools/armxlat.py` now patches the count to 160, so `0x110` is always `0x19000`; the MEMC speed bits it also feeds mean nothing here. The heartbeat prints it as `calib=`. 8 patched console boots all measured `0x19000`, and 7 reached the desktop.

The eighth is a different failure, seen 3 times in ~30 console runs on 11/3: all output stops, at any point, with no heartbeat from a stuck loop as the `0x110` hang gave. My guess is dcload, since a `printf` there blocks the whole console, but nothing shows which.

Not checked: actual speed under load (polls count branches and IO, so they are not a MIPS figure), physical input, and what the video output looks like on a screen.

Heartbeat builds use `HW_LOG=1`, and `HW_REPLAY=1` adds a generated `build/replay.h` from `tools/replay2c.py`. Typing on a console used to drop keys: after a stall, such as a heartbeat `printf` over dcload with interrupts off, a key's press and release landed in one poll and RISC OS never saw it. Replay key events now go at least 40ms apart, and `TYPE_HOLD=150 TYPE_MS=350` holds keys longer. That got a 50 character `run` line in whole on 10 of 12 console runs; the other two still lost keys, so check the screen dump before trusting a run. Screen checksums are the only way to verify a console run unattended. If a boot is stuck in 1bpp at 30s the heartbeat dumps IOC state and recent SWIs.

Lander on the console (10/31): 124-125 game frames per 5s for a whole scripted flight, ~60% of the CPU left over in the heaviest scene, launch with no visible stall over dcload. Before pacing, the profile put the heavy scene at ~22% vertex projection (software division), ~23% triangle setup and ~12% span fills.

The video output was checked from a framebuffer dump in Flycast (`HW_DUMP=1` and `tools/fbdump.py`): full width, correct colours, matching the harness. It is still not a real TV. The dump also found a line that checksums cannot see, as they only cover guest memory: a line hash built on rotates cancelled on solid 256 pixel fills and left stale pixels.

Console and harness checkpoints stop matching in Lander once it moves, because replays run on wall time and the frame the game has reached differs. Static scenes matched.

Tertis in Flycast (10/31): launched from Apps and played by script through to a framebuffer dump, same score as the harness. ~250 frames per 5s with the sound ring flowing and no gaps during play, with its voice modules running through the RAM table. Real hardware is untested, and nobody has listened to it, only measured the recording on the harness. The controller map is untested too, as replays drive keys and mouse.

Overlay files are padded to whole sectors. In Flycast a read of `ov_4.bin`'s short last sector never returned, with sound or without. No idea why, as `ov_3.bin` had a short tail and loaded fine, and padding fixed it, so it might be worth a look down the road.

## RISC OS 3.71

### Problem Statement

Can the same approach run RISC OS 3.7? The first pass did 3.70 and 3.71 side by side; 3.70 was dropped later the same day, as it adds nothing and its ROM image fails its own checksum. It can't run on the 3.11 machine: 3.5 onwards needs a Risc PC, which shares almost no hardware with an Archimedes.

| | 3.11 (Archimedes) | 3.71 (Risc PC) |
| --- | --- | --- |
| CPU | ARM2, 26-bit | ARM710: 26-bit modes for the OS, 32-bit modes for exceptions, CP15 |
| Memory map | MEMC, 32KB pages, CAM writes | ARM MMU, 4KB pages, page tables the guest owns |
| I/O | IOC | IOMD (IOC-like timers and interrupts, plus DMA) |
| Video | VIDC1, 16 colour palette | VIDC20, 256 entries of 24 bits, screen in DRAM via IOMD |
| Keyboard, mouse | Acorn serial protocol | PS/2 keyboard, quadrature mouse counters |
| Sound | MEMC DMA | IOMD DMA, two buffers in turn |
| ROM | 2MB | 4MB |

### Proposal

A second machine layer, `src/rpc/mach.c`, behind the same `cpu.h` interface, and everything else shared:

- `tools/armxlat.py --machine rpc`: the same recompiler, plus MRS/MSR, CP15 and SWP. The long multiply encodings run as MUL/MLA, as on a real ARM710 (see the 11/30 Gods update below). Jumps go through `PC_OF`, as r15 is a bare 32-bit PC in a 32-bit mode
- `src/interp.c`: the same interpreter, with the same additions under `MACH_RPC`
- `src/cmos.c`: the clock chip, moved out of `src/mach.c` as both machines wire a PCF8583 to the same two bits
- `src/ide.c`, `src/host/main.c`, `src/dc/main.c`: unchanged apart from a VIDC20 palette path. The platforms still report keys by Archimedes matrix position and the Risc PC layer turns those into scan codes
- `tools/romscan.py` loads either ROM, and `tools/mkapps.py --machine=rpc` puts the `DreamApps` module and the app pack into the 3.71 image
- `src/net.c`, `src/web.c`, `src/print.c`, `src/dreambox.c` and both platforms' network code: unchanged

Memory is a 1024 entry cache of translations per privilege and direction (`tlb_t`), filled by walking the guest's page tables on a miss and flushed when it writes CP15. No VRAM is fitted, so the screen sits in DRAM.

Decision: **only code a trace ran is recompiled.** 3.11's 2MB of ROM is ~7.8MB of SH-4, so 4MB would never fit in 16MB. The all-interpreted harness (`build/archicast37-interp`) records what a boot and the replays under `tests/rpc` execute, and `armxlat.py` compiles exactly that: ~106k instructions and 23.5k blocks with the ten sessions there now, a 3.5MB ELF with the network stack. Everything else falls back to the interpreter. The idea being, the trace is made at build time from the ROM in hand, so nothing is committed. To make more of the OS native, add a replay that uses it.

The whole ROM, the pack and 4MB of RAM sit in memory (~12MB with the ELF), so nothing streams from disc and there are no overlays.

### Things that bit us

- The self test at power on runs from the ROM's image at address zero, then from a mapping of physical memory at `0x8000xxxx` in SVC32, before the kernel settles at `0x38xxxxx`. Blocks have their ROM address compiled in, so all of that is interpreted
- Clearing CP15's 32-bit program bit has to drop the CPU out of a 32-bit mode. The self test does it and then uses `TEQP` to change mode
- The keyboard status register's parity bit has to be right, or the PS/2 driver throws every byte away and the kernel waits 2s for a keyboard that never shows up
- The kernel's delay loop latches timer 0 and counts the changes, 400,000 for 0.2s. Time only moves at a poll, so each latch moves the timers on a tick (`ticks_ahead`)
- Every 26-bit function return rewrites the interrupt bits. Polling on each one made start up take 150s of harness time. It now polls only when an interrupt was actually let in
- The self test failed three checks and then spent ~60M instructions blinking a fault code on the floppy light, ~40s in Flycast:
  - The 3.70 image's additive checksum comes to `0x0625B2CD`, not zero, in both the archive.org and 4corn copies. 3.71's is fine, which is one reason 3.70 went
  - It times a frame with timer 0 and wants 19.8 to 20.2ms, and times two sound buffers with timer 1 and wants 10.03 to 10.29ms. So the registers those loops watch read the clock themselves (`io_sync`), timers and sound skip the time spent presenting, and flyback is raised after the present, not before

- ADFS said "Disc drive not known" for a drive whose icon was on the icon bar. The kernel looks for the combo chip (an SMC 37C665) by unlocking its configuration registers and reading the ID, and with no answer decides there is no disc hardware. The IDE interrupt is IOMD IRQB bit 1
- The pointer speeds up when the mouse moves fast, and the hardware cursor sits 20 pixels left of the pointer with the arrow drawn 20 pixels into it. `tools/rpcreplay.py` hides both: it writes a replay from a script of clicks at screenshot coordinates, going by way of the bottom left corner each time
- A heartbeat printed just as KOS found the network adapter hung Flycast 3 runs in 3, so the 3.71 build's first one waits 5s. Looks like a `printf` on the main thread against the driver's own messages, but that's a guess

### DreamApps on 3.71

The module is the same hand-assembled one. 3.71 has ~350KB unused before its checksum words, so it goes at `0x3A8D10`, with the last module's length stretched to reach it, as on 3.11. The self test wants every word of the ROM bar the last two to add up to zero, so `mkapps.py` adjusts the balancing word afterwards.

The kernel maps a second image of the ROM at `0x3C00000`, which nothing uses, so `src/rpc/mach.c` shows the pack there and `PACK_BASE` stays what it was. The platform reports the size of `rom.bin` (`plat_rom_bytes`), so the all-interpreted harness needs no generated table to find the pack.

3.71 keeps PDriverDP, PDumperSupport and the other printer modules in ROM but Dormant, for `!Printers` to start, so `!NetPrint` said "No current printer driver selected". On 3.71 the module runs `*RMReInit PDumperSupport` and `*RMReInit PDriverDP` before it registers the dumper. The 3.11 module is byte for byte what it was.

### The games on 3.71 (11/29)

Both games poke the screen at fixed Archimedes addresses, so each needs a small change for 3.71, kept in an `rpc` block in its `app.json` and applied by `mkapps.py --machine=rpc` (and by `armxlat.py`, so the units' instruction guards match):

- Tertis reads the start of screen memory from `&164` in 52 places, an undocumented 3.11 kernel word. 3.71 keeps a physical address there (`&10005000`), which aborts. Its `!Run` fixes the screen at 160K, and 3.71's screen memory ends at `&5000000`, so each `MOV rX,#&164` / `LDR rY,[rX]` becomes `MOV rX,#&5000000` / `SUB rY,rX,#&28000`. Every site was checked to be that pattern, and the build stops if one isn't
- Lander keeps three literal screen addresses (`&1FD9400`, `&1FED400`), 3.11's `&1FD8000` plus an offset. They move up `&3000000`, to the same place in 3.71's 160K screen

Then the Risc PC layer got 3.11's bundled app units: `app_find`, the overlay region, the per-game frame period and controller map. `build-dc37.sh` links the units against the ELF as `build-dc.sh` does (Lander 100KB, Tertis 832KB). Adding them costs the 1.1MB overlay region, so ~3MB of heap is left with the network up.

On the harness both play: Tertis to a score with its music going, Lander flies, quits with Escape to a clean desktop and runs again. In Flycast Lander's first frame has the harness's sum, and Tertis's title came up from its unit. Not run on a console. As on 3.11, both assume the screen is exactly 160K; a desktop in a bigger mode would put it somewhere else.

Of note is that a running game's timing differs between native units and the interpreter, so a mid game shot isn't comparable between the two harnesses. `make rpc-check` skips shots named with `play`.

### Network apps on 3.71 (11/29)

All run against the test servers from 3.11, with replays under `tests/rpc/net` (kept out of `make rpc-check` as they need the servers; each says how to run it):

- `!NetTime` set the clock to 10:00:00 from `tests/ntpserver.py` with `-8`, and `*Time` read 10:00:11 nine seconds later, as on 3.11
- `!Web` followed a redirect to `tests/webserver.py`'s test page and loaded its long page. Its home page and User-Agent now name the OS they run on
- `!NetPrint` sent the test page to `tests/printserver.py`: 1368 rows with ink, the same as 3.11, and the decoded page looks right
- `!Dreambox` against the real dcvmu.com service: the command line session (directories, spool, save and load, rename, delete) and the icon bar task (menu, Quit, starting twice) both behave as on 3.11. With no server it reports that it lost touch. That used to kill the harness with SIGPIPE, on 3.11 too; the harness now ignores the signal
- 11/30 update: double-clicking `!Dreambox` in Flycast gave "Application may have gone wrong" after a burst of data aborts just under `&1F00000`, the bottom of the 8K IRQ stack. The harness never saw it, as its requests come back at once. On the console the main thread loses the CPU for a few seconds while the worker connects, and timer 0 is owed those ticks. `machine_tick` handed each one over the moment the last was cleared, and 3.71 turns interrupts back on while it handles a tick, so they nested hundreds deep. Owed ticks now go a quarter of a period apart. `DREAM_STALL=20000` (virtual µs added to each 1ms main thread sleep) reproduces it on the harness: before the fix the drive crashed into that error box, after it the window opens. In Flycast the double-click now gets the link code from dcvmu.com. Not tried on a console yet

### Colours, sound and VIDC1 (11/29)

16 and 32 bit colour:

- 3.71 only takes a mode selector, and so anything past 256 colours, once a mode definition file is loaded, which a Risc PC's `!Boot` does. With the VGA monitor type and no file, even 640x480 in 256 colours by selector said "Screen mode not available". `assets/modes37.mdf` goes in the pack as `Resources:$.Resources.Archicast.Modes`, and DreamApps runs `*LoadModeFile` on it after registering the pack
- The kernel then turned down 640x480 at 16 bit for bandwidth, as there is no VRAM and the screen comes out of DRAM. The Dreamcast doesn't care about the timing, so every mode in the file also comes at 30 and 15Hz, the same lines at half and a quarter of the pixel rate. 640x480 at 16 bit fits at 30Hz
- 32 bit stops at 640x352 (~900KB). 640x480 would need 1.2MB of screen, more than the kernel gives a DRAM-only machine. Faking 2MB of VRAM is the way past that, but it's 2MB we don't have on the console
- Both presenters take VIDC20's 16 bit pixels as 5 bits each of red, green and blue from the bottom, and 32 bit ones as a byte each, straight to RGB565. The palette isn't applied to them, which only matters to something that sets a non-linear one for gamma
- `tests/rpc/colours.replay` draws ColourTrans ramps in both from BASIC, so that code is traced and native

16-bit sound: `*Configure SoundSystem 16bit` (CMOS `&84` bit 5) and a reset. SoundDMA then sets sound control bit 1, the serial output, and fills each buffer with a word a sample, the right channel in the low half. Bit 0 picks the 24MHz clock or a 16.9344MHz one for 44.1kHz and its halves, and a sample takes (SFR+2)*96 clocks. The harness measured 20833 and 44100 frames per virtual second at those rates, and `*Stereo 1 -127` comes out on the left. Reinitialising SoundDMA by hand instead of a reset gives silence, as the voices don't come back. The self test times 8-bit output before the kernel reads CMOS.

Defaults (11/30): `mach_init` sets the 16-bit bit in CMOS on every boot, so 3.71 comes up with 16-bit stereo, and `*Configure SoundSystem 8bit` and a reset still go back for a session. DreamApps runs `*WimpMode X640 Y480 C32K` after loading the mode file, so the desktop starts in 32K colours at 640x480, the most the Dreamcast can show at full size. Games still pick their own modes. The screen is ~600KB instead of 150KB, out of the build's 4MB, and every replay's sums moved with it. In Flycast the idle desktop's present went from ~250 to ~610ms in each 5s, nearly all of it checksumming lines to find changes, and frames from ~47/s to ~43/s.

Dirty lines (11/30): to win that back, `src/rpc/mach.c` keeps the screen's pages out of the write TLB. The first store to one after a present marks it dirty and puts it in, so the rest of that frame's stores to it run at full speed, and the present only checksums lines on pages written since either buffer was last drawn, plus the lines under the pointer now and at the last two presents. Every guest store goes through the TLB, so nothing gets past it. A new screen start, split, palette or mode checks every line for two presents, and so does every 50th present (~2s), in case something writes the screen without a store.

- `make rpc-check` runs every replay with `DREAM_DIRTY_CHECK=1`, which compares each screen page with the last frame and fails on one that changed without being marked. With the marking taken out on purpose it failed at 0.1s
- `HW_LOG` builds sum the lines they skipped once a heartbeat and print `stale=` for any that changed. 80s in Flycast, opening menus on the 16 bit desktop: 0
- Idle present in Flycast is ~100-250ms in each 5s, and frames are back to ~47/s
- 3.11 still checks every line. Its 4 bit desktop is a quarter of the bytes and its 32KB pages would catch more than they skip

VIDC1: Archimedes games that set their own colours write the old video chip at `0x3400000`, which a Risc PC has nothing at. A store there that would fault is taken as a VIDC1 register write instead: palette, border and pointer colours go across to VIDC20 (in 256 colours, each register sets the 16 entries it would have on VIDC1), timing, sound and control writes are dropped. A palette change part way down the frame is a split, as in `src/mach.c`, timed for a 312 line PAL frame as these games are. Lemmings gets to its title screen with no aborts. VIDC20 is also at `0x3400000` physically, so a store with any of bits 13 to 25 set, which VIDC1 never uses, goes to VIDC20 instead. Gods (the 1992 release, see the 11/30 update below) stores `0x04000000` there over and over, black for colour 1 on either chip, and now reaches its high score table. A VIDC20 palette index write (`0x100000nn`) would still be read as VIDC1's colour 4. I couldn't get the scripted pointer onto START in its own mode, so the in-game split is untested on 3.71.

Console (11/29, under dcload through `scripts/hw-gate.sh`, power cycled 21:35 to 21:41): one scripted run typed `*CDir`, `*Save` and `*Cat` on the real card, which now has `Work.R371` beside its `Note`, then the colours replay. Both of its checkpoints had the harness's sums, `A599C09F` at 640x480 16 bit and `6D6CA658` at 640x352 32 bit. Presenting at 32 bit takes ~1.1s of each 5s.

Flycast, same replays with `HW_DUMP=1`: the framebuffer dumps at 16 and 32 bit show the ramps and circles as the harness draws them, with the 352 lines stretched to 480, and the same sums. Of note is that `main.o` never depended on the generated `replay.h`, so a second replay build kept the first build's replay; the Makefile now says it does. A second Flycast run of a disc image it had just played also seemed to boot the old one, so give each build its own file name.

### Results (11/20)

`make rpc-check` runs every replay under `tests/rpc` on the all-interpreted harness and on the recompiled one, each with a blank card, and wants the same screen sum at every shot. All eleven match: `tools/rpc-runs.sh` runs them a core each, as it does the trace runs behind `make rpc-gen`, each with its own card and trace file for `armxlat.py` to merge. On 18 cores the trace and recompile take ~12s rather than ~40s with the same generated code, and the check ~7s.

| Session | What it does |
| --- | --- |
| `apps`, `desktop` | Apps folder, icon bar and Pinboard menus, the card's directory, task and display managers, a window drag |
| `edit`, `draw`, `paint`, `tools` | `!Edit` typing, `!Draw` shapes, text and menu, `!Paint` sprite and tools, `!Alarm`, `!Chars`, `!Help` |
| `cli`, `keys` | F12, `*Modules`, `*Show`, `*Cat`, a BASIC program |
| `hd` | `*CDir`, `*Save`, `*Cat`, `*Free`, `*Verify` on the card. A second boot found the file, and `*Verify` said OK |
| `bundled` | `!Logo`, `!Web`, `!Ping`, `!Find`, `!NetSetup`, `!NetTime` |
| `games` | Lander flown and quit, then a game of Tertis (11/29) |

The recompiled harness interprets ~4% of what the interpreter does in those sessions (32M of 712M instructions in `draw`), and about half of that is start up.

Of note is that the sum now follows the screen round where hardware scrolling has wrapped it. `cli` and `hd` gave different sums on the two harnesses with every pixel the same, which is the problem the Testing section describes for 3.11.

Flycast, no card: desktop `C431E088` at ~27s, the same sum as the harness. A scripted run opened Apps, ran `!Web` and `!Ping`, and Ping got 15 replies of 15 from the gateway through the emulated Broadband Adapter with an address from DHCP. A capture of the window shows both with the right colours.

### Console results (11/26)

![RISC OS 3.71 on a Dreamcast, with the SD card's directory open](riscos371-console.png)

The Good: it ran on the real console at the first attempt, under dcload-ip through `scripts/hw-gate.sh`. Four runs, four desktops.

| Run | Build | Result |
| --- | --- | --- |
| 1 | no network, no card | Desktop `C431E088`, the harness's sum, ~33-36s after the upload. No self test faults |
| 2 | network, no card, scripted Apps, `!Web`, `!Ping` | "Connected through dcload". Apps open `263ED8E4`, the harness's sum. `!Web`'s home page `144B8372` at one heartbeat, also the harness's. `!Ping` got 9 replies from the gateway, 2-5ms after the first |
| 3, 4 | network and card, click on the card's icon, screen dump | "SD card: 7744512 sectors". The picture above is the console's framebuffer: the card as 3.11 left it, with `test`, `TextFile` and `Work` |

- The self test's timing checks pass on hardware, which was the thing I expected to break
- Start up is ~35s under dcload, with the 4.3MB `rom.bin` coming over `/pc` first. From a disc it should be nearer Flycast's 27s, but that is untested
- Sound flows (the ring's in and out counts track), but still nobody has listened to it
- `!Web`'s sum had moved on by the replay's own checkpoint (`7E986DB6`), most likely the caret, and `!Ping`'s differs from the harness as it should, with real round trip times in it

Not tried on the console: writing to the card from 3.71, typing, a real keyboard or mouse, the archive disc, and booting the CDI from GDEMU without dcload. The power cycles were at 07:18, 07:21, 07:23 and 07:25 on 26 Nov, in case another session saw the console go away.

3.11 after the shared code moved: all 25 replays in `tests/expected.txt` give the same sums as the tree did before, and the 306 interpreter cases pass. Of note is that `tertis.replay` and `tertis-exit.replay` come out as `A4370667` and `C6174964` on both, not the sums the file expects. No idea why yet; it predates this work.

Harness switches added for this, all on `build/archicast37-interp`: `DREAM_BREAK=<hex pc>` logs the registers each time that address runs, `DREAM_WATCHDOG=<seconds>` stops a run that never polls, `DREAM_PROF=1` lists the busiest instructions, `DREAM_TRACE_OUT=<prefix>` writes the trace the recompiler takes, and `DREAM_HD_NEW=1` starts `DREAM_HD` from a blank card. 11/30: `DREAM_MDUMP=<lo>-<hi>` writes that logical memory to `build/mdump.txt` when a run ends, and `DREAM_ABORT_STOP=1` also writes the code around the abort to `build/miss.txt`. `tools/rommod.py` names the module an address is in. `assets/cmos37.bin` starts as a copy of the 3.11 image, which 3.7 reads happily (mode 27, VGA, Desktop is still module 10).

Not done, and why it's still a PoC:

- Hardware has only had the four scripted runs above. Writing to a real card, the format prompt, typing and booting from a disc are all untested on 3.71. 11/29 update: a fifth run wrote to the card and typed whole lines; the format prompt and booting from a disc still haven't run
- The software archive is in the 3.71 CDI by default, as on 3.11. 11/29 update: it mounts as `:5` with a card and lists on the recompiled harness, and in Flycast the CDI found it on the CD (`archive: 475776 sectors`) and put Archive on the icon bar. Pac-Mania runs off it into its attract mode. Lemmings didn't: a black screen and ~49,000 data aborts at `0x3400000`, its frame interrupt writing the old Archimedes video chip. 11/29 update: it does now, see Colours, sound and VIDC1 above. Nothing else off the archive has been tried on 3.71, and nothing on a console
- 11/29, the two titles the archive marks as Risc PC versions, on the harness:
  - Lemmings 2 (SA Version) gets through the Psygnosis and DMA Design intros to "Please wait" with no aborts, but hadn't reached its menu by 76s. It ran ~840 billion interpreted instructions in that time, so most likely a busy wait; on the harness that's ~10 minutes of wall time
  - Gods (R-Comp, 2001) shows its credits and the Passwords screen, then stops with "abort on data transfer at &00030594": one write to `0x3400000` from IRQ mode
  - Of note is that 3.71's own page table leaves `0x034xxxxx` unmapped and puts VIDC20 at logical `0x03500000` (`DREAM_L1=1` prints it), so a Risc PC faults on the same write. Open question: whether the kernel's abort handler is meant to translate those old VIDC writes and something in our CPU model breaks that path, or whether these games expect a compatibility module a Risc PC owner would have loaded. 11/29 update: neither, as far as I can tell. `src/rpc/mach.c` now takes those writes as VIDC1 register writes (Colours, sound and VIDC1 above), and Lemmings gets to its title screen. Gods now gets past it to its high score table
  - 11/30 update: the kernel has no VIDC1 emulation of its own. Nothing in the 3.71 ROM compares an address with `0x3400000`, and its data abort handler only fixes up privileged accesses to user memory, so on a real Risc PC these games fault and the shim above is all ours. Of note is that **the Gods that reaches its high score table is the 1992 Krisalis release** off disk 1, which merges into the same folder (`Games.C-M.Gods.!Gods`). The R-Comp version ships as `GODS/zip` for SparkFS or SparkPlug, so it was never on the disc as an app; its `!Gods` has the VIDC1 store patched to a never-executed `f4810000`. The archive build now unpacks it to `Games.C-M.Gods.GODS.!Gods`
  - 11/30 update: unpacked, the R-Comp Gods overflowed the IRQ stack. Its `CPUDetect` tries a UMULL to tell a StrongARM from an ARM610/710 and picks `Gods` or `Gods6`. We ran long multiplies, so it chose the StrongARM build. That build calls helpers with `stmdb sp!,{pc}` then a branch and returns through the saved value, which is right for a StrongARM's pc+8. Our ARM710 saves pc+12, as the real one does, so each return landed in the next routine, which waits for vsync from inside the vsync handler, 47 deep. An ARM710 is v3 and has no long multiplies, but doesn't trap them either ([NetBSD port-arm32, 2001](https://mail-index.netbsd.org/port-arm32/2001/11/01/0004.html) has one giving wrong results on a 710a). So the interpreter and recompiler now run those encodings as MUL/MLA. Nothing in the boot or the `tests/rpc` replays runs one, and rpc-check still passes. Gods now picks `Gods6` and plays level 1 with no aborts
  - Lemmings 2 (SA Version) hasn't been rerun since. If it relies on StrongARM behaviour, it might not run on a 710 either
- No floppy controller is modelled (the Risc PC's is an 82077, not the WD1772 `src/fdc.c` speaks), and the serial and parallel ports read as empty
- Sound goes out as 8-bit log through the same path as 3.11, or 16-bit since 11/29, but nobody has listened to either
- Speed outside the sessions. Anything they never ran is interpreted at ~1.8M instructions/s
- An abort resumes after the first memory access of its block, as on 3.11. Nothing in a normal session aborts, but a Risc PC kernel expects to fix up and retry

11/29 update: `scripts/ship.sh` now traces and recompiles 3.71, builds its ELF and runs `make rpc-check` before it pushes, so a change to the shared code can't break 3.71 unnoticed.

To make more of the OS native, write a script and run `python3 tools/rpcreplay.py tests/rpc/name.script > tests/rpc/name.replay`. The next build traces it.

Open question: is the traced set the right split, or should modules like the Wimp and FileSwitch be compiled whole? I am not strongly-opinionated; traces are cheap to extend and keep the ELF small.

## Next Steps

1. Look at the real screen, try physical keyboard and mouse, and catch the boot hang if it recurs
2. Use more of the card: FileCore in 3.11 tops out near 512MB per disc, so maybe several drives
3. Listen to the sound on a console, and check mode 27 on a TV as well as VGA
4. Network: run `!Ping` and `!Web` on a console without dcload, dial a real DreamPi, try a real W5500, and exercise the socket SWIs from a BASIC program
