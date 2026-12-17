# ---------------------------------------------------------------------------
# The game: every C file of the decompilation, compiled with GCC for the port,
# and the 3DS program that runs it.
#
#   make -C port TARGET=3ds program   build/3ds/game/Black-And-White-2-3DS.3dsx
#   make -C port TARGET=host          compile the game for a PC (library only)
#
# The game's own entry point is main() in src/system/main.c; it is compiled
# as BW2Main so that the app's main can call it.
#
# Overlays are part of the program: the table generator (tools/
# game_overlays.py) writes each overlay's data bounds, and every source that
# belongs to an overlay has its .data and .bss sections renamed so the
# overlay loader can reset them.
# ---------------------------------------------------------------------------

include ../common.mk

.DEFAULT_GOAL := all

GAME_VERSION ?= b2_us

OUT := $(PORT)/build/$(TARGET)/game
GEN_GAME := $(OUT)/gen
LIB := $(OUT)/libbw2.a

GAME_SRCS := $(shell find $(ROOT)/src -name '*.c' | sort)
GAME_OBJS := $(patsubst $(ROOT)/%.c,$(OUT)/obj/%.o,$(GAME_SRCS))

# The port's replacements for game code that only exists as Metrowerks
# assembly or that talks to hardware the 3DS doesn't have.
PORT_SRCS := $(wildcard $(PORT)/game/src/*.c)
PORT_OBJS := $(patsubst $(PORT)/%.c,$(OUT)/port/%.o,$(PORT_SRCS))

# The overlay table and the source-to-overlay fragment come from common.mk.
OVERLAY_TABLE_O := $(OUT)/gen/overlay_table.o

CFLAGS := $(PORT_CFLAGS) $(PORT_INCLUDES)
# PORT_PROF=1: the game's code with -finstrument-functions, for PORT_PROF's
# sampler (main_3ds.c); a profiling build only, slower (a clean build:
# make doesn't track the flags)
ifeq ($(PORT_PROF),1)
CFLAGS += -finstrument-functions
endif

.PHONY: all lib program clean

all: lib

lib: $(LIB)

$(OUT)/obj/%.o: $(ROOT)/%.c | $(OVERLAY_MK)
	@mkdir -p $(dir $@)
	@echo "  CC  $(notdir $<)"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@
	$(PORT_RENAME_OVERLAY)

# The game's own entry point, renamed so that the app's main() can call it.
$(OUT)/obj/src/system/main.o: $(ROOT)/src/system/main.c | $(OVERLAY_MK)
	@mkdir -p $(dir $@)
	@echo "  CC  main.c (as BW2Main)"
	@$(CC) $(CFLAGS) -Dmain=BW2Main -MMD -MP -c $< -o $@
	$(PORT_RENAME_OVERLAY)

$(OUT)/port/%.o: $(PORT)/%.c
	@mkdir -p $(dir $@)
	@echo "  CC  $(notdir $<)"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(OVERLAY_TABLE_O): $(OVERLAY_TABLE_C)
	@mkdir -p $(dir $@)
	@echo "  CC  overlay_table.c"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(LIB): $(GAME_OBJS) $(PORT_OBJS) $(OVERLAY_TABLE_O)
	@rm -f $@
	@$(AR) rcs $@ $^
	@echo "built $@"

# --------------------------------------------------------------- the program

LIBNITRO := $(PORT)/build/$(TARGET)/nitro/libnitro.a
LIBNNS := $(PORT)/build/$(TARGET)/nnsys/libnnsys.a
LIBTWL := $(PORT)/build/$(TARGET)/twl/libtwl.a
LIBLIBS := $(foreach lib,dpw dwc irc msl nitrowifi poke_net spl,$(PORT)/build/$(TARGET)/libs/lib$(lib).a)
LIBRARIES := $(LIBNITRO) $(LIBNNS) $(LIBTWL) $(LIBLIBS)

APP_OBJS := $(OUT)/app/main_3ds.o $(OUT)/app/start.o $(OUT)/app/port_compose.o \
            $(OUT)/app/port_gx3d_pica.o $(OUT)/app/port_pica_abi.o $(OUT)/app/gx3d_passthrough_shbin.o \
            $(OUT)/app/port_osd.o $(OUT)/app/port_lowermenu.o $(OUT)/app/port_rompick.o \
            $(OUT)/app/port_sound_dsp.o
PROGRAM_ELF := $(OUT)/Black-And-White-2-3DS.elf
PROGRAM_3DSX := $(OUT)/Black-And-White-2-3DS.3dsx
# The Homebrew Launcher's entry: the title, a line about it and the icon
PROGRAM_SMDH := $(OUT)/Black-And-White-2-3DS.smdh
APP_TITLE := Black and White 2 3DS
APP_DESCRIPTION := Pokemon Black 2 and White 2, native on the 3DS
APP_AUTHOR := Black and White 2 3DS
APP_ICON := $(DEVKITPRO)/libctru/default_icon.png

# The debug harness (PORT_DEBUG=1): the HTTP console, scripted and recorded
# input, snapshots and self-restart. See docs/3ds-port.md. A release build
# compiles none of it; the hooks in main_3ds.c become no-ops.
PORT_DEBUG ?= 0
ifneq ($(PORT_DEBUG),1)
PORT_DEBUG := 0
endif
# The in-game network console (PORT_NET=1, with PORT_DEBUG=1): an HTTP
# server on the console (port 8080, PORT_NET_PORT in env.txt) that hands
# over the log, takes a new build and env.txt, and restarts the game, so a
# PC can test on the console unattended (port/tools/console.sh). Off by
# default: without it the server isn't built at all.
PORT_NET ?= 0
ifneq ($(PORT_NET),1)
PORT_NET := 0
endif
ifeq ($(PORT_NET),1)
ifneq ($(PORT_DEBUG),1)
$(error PORT_NET=1 needs PORT_DEBUG=1)
endif
APP_NET_FLAGS := -DPORT_NET=1
else
APP_NET_FLAGS :=
endif
ifeq ($(PORT_DEBUG),1)
APP_DEBUG_FLAGS := -DPORT_DEBUG=1
# The whole-archive game libraries carry their own socket()/bind()/send()
# (libdwc's DS sockets) and strtod (libmsl), which libctru also has. In the
# debug build the console wants libctru's: link libctru before the game's
# libraries, so its definitions are the first ones (the duplicates from
# libdwc are then ignored; the Wi-Fi library stays dormant).
APP_DEBUG_LDFLAGS := -Wl,--allow-multiple-definition
APP_DEBUG_FIRST_LIBS := -lctru
DEBUG_SRCS := $(wildcard $(PORT)/game/app/debug/*.c)
DEBUG_OBJS := $(patsubst $(PORT)/game/app/%.c,$(OUT)/app/%.o,$(DEBUG_SRCS))
else
APP_DEBUG_FLAGS :=
APP_DEBUG_LDFLAGS :=
APP_DEBUG_FIRST_LIBS :=
DEBUG_OBJS :=
endif

ifeq ($(TARGET),3ds)
program: $(PROGRAM_3DSX)

$(OUT)/app/start.o: $(PORT)/game/app/start.c $(PORT)/game/app/bw2.h
	@mkdir -p $(dir $@)
	@echo "  CC  start.c"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

# libctru's headers define the same basic types as the SDK's, so the app's
# entry point is compiled apart from them, with the C library's.
# The flag's value isn't visible to make's dependency checks, so the app's
# entry and the harness are always rebuilt: a stale main_3ds.o from a
# release build would otherwise go into a debug link (or the reverse) and
# the harness would silently disappear.
.PHONY: FORCE
$(OUT)/app/main_3ds.o: $(PORT)/game/app/main_3ds.c $(PORT)/game/app/bw2.h $(PORT)/game/app/debug_debug.h $(PORT)/game/app/port_compose.h FORCE
	@mkdir -p $(dir $@)
	@echo "  CC  main_3ds.c"
	@$(CC) $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) $(APP_DEBUG_FLAGS) -I$(PORT)/nitro/include -I$(DEVKITPRO)/libctru/include -I$(PORT)/game/app -MMD -MP -c $< -o $@

# The compositor: plain C, the DS's own blending formulas, no libctru.
$(OUT)/app/port_compose.o: $(PORT)/game/app/port_compose.c $(PORT)/game/app/port_compose.h $(PORT)/nitro/include/nitro_port_render2d.h
	@mkdir -p $(dir $@)
	@echo "  CC  port_compose.c"
	@$(CC) $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) -I$(PORT)/nitro/include -I$(PORT)/game/app -MMD -MP -c $< -o $@

# The DS's sound channels on the DSP's voices (an Old 3DS): libctru's ndsp.
$(OUT)/app/port_sound_dsp.o: $(PORT)/game/app/port_sound_dsp.c $(PORT)/game/app/port_sound_dsp.h
	@mkdir -p $(dir $@)
	@echo "  CC  port_sound_dsp.c"
	@$(CC) $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) -I$(PORT)/nitro/include -I$(DEVKITPRO)/libctru/include -I$(PORT)/game/app -MMD -MP -c $< -o $@

# The port's own pictures over the screens (the FPS counter): plain C.
$(OUT)/app/port_osd.o: $(PORT)/game/app/port_osd.c $(PORT)/game/app/port_osd.h
	@mkdir -p $(dir $@)
	@echo "  CC  port_osd.c"
	@$(CC) $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) -I$(PORT)/game/app -MMD -MP -c $< -o $@

# The lower screen as a menu: plain C.
$(OUT)/app/port_lowermenu.o: $(PORT)/game/app/port_lowermenu.c $(PORT)/game/app/port_lowermenu.h $(PORT)/game/app/port_osd.h
	@mkdir -p $(dir $@)
	@echo "  CC  port_lowermenu.c"
	@$(CC) $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) -I$(PORT)/game/app -MMD -MP -c $< -o $@

# The player's game file: the file browser and the ROM's checks (libctru).
$(OUT)/app/port_rompick.o: $(PORT)/game/app/port_rompick.c $(PORT)/game/app/port_rompick.h $(PORT)/game/app/port_osd.h
	@mkdir -p $(dir $@)
	@echo "  CC  port_rompick.c"
	@$(CC) $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) -I$(DEVKITPRO)/libctru/include -I$(PORT)/game/app -MMD -MP -c $< -o $@

# The PICA200 renderer (the reference port's classic path): citro3d, so it
# is compiled apart from the SDK's headers, like the entry point.
$(OUT)/app/port_gx3d_pica.o: $(PORT)/game/app/port_gx3d_pica.c $(PORT)/game/app/port_pica.h $(PORT)/nitro/include/nitro_port_gx3d.h $(PORT)/nitro/include/nitro_port_gx3d_vertex.h $(PORT)/nitro/include/nitro_port_gx3d_texture.h FORCE
	@mkdir -p $(dir $@)
	@echo "  CC  port_gx3d_pica.c"
	@$(CC) $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) -I$(PORT)/nitro/include -I$(DEVKITPRO)/libctru/include -I$(PORT)/game/app -MMD -MP -c $< -o $@

# (with libctru's and citro3d's enums, short: PORT_CFLAGS has -fno-short-enums,
# and the last flag given wins; without it the file's structs were the
# port's, not libctru's, 2026-12-09)
$(OUT)/app/port_pica_abi.o: $(PORT)/game/app/port_pica_abi.c $(PORT)/game/app/port_pica.h
	@mkdir -p $(dir $@)
	@echo "  CC  port_pica_abi.c"
	@$(CC) $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) -fshort-enums -I$(PORT)/nitro/include -I$(DEVKITPRO)/libctru/include -I$(PORT)/game/app -MMD -MP -c $< -o $@

# The PICA200 vertex program, assembled into one blob and linked as data
# (the generated symbol is gx3d_passthrough_shbin, consumed by
# port_gx3d_pica.c).
GX3D_SHADERS := $(PORT)/game/app/gx3d_passthrough.v.pica
$(OUT)/app/gx3d_passthrough.shbin: $(GX3D_SHADERS)
	@mkdir -p $(dir $@)
	@echo "  PICASSO gx3d_passthrough"
	@picasso -o $@ $(GX3D_SHADERS)

$(OUT)/app/gx3d_passthrough_shbin.o: $(OUT)/app/gx3d_passthrough.shbin
	@echo "  BIN2S gx3d_passthrough"
	@cd $(OUT)/app && bin2s gx3d_passthrough.shbin | $(DEVKITARM)/bin/arm-none-eabi-as -o gx3d_passthrough_shbin.o

# The debug harness, when PORT_DEBUG=1: libctru's headers again, so they are
# compiled apart from the SDK's too.
$(OUT)/app/debug/%.o: $(PORT)/game/app/debug/%.c $(PORT)/game/app/debug/debug_internal.h FORCE
	@mkdir -p $(dir $@)
	@echo "  CC  debug/$(notdir $<)"
	@$(CC) $(PORT_CFLAGS) -DPORT_DEBUG=1 $(APP_NET_FLAGS) -I$(PORT)/nitro/include -I$(DEVKITPRO)/libctru/include -I$(PORT)/game/app -I$(PORT)/game/app/debug -MMD -MP -c $< -o $@

$(PROGRAM_ELF): $(APP_OBJS) $(DEBUG_OBJS) $(LIB) $(LIBRARIES)
	@echo "  LD  $(notdir $@)"
	@$(CC) $(PORT_CFLAGS) -Wl,--allow-multiple-definition $(APP_DEBUG_LDFLAGS) -specs=3dsx.specs -L$(DEVKITPRO)/libctru/lib \
		$(APP_OBJS) $(DEBUG_OBJS) \
		$(APP_DEBUG_FIRST_LIBS) -lctru \
		-Wl,--whole-archive $(LIB) -Wl,--no-whole-archive \
		-Wl,--start-group $(LIBRARIES) -Wl,--end-group \
		-lcitro3d -lctru -lm -o $@

$(PROGRAM_SMDH): $(APP_ICON)
	@echo "  SMDH $(notdir $@)"
	@$(DEVKITPRO)/tools/bin/smdhtool --create "$(APP_TITLE)" "$(APP_DESCRIPTION)" "$(APP_AUTHOR)" $(APP_ICON) $@

$(PROGRAM_3DSX): $(PROGRAM_ELF) $(PROGRAM_SMDH)
	@echo "  3DSX $(notdir $@)"
	@$(DEVKITPRO)/tools/bin/3dsxtool $< $@ --smdh=$(PROGRAM_SMDH)
else
program:
	@echo "The program runs on the 3DS: use TARGET=3ds (the PC target builds the library only)."
	@false
endif

-include $(GAME_OBJS:.o=.d) $(PORT_OBJS:.o=.d) $(APP_OBJS:.o=.d) $(DEBUG_OBJS:.o=.d)

clean:
	rm -rf $(OUT)
