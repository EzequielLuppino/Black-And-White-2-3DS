# ---------------------------------------------------------------------------
# libtwl: the game's TwlSDK (DSi) sources, compiled with GCC for the port.
#
#   make -C port TARGET=host          build the library for a PC
#   make -C port TARGET=3ds           build it for the 3DS's ARM11
#
# The DSi's code is only reached when the console reports DSi mode, which the
# port does not; it is compiled anyway because ARM9 main calls into it through
# the linker's veneers and some of its tables are linked with the game.
# ---------------------------------------------------------------------------

include ../common.mk

.DEFAULT_GOAL := all

OUT := $(PORT)/build/$(TARGET)/twl
LIB := $(OUT)/libtwl.a

TWL_SRC := $(ROOT)/lib/twl/src
TWL_SRCS := $(shell find $(TWL_SRC) -name '*.c' | sort)
TWL_OBJS := $(patsubst $(ROOT)/%.c,$(OUT)/obj/%.o,$(TWL_SRCS))

CFLAGS := $(PORT_CFLAGS) $(PORT_INCLUDES)

.PHONY: all lib clean

all: lib

lib: $(LIB)

$(OUT)/obj/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	@echo "  CC  $(notdir $<)"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@
	$(PORT_RENAME_OVERLAY)

$(LIB): $(TWL_OBJS)
	@rm -f $@
	@$(AR) rcs $@ $^
	@echo "built $@"

-include $(TWL_OBJS:.o=.d)

clean:
	rm -rf $(OUT)
