# ---------------------------------------------------------------------------
# libnnsys: the game's NitroSystem sources, compiled with GCC for the port.
#
#   make -C port TARGET=host          build the library for a PC
#   make -C port TARGET=3ds           build it for the 3DS's ARM11
# ---------------------------------------------------------------------------

include ../common.mk

.DEFAULT_GOAL := all

OUT := $(PORT)/build/$(TARGET)/nnsys
LIB := $(OUT)/libnnsys.a

NNS_SRC := $(ROOT)/lib/nnsys/src
NNS_SRCS := $(shell find $(NNS_SRC) -name '*.c' | sort)
NNS_OBJS := $(patsubst $(ROOT)/%.c,$(OUT)/obj/%.o,$(NNS_SRCS))

CFLAGS := $(PORT_CFLAGS) $(PORT_INCLUDES)
# PORT_PROF=1: the 3D's sources hooked for main_3ds.c's sampler too, so the
# game's draws (NNS_G3dDraw and the rest) are split by function rather than
# counted to the game's caller (a profiling build only; a clean build)
ifeq ($(PORT_PROF),1)
$(OUT)/obj/lib/nnsys/src/g3d/%.o: CFLAGS += -finstrument-functions
endif

.PHONY: all lib clean

all: lib

lib: $(LIB)

$(OUT)/obj/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	@echo "  CC  $(notdir $<)"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@
	$(PORT_RENAME_OVERLAY)

$(LIB): $(NNS_OBJS)
	@rm -f $@
	@$(AR) rcs $@ $^
	@echo "built $@"

-include $(NNS_OBJS:.o=.d)

clean:
	rm -rf $(OUT)
