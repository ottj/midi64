# midi64 -- MIDI playback for the Nintendo 64
#
#   make            build the demo ROM (midi64demo.z64)
#   make host       build tools/render, the host-side WAV renderer
#   make test       run the host test suite (pitch, mutation, corpus sweep)
#   make clean
#
# The demo ROM packs whatever .mid files are in testdata/ into its filesystem.
# That corpus is CC0 and committed, so a fresh clone builds a ROM with music in
# it. Add your own files there and they get packed too.

BUILD_DIR = build
include $(N64_INST)/include/n64.mk

N64_CFLAGS += -Iinclude -Isrc

# The engine core. mixer_glue.c compiles to nothing off-target: its whole body
# is inside #ifdef N64, so the same list works for both builds.
CORE_SRC = src/midi64.c src/smf.c src/seq.c src/synth.c src/patches.c src/bank.c \
           src/rsp_synth.c
N64_SRC  = $(CORE_SRC) src/mixer_glue.c demo/main.c
# The RSP synth's ucode (n64.mk assembles rsp*.S as RSP code).
N64_ASM  = src/rsp_midi64.S
N64_OBJS = $(N64_SRC:%.c=$(BUILD_DIR)/%.o) $(N64_ASM:%.S=$(BUILD_DIR)/%.o)

# --------------------------------------------------------------- ROM target --

# The DFS root is assembled under build/ rather than being a checked-in
# directory, so that testdata/ stays the single place songs live.
FS_ROOT = $(BUILD_DIR)/fs
N64_MKDFS_ROOT = $(FS_ROOT)

all: midi64demo.z64

# Populated by a shell loop rather than a pattern rule with $(wildcard) as
# prerequisites, because make cannot express a prerequisite whose name contains
# a space and the reference corpus is full of them ("01. Battle Theme MIDI.mid").
# Spaces are also squeezed out of the packed names so the on-cart paths stay
# easy to type. The rule is unconditional; mkdfs on 300 KB is not worth the
# staleness tracking.
# An instrument bank is packed only if you point SOUNDFONT at an .sf2:
#
#   make SOUNDFONT=~/soundfonts/Aspirin.sf2
#
# No soundfont is committed -- they are large, and several common ones are
# hardware ROM dumps that are not redistributable whatever their filename
# suggests. See docs/BANK.md. Without one the ROM still builds and plays
# through the procedural synth.
SOUNDFONT ?=
BANK_GAIN ?= 1.8
BANK_RATE ?= 22050
BANK_BITS ?= 8

.PHONY: bank
bank:
ifneq ($(SOUNDFONT),)
	@mkdir -p $(FS_ROOT)
	@python3 tools/mkbank.py "$(SOUNDFONT)" -o $(FS_ROOT)/bank.bank64 	    --rate $(BANK_RATE) --bits $(BANK_BITS) --gain $(BANK_GAIN)
endif

.PHONY: fsroot
fsroot: bank
	@mkdir -p $(FS_ROOT)
	@rm -f $(FS_ROOT)/*.mid
	@count=0; \
	for f in testdata/*.mid; do \
	    [ -e "$$f" ] || continue; \
	    cp "$$f" "$(FS_ROOT)/$$(basename "$$f" | tr ' ' '_')"; \
	    count=$$((count+1)); \
	done; \
	if [ $$count -eq 0 ]; then \
	    echo "  [FS] warning: no .mid files in testdata/, the ROM will have no songs"; \
	else \
	    echo "  [FS] packed $$count songs"; \
	fi

$(BUILD_DIR)/midi64demo.dfs: fsroot

$(BUILD_DIR)/midi64demo.elf: $(N64_OBJS)

midi64demo.z64: N64_ROM_TITLE = "midi64 demo"
midi64demo.z64: $(BUILD_DIR)/midi64demo.dfs

# -------------------------------------------------------------- host target --

# Deliberately the same sources, not a reimplementation: a bug found on the host
# is a bug on hardware. -Werror here too, because the N64 build has it and a
# warning that only shows up under mips64-elf is a warning found too late.
HOST_CC     ?= cc
HOST_CFLAGS ?= -O2 -std=c11 -Wall -Wextra -Werror -Iinclude -Isrc

host: $(BUILD_DIR)/render

$(BUILD_DIR)/render: tools/render.c $(CORE_SRC) include/midi64.h src/midi64_internal.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ tools/render.c $(CORE_SRC) -lm

# The RSP backend's arithmetic against the CPU render, through a C model of
# the ucode (the ucode itself is checked on target: see docs/PERF.md).
$(BUILD_DIR)/rsptest: tools/rsptest.c $(CORE_SRC) include/midi64.h src/midi64_internal.h src/rsp_synth.h src/rsp_midi64.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ tools/rsptest.c $(CORE_SRC) -lm

rsptest: $(BUILD_DIR)/rsptest
	@$(BUILD_DIR)/rsptest testdata/*.mid

test: host rsptest
	@tools/hosttest.sh $(BUILD_DIR)/render

clean:
	rm -rf $(BUILD_DIR) midi64demo.z64

-include $(wildcard $(BUILD_DIR)/*.d) $(wildcard $(BUILD_DIR)/*/*.d)

.PHONY: all clean host test rsptest
