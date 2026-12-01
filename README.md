# Archicast

RISC OS 3.11 running natively on the Sega Dreamcast, built on KallistiOS. RISC OS 3.71 runs too, though it has had much less time on real hardware; see [RISC OS 3.71](#risc-os-371-experiment).

**RISC OS itself is not emulated, and there is no JIT.** The Acorn ROM is ARM code with no public source, so a tool recompiles it ahead of time into C and then SH-4. The ELF holds the native code, and the original hardware pokes land in native drivers.

It's also backward compatible with real Archimedes software. The ROM and bundled apps run as native SH-4, and anything without a recompiled block drops into a built-in ARM interpreter, with nothing for the user to launch or configure. Original binaries run unmodified from their disk images, and their RISC OS calls still land in the native ROM. The archive disc carries 261 titles this way.  

The split pays off in performance: the OS and anything built into the image run as native SH-4, while legacy software still works through the interpreter.

<table>
  <tr>
    <td><img src="docs/desktop-apps.png" alt="RISC OS desktop with the Apps folder and the !Chars window open"></td>
    <td><img src="docs/draw.png" alt="!Draw with a drawing and its menu open"></td>
  </tr>
  <tr>
    <td><img src="docs/web.png" alt="The !Web browser on its home page"></td>
    <td><img src="docs/lander.png" alt="Lander, with the terrain in view"></td>
  </tr>
  <tr>
    <td><img src="docs/pendown.png" alt="Pen Down 1.72 with a short document open"></td>
    <td><img src="docs/populous.png" alt="Populous, with two walkers on the land"></td>
  </tr>
</table>

## Status

- **Runs on a real Dreamcast**: boots to the desktop in ~20s
- **Display**: the desktop runs in mode 27, a true 640x480 in 16 colours. Lower resolution modes, like Lander's, are stretched to fit
- **Sound** plays through the AICA, covering beeps, BASIC's `SOUND` and anything else using the RISC OS sound system
- **Storage**: an SD card on the serial port adapter becomes a usable ADFS hard disc at `:4`, up to ~476MB, and saves survive power off. **Formatting erases the whole card**; the first boot asks first (A/Y to format, B/N to skip). With no card, saves go to floppy `:0` and are lost at power off
- **Software archive**: 261 Archimedes games, apps, demos and compilations from archive.org, on a read-only virtual hard disc called `Archive` at `:4`, or `:5` with an SD card. They run through an interpreter. About a dozen have been tested, including Lemmings, Elite, Populous and Maestro; the rest are untested. Anything that needs its floppy or checks copy protection won't run.
- **!Find** in the Apps folder searches the archive by full title, app and filename, then walks the SD card and floppy. Double click a result to open its folder and run it, or tick Apps and games only to leave out plain files. It stays on the icon bar until you quit it from the icon's menu
- **Apps folder**: `!Draw`, `!Paint`, Lander, Tertis (SICK, 1993) and Logo, a turtle graphics language with six demos. Lander holds 25 frames/s on the console.
- **Network**: `!Ping` and `!NetSetup`. A Broadband or LAN Adapter comes up by itself with DHCP; the modem (DreamPi) and W5500 are picked in `!NetSetup`.
- **Web**: `!Web` is a small text browser with HTTP, HTTPS, forms and search. Google, DuckDuckGo, Hacker News and Wikipedia work in Flycast, and real sites have loaded on a console. HTTPS is encrypted but certificates are not verified, so don't use it for anything private
- **Dreambox**: a network drive on [dcvmu.com](https://dcvmu.com). Open `!Dreambox` in Apps to put it on the icon bar, and save into it from anything; files can be up/downloaded on the website under Account, Archicast. The first time it shows a code to type on the website, so no password goes in on the console
- **Clock**: the date and time come from the Dreamcast's own clock, as set in its BIOS menu, so `*Time`, `!Alarm` and file dates are right. Setting the clock from RISC OS moves the console's too. `!NetTime` in Apps sets both from a network time server: fill in your offset from UTC (`-8` for California) and click Set clock
- **Printing**: `!NetPrint` prints to an AirPrint printer over the network, from `!Edit`, `!Draw` and anything else using the RISC OS printer drivers. 300dpi black and white, and you type in the printer's address. A real Brother HL-L2305 has successfully printed! See [docs/printing.md](docs/printing.md)

## Build

You need your own RISC OS 3.11 ROM. It is never committed. Default location is `../arculator-mac/roms/riscos311`; override with `ROM_DIR`.

The directory needs these four 512KB chip dumps, named exactly as shown (`IC26.rom` really is lower case):

| File | Size (bytes) | CRC32 | SHA-1 |
| --- | --- | --- | --- |
| `IC24.ROM` | 524288 | `c1adde84` | `12d060e0401dd0523d44453f947bdc55dd2c3240` |
| `IC25.ROM` | 524288 | `15d89664` | `78f5d0e6f1e8ee603317807f53ff8fe65a3b3518` |
| `IC26.rom` | 524288 | `a81ceb7c` | `46b870876bc1f68f242726415f0c49fef7be0c72` |
| `IC27.ROM` | 524288 | `707b0c6c` | `345199a33fed23996374b9db8170a52ab63f0380` |

If any are missing, the build downloads RISC OS 3.11 from [archive.org](https://archive.org/details/RISC-OS-ROM-collection), checks the hashes and splits it into `ROM_DIR`. To do the same by hand:

```bash
curl -L -o ROM311 "https://archive.org/download/RISC-OS-ROM-collection/ROMS.rar/ROMS%2F1.%20Major%2FROM311"
```

```bash
for i in 0 1 2 3; do f=IC$((24+i)).ROM; [ $i = 2 ] && f=IC26.rom; dd if=ROM311 of="$ROM_DIR/$f" bs=524288 skip=$i count=1; done
```

The first build downloads two bundled apps (Tertis and Lander) from GitHub into `build/upstream/` and checks them against pinned hashes.

Host tools: KallistiOS, Python 3, meson, ninja, pkg-config and libisofs (`brew install meson ninja pkg-config libisofs`). The disc-image tool mkdcdisc is vendored under [tools/mkdcdisc](tools/mkdcdisc/VENDOR.md) and built into `build/mkdcdisc/` on first run; set `MKDCDISC` to use another binary.

```bash
scripts/build-dc.sh
```

The first build downloads ~600MB of archive software from archive.org, several files at a time. The downloads and the finished image are cached under `/tmp/archimedes-archive`, so later builds, other checkouts included, just copy it. To leave it out, pass `--include-archive-software off`.


## Run in Flycast emulator

```bash
scripts/run-flycast.sh
```

`scripts/stop-flycast.sh` stops only the instance this checkout launched.

Controls: mouse left/right/middle are Select/Menu/Adjust. On a controller, stick or D-pad moves the pointer, A/B/X are Select/Menu/Adjust, Start is Escape and Y is Return.


## RISC OS 3.71 (experiment)

<table>
  <tr>
    <td><img src="docs/riscos371-flycast.png" alt="RISC OS 3.71 in Flycast, with !Ping getting replies and !Web behind it"></td>
    <td><img src="docs/riscos371-colours.png" alt="The 3.71 desktop in 32 thousand colours, with the Display Manager open"></td>
  </tr>
  <tr>
    <td><img src="docs/riscos371-lemmings.png" alt="Lemmings' title screen on RISC OS 3.71"></td>
    <td><img src="docs/riscos371-gods.png" alt="Gods' high score table on RISC OS 3.71"></td>
  </tr>
</table>

Boots to the desktop in Flycast in ~27s, and on a real Dreamcast under dcload in ~35s, where it read an SD card and pinged the gateway. **Still a PoC**: five scripted console runs, which wrote to the SD card and drew in 16 and 32 bit colour, but nothing by hand yet.

- **Hard disc**: an SD card is ADFS `:4`, as on 3.11, and the software archive mounts beside it
- **Network**: comes up by itself with a Broadband Adapter
- **Apps**: all ten bundled apps are in Apps, Lander and Tertis included, the games as native code like on 3.11. Each has been run against its test server or played on the harness; on hardware only Ping has, so far
- **Colours**: the desktop starts in 32 thousand colours at 640x480. 16 million work up to 640x352, as well as the usual 256 and fewer. Pick them in the Display Manager on the icon bar, or with `*WimpMode`, e.g. `*WimpMode 27` for 3.11's 16 colour desktop. A Risc PC with no VRAM won't give a 640x480 screen 16 million colours
- **Sound**: 16-bit stereo, at any of the 21 rates up to 50kHz. `*Configure SoundSystem 8bit` and a reset goes back to 3.11's 8-bit sound until power off
- **Archimedes games**: ones that set their colours on the old video chip have those writes taken across to the new one, so Lemmings and Gods run. Pac-Mania does too
- **Not there**: the floppy
- **Speed**: ROM code that the scripted sessions under `tests/rpc` exercise is native (~96% of those sessions). Anything they never touched is interpreted

3.7 only runs on a Risc PC, so it has its own machine layer, [src/rpc/mach.c](src/rpc/mach.c). The recompiler, interpreter, clock chip, IDE driver, network stack, bundled apps and both platforms are the same code as 3.11. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#risc-os-371).

```bash
scripts/build-dc37.sh
```

```bash
scripts/run-flycast37.sh
```

The ROM goes in `roms/riscos371/ROM371` (4194304 bytes, SHA-1 `c5fe0645e48894fb4b245abeefdc9a65d659af59`), and is downloaded from the same archive.org collection if missing. The software archive is included by default, as on 3.11; `--include-archive-software off` leaves it out.

## Update a GDEMU SD card

```bash
scripts/update-sd.sh
```

Finds the card (a mounted volume with "dreamcast" in its name, or pass its path), rebuilds whichever of the 3.11 and 3.71 discs are already on it, and copies each new CDI over the old one in the same folder. Discs not on the card aren't added. `-n` shows what it found without building, `-s` skips the recompile, `-a off` leaves out the archive. macOS only.

## Further reading

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for how it works and how to test it.
