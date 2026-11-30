ROM_DIR ?= ../arculator-mac/roms/riscos311
GEN = build/gen
HOSTOBJ = build/host
TRACES = --trace trace/boot

.PHONY: rom gen host dc cdi mkdcdisc clean

# The ROM plus bundled apps. Rebuilt every time, as cheap as checking its inputs.
rom:
	python3 tools/mkapps.py $(ROM_DIR) build

gen: rom
	python3 tools/armxlat.py build/rom.bin $(GEN) $(TRACES) --seeds trace/seeds.txt --ram-words trace/ramwords.txt

XLAT_SRC = $(wildcard $(GEN)/xlat_*.c)
OV_SRC = $(wildcard $(GEN)/ov_*.c)
XLAT_HOST = $(patsubst $(GEN)/%.c,$(HOSTOBJ)/%.o,$(XLAT_SRC) $(OV_SRC))
HOSTCC = clang
HOSTFLAGS = -O1 -g -Isrc -DSTOP_ON_MISS -fno-strict-aliasing -Wno-unused-value -Wno-parentheses-equality

$(HOSTOBJ)/%.o: $(GEN)/%.c src/cpu.h
	@mkdir -p $(HOSTOBJ)
	@$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/mach.o: src/mach.c src/cpu.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/cmos.o: src/cmos.c src/cpu.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/fdc.o: src/fdc.c src/cpu.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/ide.o: src/ide.c src/cpu.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/hdformat.o: src/hdformat.c src/cpu.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/main.o: src/host/main.c src/cpu.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/net.o: src/net.c src/net.h src/print.h src/dreambox.h src/cpu.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/net_sock.o: src/net_sock.c src/net.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/web.o: src/web.c src/web.h src/net.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/print.o: src/print.c src/print.h src/net.h src/web.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/dreambox.o: src/dreambox.c src/dreambox.h src/net.h src/web.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

$(HOSTOBJ)/net_host.o: src/host/net.c src/net.h src/print.h src/dreambox.h src/cpu.h
	@mkdir -p $(HOSTOBJ)
	$(HOSTCC) $(HOSTFLAGS) -c $< -o $@

host: build/archicast-host

build/archicast-host: $(XLAT_HOST) $(HOSTOBJ)/mach.o $(HOSTOBJ)/cmos.o $(HOSTOBJ)/fdc.o $(HOSTOBJ)/ide.o $(HOSTOBJ)/hdformat.o $(HOSTOBJ)/main.o $(HOSTOBJ)/net.o $(HOSTOBJ)/net_sock.o $(HOSTOBJ)/net_host.o $(HOSTOBJ)/web.o $(HOSTOBJ)/print.o $(HOSTOBJ)/dreambox.o
	$(HOSTCC) -o $@ $^

# Harnesses with the ARM interpreter. archicast-interp falls back to it for
# RAM and unrecompiled code; archicast-interpall runs everything through it, ROM too.
# The Dreamcast build carries the ARM interpreter, which anything loaded off a
# disc runs through, including the whole software archive. INTERP= leaves it out.
INTERP ?= 1
INTERP_OBJ = $(filter-out $(HOSTOBJ)/mach.o,$(XLAT_HOST) $(HOSTOBJ)/cmos.o $(HOSTOBJ)/fdc.o $(HOSTOBJ)/ide.o $(HOSTOBJ)/hdformat.o $(HOSTOBJ)/main.o $(HOSTOBJ)/net.o $(HOSTOBJ)/net_sock.o $(HOSTOBJ)/net_host.o $(HOSTOBJ)/web.o $(HOSTOBJ)/print.o $(HOSTOBJ)/dreambox.o)

build/archicast-interp: src/mach.c src/interp.c src/cpu.h $(INTERP_OBJ)
	$(HOSTCC) $(HOSTFLAGS) -O2 -DARM_INTERP -c src/mach.c -o $(HOSTOBJ)/mach_i.o
	$(HOSTCC) $(HOSTFLAGS) -O2 -DARM_INTERP -c src/interp.c -o $(HOSTOBJ)/interp_i.o
	$(HOSTCC) -o $@ $(INTERP_OBJ) $(HOSTOBJ)/mach_i.o $(HOSTOBJ)/interp_i.o

build/archicast-interpall: src/mach.c src/interp.c src/cpu.h $(INTERP_OBJ)
	$(HOSTCC) $(HOSTFLAGS) -O2 -DARM_INTERP -DARM_INTERP_ALL -c src/mach.c -o $(HOSTOBJ)/mach_a.o
	$(HOSTCC) $(HOSTFLAGS) -O2 -DARM_INTERP -DARM_INTERP_ALL -c src/interp.c -o $(HOSTOBJ)/interp_a.o
	$(HOSTCC) -o $@ $(INTERP_OBJ) $(HOSTOBJ)/mach_a.o $(HOSTOBJ)/interp_a.o

# Per-instruction checks of the ARM interpreter, on the host
.PHONY: interp-test
interp-test: build/interp-test
	./build/interp-test

build/interp-test: tests/interp_test.c src/interp.c src/appunit.h src/cpu.h
	@mkdir -p build
	$(HOSTCC) -O1 -g -Isrc -fno-strict-aliasing -Wall -Wno-unused-function -Wno-unknown-pragmas -DARM_INTERP -o $@ tests/interp_test.c

# Dreamcast build; run through scripts/build-dc.sh, which sources the KOS environment.
DCOBJ = build/dc
XLAT_DC = $(patsubst $(GEN)/%.c,$(DCOBJ)/%.o,$(XLAT_SRC))
OV_DC = $(patsubst $(GEN)/%.c,$(DCOBJ)/%.o,$(filter-out $(GEN)/ov_index.c,$(OV_SRC)))
DCFLAGS = $(KOS_CFLAGS) -ffixed-r14 -Os -fno-strict-aliasing -Wno-unused-value -Wno-unused-variable -Isrc

$(DCOBJ)/%.o: $(GEN)/%.c src/cpu.h
	@mkdir -p $(DCOBJ)
	@$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/mach.o: src/mach.c src/cpu.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -O2 $(if $(HW_LOG),-DHW_LOG) $(if $(INTERP),-DARM_INTERP) $(if $(HW_NO_NET),-DHW_NO_NET) -c $< -o $@

$(DCOBJ)/interp.o: src/interp.c src/cpu.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -O2 $(if $(HW_LOG),-DHW_LOG) $(if $(HW_PERF),-DHW_PERF=$(HW_PERF)) -c $< -o $@

# The build options are baked into these objects, so a change of options has to
# rebuild them even though the sources did not change: a mach.o compiled without
# ARM_INTERP next to a fresh interp.o leaves the image unable to run disc software.
DC_OPTS = $(DCOBJ)/opts.$(INTERP).$(HW_LOG).$(HW_NO_SD).$(HW_NO_NET).$(HW_REPLAY).$(HW_DUMP).$(HW_AUTOFORMAT).$(HW_PERF)
$(DC_OPTS):
	@mkdir -p $(DCOBJ)
	@rm -f $(DCOBJ)/opts.*
	@touch $@
$(DCOBJ)/mach.o $(DCOBJ)/main.o $(DCOBJ)/interp.o: $(DC_OPTS)

$(DCOBJ)/cmos.o: src/cmos.c src/cpu.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/fdc.o: src/fdc.c src/cpu.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/ide.o: src/ide.c src/cpu.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/hdformat.o: src/hdformat.c src/cpu.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/main.o: src/dc/main.c src/cpu.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) $(if $(INTERP),-DARM_INTERP) $(if $(HW_NO_SD),-DHW_NO_SD) $(if $(HW_AUTOFORMAT),-DHW_AUTOFORMAT) $(if $(HW_LOG),-DHW_LOG '-DPC_ROOT="$(CURDIR)/build/disc"') $(if $(HW_REPLAY),-DHW_REPLAY -Ibuild) $(if $(HW_DUMP),-DHW_DUMP) $(if $(HW_PERF),-DHW_PERF=$(HW_PERF)) -c $< -o $@

$(DCOBJ)/net.o: src/net.c src/net.h src/print.h src/web.h src/dreambox.h src/cpu.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/net_sock.o: src/net_sock.c src/net.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/web.o: src/web.c src/web.h src/net.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/print.o: src/print.c src/print.h src/net.h src/web.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/dreambox.o: src/dreambox.c src/dreambox.h src/net.h src/web.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -c $< -o $@

$(DCOBJ)/tls.o: src/dc/tls.c src/web.h src/net.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -I$(KOS_PORTS)/include -c $< -o $@

$(DCOBJ)/net_dc.o: src/dc/net.c src/net.h src/print.h src/dreambox.h
	@mkdir -p $(DCOBJ)
	$(KOS_CC) $(DCFLAGS) -I$(KOS_BASE)/addons/include -c $< -o $@

$(DCOBJ)/images.o: src/dc/images.S assets/cmos.bin
	@mkdir -p $(DCOBJ)
	$(KOS_CC) -c $< -o $@

dc: build/archicast.elf $(OV_DC)

build/archicast.elf: $(XLAT_DC) $(DCOBJ)/mach.o $(DCOBJ)/cmos.o $(DCOBJ)/fdc.o $(DCOBJ)/ide.o $(DCOBJ)/hdformat.o $(DCOBJ)/main.o $(DCOBJ)/images.o $(DCOBJ)/net.o $(DCOBJ)/net_sock.o $(DCOBJ)/net_dc.o $(DCOBJ)/web.o $(DCOBJ)/print.o $(DCOBJ)/dreambox.o $(DCOBJ)/tls.o $(if $(INTERP),$(DCOBJ)/interp.o)
	kos-cc -o $@ $^ -lppp -lmbedtls -lmbedx509 -lmbedcrypto -Wl,--wrap=realloc -Wl,-Map,build/archicast.map

# The Archimedes software archive as an ADFS hard disc, streamed off the CD.
# Downloads are cached under /tmp/archimedes-archive, so only the first build is slow.
# One source is 7z: with no 7z tool, py7zr goes into build/pydeps, not the system.
build/archive.hd: tools/archive-hd.py tools/adfs.py
	@command -v 7zz >/dev/null || command -v 7z >/dev/null || PYTHONPATH=build/pydeps python3 -c 'import py7zr' 2>/dev/null || \
		python3 -m pip install -q --target build/pydeps py7zr || true
	PYTHONPATH=build/pydeps python3 tools/archive-hd.py $@

# Disc image tool, vendored under tools/mkdcdisc (see tools/mkdcdisc/VENDOR.md).
# Built with the host compiler, so run this before sourcing the KOS environment.
MKDCDISC_SRC = tools/mkdcdisc
MKDCDISC_BUILD = build/mkdcdisc
MKDCDISC_BIN = $(MKDCDISC_BUILD)/mkdcdisc

mkdcdisc: $(MKDCDISC_BIN)

$(MKDCDISC_BIN): $(MKDCDISC_SRC)/meson.build $(MKDCDISC_SRC)/meson_options.txt $(shell find $(MKDCDISC_SRC)/src -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.include' -o -name '*.in' \))
	@mkdir -p build
	@[ -f $(MKDCDISC_BUILD)/build.ninja ] || meson setup $(MKDCDISC_BUILD) $(MKDCDISC_SRC)
	meson compile -C $(MKDCDISC_BUILD)

# --- RISC OS 3.70 and 3.71 ---
# These need a Risc PC: src/rpc/mach.c replaces src/mach.c, and the rest is shared.
# RPC_VER picks the ROM. scripts/build-dc37.sh and scripts/run37.sh drive these.
RPC_VER ?= 371
RPC_ROM_DIR ?= roms/riscos$(RPC_VER)
RPC_DIR = build/rpc$(RPC_VER)
RPC_GEN = $(RPC_DIR)/gen
RPC_HOSTOBJ = build/rpc-host
RPC_FLAGS = $(RPC_DEBUG) -O2 -g -Isrc -DMACH_RPC -DARM_INTERP -DSTOP_ON_MISS -fno-strict-aliasing -Wall -Wno-unused-function -Wno-unknown-pragmas
RPC_SHARED = cmos ide hdformat net net_sock web print dreambox
RPC_COMMON_OBJ = $(RPC_HOSTOBJ)/main.o $(RPC_HOSTOBJ)/net_host.o $(patsubst %,$(RPC_HOSTOBJ)/%.o,$(RPC_SHARED))
RPC_REPLAYS = $(wildcard tests/rpc/*.replay)
.PHONY: rpc-rom rpc-trace rpc-gen rpc-host rpc-dc rpc-check

$(RPC_HOSTOBJ)/%_a.o: src/rpc/%.c src/cpu.h
	@mkdir -p $(RPC_HOSTOBJ)
	$(HOSTCC) $(RPC_FLAGS) -DARM_INTERP_ALL -c $< -o $@

$(RPC_HOSTOBJ)/%_a.o: src/%.c src/cpu.h src/appunit.h
	@mkdir -p $(RPC_HOSTOBJ)
	$(HOSTCC) $(RPC_FLAGS) -DARM_INTERP_ALL -c $< -o $@

$(RPC_HOSTOBJ)/%.o: src/rpc/%.c src/cpu.h
	@mkdir -p $(RPC_HOSTOBJ)
	$(HOSTCC) $(RPC_FLAGS) -c $< -o $@

$(RPC_HOSTOBJ)/%.o: src/%.c src/cpu.h src/appunit.h
	@mkdir -p $(RPC_HOSTOBJ)
	$(HOSTCC) $(RPC_FLAGS) -c $< -o $@

$(RPC_HOSTOBJ)/main.o: src/host/main.c src/cpu.h
	@mkdir -p $(RPC_HOSTOBJ)
	$(HOSTCC) $(RPC_FLAGS) -c $< -o $@

$(RPC_HOSTOBJ)/net_host.o: src/host/net.c src/net.h src/cpu.h
	@mkdir -p $(RPC_HOSTOBJ)
	$(HOSTCC) $(RPC_FLAGS) -c $< -o $@

# The whole ROM through the ARM interpreter. It is the reference the recompiled
# build is checked against, and its runs are where the recompiler's traces come from.
build/archicast37-interp: $(RPC_HOSTOBJ)/mach_a.o $(RPC_HOSTOBJ)/interp_a.o $(RPC_HOSTOBJ)/nogen.o $(RPC_COMMON_OBJ)
	$(HOSTCC) -o $@ $^

# The ROM, downloaded if it is not there, with the DreamApps module and the app pack
rpc-rom:
	@mkdir -p $(RPC_DIR)
	python3 tools/mkapps.py $(RPC_ROM_DIR) $(RPC_DIR) --machine=rpc

# What a boot and each replay under tests/rpc execute, for the recompiler. Every
# run gets a blank card, as the replays expect its icon on the icon bar.
RPC_BOOT_SECONDS ?= 25
RPC_RUN = DREAM_HD_NEW=1 DREAM_HD=$(RPC_DIR)/test-hd.img
rpc-trace: rpc-rom build/archicast37-interp
	$(RPC_RUN) DREAM_TRACE_FRESH=1 DREAM_TRACE_OUT=$(RPC_DIR)/boot ./build/archicast37-interp $(RPC_DIR)/rom.bin assets/cmos37.bin $(RPC_BOOT_SECONDS) $(RPC_DIR)/trace.ppm 2>&1 | grep -E "^trace|^stopped"
	@for r in $(RPC_REPLAYS); do \
		s=$$(awk '$$1+0 > m {m = $$1+0} END {print int(m) + 3}' $$r); \
		$(RPC_RUN) DREAM_TRACE_OUT=$(RPC_DIR)/boot DREAM_REPLAY=$$r ./build/archicast37-interp $(RPC_DIR)/rom.bin assets/cmos37.bin $$s $(RPC_DIR)/trace.ppm 2>&1 | grep -E "^trace" | sed "s|^|$$r: |"; \
	done

# Every replay on the recompiled harness against the all-interpreted one: the
# screen sums at each shot have to be the same, bar shots named with "play",
# which catch a game mid run, where the two builds' timing differs
rpc-check: build/archicast37-interp $(RPC_DIR)/archicast-host
	@fail=0; for r in $(RPC_REPLAYS); do \
		s=$$(awk '$$1+0 > m {m = $$1+0} END {print int(m) + 3}' $$r); \
		a=$$($(RPC_RUN) DREAM_REPLAY=$$r ./build/archicast37-interp $(RPC_DIR)/rom.bin assets/cmos37.bin $$s /dev/null 2>&1 | grep "sum=" | grep -v play | grep -oE "sum=[0-9A-F]+" | tr '\n' ' '); \
		b=$$($(RPC_RUN) DREAM_REPLAY=$$r $(RPC_DIR)/archicast-host $(RPC_DIR)/rom.bin assets/cmos37.bin $$s /dev/null 2>&1 | grep "sum=" | grep -v play | grep -oE "sum=[0-9A-F]+" | tr '\n' ' '); \
		if [ -n "$$a" ] && [ "$$a" = "$$b" ]; then echo "ok $$r $$a"; else echo "FAIL $$r: interpreted $$a recompiled $$b"; fail=1; fi; \
	done; exit $$fail

rpc-gen: rpc-trace
	python3 tools/armxlat.py $(RPC_DIR)/rom.bin $(RPC_GEN) --machine rpc --trace $(RPC_DIR)/boot

RPC_XLAT_SRC = $(wildcard $(RPC_GEN)/xlat_*.c)
# Bundled app units: linked in on the harness, overlays from disc on the console
RPC_OV_SRC = $(wildcard $(RPC_GEN)/ov_*.c)
RPC_XLAT_HOST = $(patsubst $(RPC_GEN)/%.c,$(RPC_DIR)/host/%.o,$(RPC_XLAT_SRC) $(RPC_OV_SRC))

$(RPC_DIR)/host/%.o: $(RPC_GEN)/%.c src/cpu.h
	@mkdir -p $(RPC_DIR)/host
	@$(HOSTCC) -O1 -g -Isrc -DMACH_RPC -fno-strict-aliasing -Wno-unused-value -Wno-parentheses-equality -c $< -o $@

# Recompiled ROM code, with the interpreter for everything the trace never ran
rpc-host: $(RPC_DIR)/archicast-host

$(RPC_DIR)/archicast-host: $(RPC_XLAT_HOST) $(RPC_HOSTOBJ)/mach.o $(RPC_HOSTOBJ)/interp.o $(RPC_COMMON_OBJ)
	$(HOSTCC) -o $@ $^

# Dreamcast build; run through scripts/build-dc37.sh, which sources the KOS environment.
# The whole ROM and 4MB of RAM fit in memory beside the native code, so nothing streams.
RPC_DCOBJ = $(RPC_DIR)/dc
RPC_DCFLAGS = $(DCFLAGS) -DMACH_RPC -DRAM_SIZE=0x400000u -DARM_INTERP $(if $(HW_LOG),-DHW_LOG) $(if $(HW_NO_NET),-DHW_NO_NET)
RPC_XLAT_DC = $(patsubst $(RPC_GEN)/%.c,$(RPC_DCOBJ)/%.o,$(RPC_XLAT_SRC))
RPC_OV_DC = $(patsubst $(RPC_GEN)/%.c,$(RPC_DCOBJ)/%.o,$(filter-out $(RPC_GEN)/ov_index.c,$(RPC_OV_SRC)))

$(RPC_DCOBJ)/%.o: $(RPC_GEN)/%.c src/cpu.h
	@mkdir -p $(RPC_DCOBJ)
	@$(KOS_CC) $(RPC_DCFLAGS) -c $< -o $@

$(RPC_DCOBJ)/mach.o: src/rpc/mach.c src/cpu.h
	@mkdir -p $(RPC_DCOBJ)
	$(KOS_CC) $(RPC_DCFLAGS) -O2 -c $< -o $@

$(RPC_DCOBJ)/interp.o: src/interp.c src/cpu.h src/appunit.h
	@mkdir -p $(RPC_DCOBJ)
	$(KOS_CC) $(RPC_DCFLAGS) -O2 -c $< -o $@

$(RPC_DCOBJ)/main.o: src/dc/main.c src/cpu.h
	@mkdir -p $(RPC_DCOBJ)
	$(KOS_CC) $(RPC_DCFLAGS) $(if $(HW_NO_SD),-DHW_NO_SD) $(if $(HW_AUTOFORMAT),-DHW_AUTOFORMAT) $(if $(HW_LOG),'-DPC_ROOT="$(CURDIR)/$(RPC_DIR)/disc"') $(if $(HW_REPLAY),-DHW_REPLAY -I$(RPC_DIR)) $(if $(HW_DUMP),-DHW_DUMP) -c $< -o $@

$(RPC_DCOBJ)/images.o: src/dc/images.S assets/cmos37.bin
	@mkdir -p $(RPC_DCOBJ)
	$(KOS_CC) -DMACH_RPC -c $< -o $@

$(RPC_DCOBJ)/tls.o: src/dc/tls.c src/web.h src/net.h
	@mkdir -p $(RPC_DCOBJ)
	$(KOS_CC) $(RPC_DCFLAGS) -I$(KOS_PORTS)/include -c $< -o $@

$(RPC_DCOBJ)/net_dc.o: src/dc/net.c src/net.h src/print.h src/dreambox.h
	@mkdir -p $(RPC_DCOBJ)
	$(KOS_CC) $(RPC_DCFLAGS) -I$(KOS_BASE)/addons/include -c $< -o $@

$(RPC_DCOBJ)/%.o: src/%.c src/cpu.h
	@mkdir -p $(RPC_DCOBJ)
	$(KOS_CC) $(RPC_DCFLAGS) -c $< -o $@

# Options are baked into these objects, so a change of options rebuilds them
RPC_DC_OPTS = $(RPC_DCOBJ)/opts.$(HW_LOG).$(HW_NO_SD).$(HW_NO_NET).$(HW_REPLAY).$(HW_DUMP).$(HW_AUTOFORMAT)
$(RPC_DC_OPTS):
	@mkdir -p $(RPC_DCOBJ)
	@find $(RPC_DCOBJ) -name 'opts.*' -delete
	@touch $@
$(RPC_DCOBJ)/mach.o $(RPC_DCOBJ)/main.o $(RPC_DCOBJ)/interp.o: $(RPC_DC_OPTS)

rpc-dc: $(RPC_DIR)/archicast.elf $(RPC_OV_DC)

$(RPC_DIR)/archicast.elf: $(RPC_XLAT_DC) $(RPC_DCOBJ)/mach.o $(RPC_DCOBJ)/interp.o $(RPC_DCOBJ)/main.o $(RPC_DCOBJ)/images.o $(RPC_DCOBJ)/tls.o $(RPC_DCOBJ)/net_dc.o $(patsubst %,$(RPC_DCOBJ)/%.o,$(RPC_SHARED))
	kos-cc -o $@ $^ -lppp -lmbedtls -lmbedx509 -lmbedcrypto -Wl,--wrap=realloc -Wl,-Map,$(RPC_DIR)/archicast.map

clean:
	rm -rf build
