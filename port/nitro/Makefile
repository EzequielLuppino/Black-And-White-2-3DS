# ---------------------------------------------------------------------------
# libnitro: the game's own NitroSDK sources, compiled with GCC for the port.
#
#   make -C port TARGET=host          build the library for a PC
#   make -C port TARGET=3ds           build it for the 3DS's ARM11 (devkitARM)
#
# Most of the SDK is compiled as it is: this repository holds its C sources.
# The files left out are Metrowerks assembly, or files the port replaces with
# C of its own (see NITRO_SKIP and the note below). The replacements live in
# port/nitro/src and are compiled into the same library.
# ---------------------------------------------------------------------------

include ../common.mk

.DEFAULT_GOAL := all

OUT := $(PORT)/build/$(TARGET)/nitro
LIB := $(OUT)/libnitro.a

NITRO_SRC := $(ROOT)/lib/nitro/src

# Straight from lib/nitro/src. Every file here is C with a `SDK_PORT_3DS`
# version where the original was Metrowerks assembly.
#
# Left out:
#   init/crt0.c            the DS startup code; the port's own startup is in
#                          port/game/app (it calls the game's main)
#   os/os_cache.c          ARM946 cache maintenance (no caches to maintain)
#   os/os_exception.c      the DS exception vectors
#   os/os_reset_itcm.c     reset and boot-loading code in ITCM
#   os/os_irqHandler_itcm.c  the SWI dispatcher; replaced by C in port_os.c
#   os/os_terminate_proc.c the DS halt loop; replaced by port_os.c
#   pxi/pxi_fifo.c, pxi_init.c
#                          the ARM9/ARM7 FIFO hardware; replaced by pxi.c
#   syscall/secure_area.s  Metrowerks assembly (Thumb SWI stubs); SVC_* are
#                          in port svc.c
NITRO_SKIP := \
	init/crt0.c \
	os/os_cache.c \
	os/os_exception.c \
	os/os_reset_itcm.c \
	os/os_irqHandler_itcm.c \
	os/os_terminate_proc.c \
	pxi/pxi_fifo.c \
	pxi/pxi_init.c

NITRO_SRCS := $(filter-out $(addprefix $(NITRO_SRC)/,$(NITRO_SKIP)), \
                 $(shell find $(NITRO_SRC) -name '*.c' | sort))

# The port's own runtime. These files replace the SDK parts above, provide
# the DS hardware the SDK talks to, and hold the 3DS platform layer.
#
# Left out because this repository's SDK already has C for them under
# SDK_PORT_3DS:
#   mi_memory.c, mi_swap.c, mi_uncompress.c  (lib/nitro/src/mi)
#   dgt.c                                    (lib/nitro/src/math/math_*.c)
PORT_SKIP := dgt.c mi_memory.c mi_swap.c mi_uncompress.c

PORT_SRCS := $(filter-out $(addprefix $(PORT)/nitro/src/,$(PORT_SKIP)), \
                $(wildcard $(PORT)/nitro/src/*.c))
ifeq ($(TARGET),3ds)
PORT_SRCS += $(PORT)/nitro/src/platform/3ds.c
PORT_SRCS += $(PORT)/nitro/src/platform/net_3ds.c
else
PORT_SRCS += $(PORT)/nitro/src/platform/host.c
endif

NITRO_OBJS := $(patsubst $(ROOT)/%.c,$(OUT)/obj/%.o,$(NITRO_SRCS))
PORT_OBJS  := $(patsubst $(PORT)/%.c,$(OUT)/port/%.o,$(PORT_SRCS))

# A second, genuine ARM7 build of the original NitroSDK sound driver (pret's
# C, patched by the port's NitroSDK patches): its own headers, compiled with
# SDK_ARM7, then every global it defines renamed N7_* so that its
# SND_Init/SNDi_Work/... can't collide with the ARM9 library's. This is the
# real sequencer, envelopes, channel allocation and mixer behind port_snd.c.
# (The 3DS only: the driver keeps the DS's 32-bit pointers, and the host
# build's port_snd.c is a silent stub.)
ifeq ($(TARGET),3ds)
ARM7_SRCS := $(sort $(wildcard $(PORT)/nitro/arm7/src/*.c))
ARM7_RAW  := $(patsubst $(PORT)/nitro/arm7/src/%.c,$(OUT)/arm7_raw/%.o,$(ARM7_SRCS))
ARM7_OBJS := $(patsubst $(PORT)/nitro/arm7/src/%.c,$(OUT)/arm7/%.o,$(ARM7_SRCS))
ARM7_MAP  := $(OUT)/arm7_sound_redefine.syms
endif

# The data-pack reader is portable C with no SDK dependencies. It goes into
# this library so that everything that links libnitro can read the pack.
PAK_OBJ := $(OUT)/port/pak_reader.o
PORT_OBJS += $(PAK_OBJ)

CFLAGS := $(PORT_CFLAGS) $(PORT_INCLUDES) -I$(PORT)/pak/include
PORT_CFLAGS_OWN := $(PORT_CFLAGS) $(PORT_OWN_CFLAGS) $(PORT_OWN_INCLUDES) -I$(PORT)/pak/include

.PHONY: all lib clean

all: lib

lib: $(LIB)

$(OUT)/obj/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	@echo "  CC  $(notdir $<)"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@
	$(PORT_RENAME_OVERLAY)

$(OUT)/port/%.o: $(PORT)/%.c
	@mkdir -p $(dir $@)
	@echo "  CC  $(notdir $<)"
	@$(CC) $(PORT_CFLAGS_OWN) -MMD -MP -c $< -o $@

# The scenes' vertices for the GPU (the 3D's thread's busiest code): -O3,
# the same results (no fused multiply-add on the 3DS's VFP): its edges and
# vertices ~0.5 ms less a scene on the console (2026-11-28).
# The same results (no fused multiply-add on the 3DS's VFP), loops unrolled.
$(OUT)/port/nitro/src/port_gx3d_vertex.o: PORT_CFLAGS_OWN += -O3
# (Not port_gx3d.c: at -O3 the same scenes and ~9% fewer instructions in the
# replay, but its thread 0.9 ms a frame slower on the console's walk, more
# scenes left out; the larger code against the ARM11's instruction cache,
# 2026-12-30.)
# PORT_PROF=1: the geometry's code hooked for main_3ds.c's sampler (only
# this file: with all the port's code hooked the console crashed at start)
ifeq ($(PORT_PROF),1)
$(OUT)/port/nitro/src/port_gx3d.o: PORT_CFLAGS_OWN += -finstrument-functions
endif

# The platform layer includes libctru's headers, which must not meet the
# SDK's (both define u8, u16...), so it is compiled on its own.
ifeq ($(TARGET),3ds)
$(OUT)/port/nitro/src/platform/3ds.o: $(PORT)/nitro/src/platform/3ds.c
	@mkdir -p $(dir $@)
	@echo "  CC  platform/3ds.c"
	@$(CC) $(PORT_CFLAGS) -I$(DEVKITPRO)/libctru/include -MMD -MP -c $< -o $@
# (the virtual access point's network: libctru's sockets)
$(OUT)/port/nitro/src/platform/net_3ds.o: $(PORT)/nitro/src/platform/net_3ds.c
	@mkdir -p $(dir $@)
	@echo "  CC  platform/net_3ds.c"
	@$(CC) $(PORT_CFLAGS) -I$(DEVKITPRO)/libctru/include -MMD -MP -c $< -o $@
endif

$(PAK_OBJ): $(PORT)/pak/src/pak.c $(PORT)/pak/include/pak.h
	@mkdir -p $(dir $@)
	@echo "  CC  pak reader"
	@$(CC) $(PORT_CFLAGS_OWN) -MMD -MP -c $< -o $@

# The ARM7 sound driver: pret's headers first (its nitro.h, snd/...), the
# SDK_ARM7 blocks of the port's patches, and none of the ARM9 scheduler.
ifeq ($(TARGET),3ds)
$(OUT)/arm7_raw/%.o: $(PORT)/nitro/arm7/src/%.c
	@mkdir -p $(dir $@)
	@echo "  ARM7 CC $(notdir $<)"
	@$(CC) $(PORT_CFLAGS) -I$(PORT)/nitro/arm7/include -USDK_ARM9 -DSDK_ARM7 \
		-include nitro/misc.h -include stdint.h -Wno-maybe-uninitialized -c $< -o $@

# One shared mapping from every ARM7 definition (not --prefix-symbols, which
# would rename the C library and OS calls too).
$(ARM7_MAP): $(ARM7_RAW)
	@mkdir -p $(dir $@)
	@$(NM) -g --defined-only $(ARM7_RAW) | awk 'NF == 3 && $$2 ~ /^[TDBRCSG]$$/ { print $$3 " N7_" $$3 }' | sort -u > $@

$(OUT)/arm7/%.o: $(OUT)/arm7_raw/%.o $(ARM7_MAP)
	@mkdir -p $(dir $@)
	@cp $< $@
	@$(OBJCOPY) --redefine-syms=$(ARM7_MAP) $@
endif

$(LIB): $(NITRO_OBJS) $(PORT_OBJS) $(ARM7_OBJS)
	@rm -f $@
	@$(AR) rcs $@ $^
	@echo "built $@"

-include $(NITRO_OBJS:.o=.d) $(PORT_OBJS:.o=.d)

clean:
	rm -rf $(OUT)
