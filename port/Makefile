# ---------------------------------------------------------------------------
# The 3DS port, from the generated headers to the Homebrew Launcher's .3dsx.
#
#   export DEVKITPRO=/path/to/devkitPro
#   make -C port TARGET=3ds -j8            the program
#   make -C port TARGET=3ds pak ROM=...    the data pack (your own ROM)
#
# The libraries are built before the game and the program, in this order:
# NitroSDK, NitroSystem, TwlSDK, the game's other libraries, then the game.
#
# The data pack is private: it is made from the player's own cartridge, and
# is never committed or uploaded. See docs/3ds-port.md.
# ---------------------------------------------------------------------------

TARGET ?= 3ds
PORT   := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
ROOT   := $(abspath $(PORT)/..)
BUILD  := $(PORT)/build/$(TARGET)
GEN    := $(BUILD)/gen

ROM        ?=
BUILD_ID   ?= black2-nitrofs-1
DATA_PACK  ?= $(PORT)/build/pak/data
PAK_OUTPUT ?= $(PORT)/build/pak/$(BUILD_ID).pak

ifeq ($(TARGET),host)
PROGRAM_DESC := the game's library (the program runs on the 3DS)
else
PROGRAM_DESC := $(BUILD)/game/Black-And-White-2-3DS.3dsx
endif

.PHONY: all program libs gen pak stage clean

all: program

# The headers the game's C includes, and the DSP images TwlSDK embeds. The
# DSP images are zeros until the real arm9i extraction is wired in; the
# camera is unreachable in DS mode, so nothing plays them. The stamp keeps a
# build from regenerating (and so recompiling everything) when nothing that
# feeds the generators changed.
GEN_STAMP := $(GEN)/.headers
GEN_DEPS := $(wildcard $(ROOT)/generated/*.txt) \
            $(shell find $(ROOT)/res/text -name '*.txt' 2>/dev/null | sort) \
            $(PORT)/tools/gen_headers.py $(PORT)/tools/extract_rom_blobs.py \
            $(ROOT)/tools/data/gen_constants.py \
            $(ROOT)/tools/text/text_ids.py $(ROOT)/tools/text/pms_words.py

gen: $(GEN_STAMP)

$(GEN_STAMP): $(GEN_DEPS)
	@python3 $(PORT)/tools/gen_headers.py $(GEN)
	@python3 $(PORT)/tools/extract_rom_blobs.py --zeros $(GEN)
	@touch $@

libs: gen
	+$(MAKE) -C $(PORT)/nitro TARGET=$(TARGET)
	+$(MAKE) -C $(PORT)/nnsys TARGET=$(TARGET)
	+$(MAKE) -C $(PORT)/twl TARGET=$(TARGET)
	+$(MAKE) -C $(PORT)/libs TARGET=$(TARGET)
	+$(MAKE) -C $(PORT)/game TARGET=$(TARGET)

program: libs
ifeq ($(TARGET),3ds)
	+$(MAKE) -C $(PORT)/game TARGET=$(TARGET) program
	@echo "built $(PROGRAM_DESC)"
else
	@echo "built $(PROGRAM_DESC)"
endif

# The player's own ROM, read but never changed: NitroFS unpacked into a
# private folder, then packed, its manifest next to it for the program.
pak:
	@if [ -z "$(ROM)" ]; then echo "Set ROM to your own Black 2 or White 2 .nds"; exit 1; fi
	python3 $(PORT)/builder/verify_rom.py "$(ROM)"
	rm -rf "$(DATA_PACK)"
	python3 $(PORT)/builder/extract_rom.py "$(ROM)" -o "$(DATA_PACK)"
	python3 $(PORT)/builder/pack.py "$(DATA_PACK)" -o "$(PAK_OUTPUT)" \
		--build-id "$(BUILD_ID)" --rom "$(ROM)"
	cp "$(DATA_PACK)/manifest.json" "$(dir $(PAK_OUTPUT))manifest.json"
	@echo "data pack: $(PAK_OUTPUT) (and its manifest.json)"

# What goes on the SD card, in the layout the program looks for:
#   sdmc:/3ds/Black-And-White-2-3DS/Black-And-White-2-3DS.3dsx
#   sdmc:/3ds/Black-And-White-2-3DS/black2-nitrofs-1.pak
#   sdmc:/3ds/Black-And-White-2-3DS/manifest.json
STAGE := $(PORT)/build/sd
stage:
	@test -f "$(PORT)/build/$(TARGET)/game/Black-And-White-2-3DS.3dsx" || \
		{ echo "Build the program first: make -C port TARGET=3ds -j8"; exit 1; }
	@test -f "$(PAK_OUTPUT)" || \
		{ echo "Make the data pack first: make -C port TARGET=3ds pak ROM=..."; exit 1; }
	@test -f "$(dir $(PAK_OUTPUT))manifest.json" || \
		{ echo "manifest.json is missing next to $(PAK_OUTPUT)"; exit 1; }
	@mkdir -p "$(STAGE)/3ds/Black-And-White-2-3DS"
	cp "$(PORT)/build/$(TARGET)/game/Black-And-White-2-3DS.3dsx" "$(STAGE)/3ds/Black-And-White-2-3DS/Black-And-White-2-3DS.3dsx"
	cp "$(PAK_OUTPUT)" "$(STAGE)/3ds/Black-And-White-2-3DS/black2-nitrofs-1.pak"
	cp "$(dir $(PAK_OUTPUT))manifest.json" "$(STAGE)/3ds/Black-And-White-2-3DS/"
	@echo "copy the contents of $(STAGE) to the SD card's root:"
	@find "$(STAGE)" -type f -printf '  %P (%s bytes)\n' | sort

clean:
	rm -rf $(PORT)/build/$(TARGET)
