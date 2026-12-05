# ---------------------------------------------------------------------------
# The game's remaining libraries: MSL (CodeWarrior's C library), DWC (the
# Nintendo Wi-Fi Connection), NitroWiFi, the Data over Power/Wi-Fi trade
# libraries, IRC, the DS Protect checks, and SPL (the game's sound player).
#
#   make -C port TARGET=host          build them for a PC
#   make -C port TARGET=3ds           build them for the 3DS's ARM11
#
# NitroSDK, NitroSystem and TwlSDK have Makefiles of their own (port/nitro,
# port/nnsys, port/twl); these are small enough to share one.
# ---------------------------------------------------------------------------

include ../common.mk

.DEFAULT_GOAL := all

OUT := $(PORT)/build/$(TARGET)/libs
LIBS := dpw dwc irc msl nitrowifi poke_net spl

# MSL's file and console I/O and its number parsing belong to the DS's C
# library; the 3DS has its own in libctru's newlib, and two definitions of
# the same function cannot be linked. The game reaches files through the
# SDK's FS, not stdio, so its own are left out and the C library's serve any
# caller (the port's own code uses them too).
# MSL's alloc.c is CodeWarrior's malloc: it takes memory from the game's
# OS heap with OS_CURRENT_HEAP_HANDLE, which libctru's threads don't have.
# The C library's malloc serves the port and libctru instead.
# MSL's exit.c is the DS's exit: it neither calls the atexit functions nor
# stops, because a DS has no process to end. The 3DS does: the C library's
# exit (svcExitProcess) serves every caller, or the program would fall
# through an exit() and run on.
MSL_SKIP := alloc.c ansi_files.c buffer_io.c direct_io.c exit.c file_io.c file_pos.c strtoul.c wchar_io.c

SRCS_dpw := $(shell find $(ROOT)/lib/dpw/src -name '*.c' | sort)
SRCS_dwc := $(shell find $(ROOT)/lib/dwc/src -name '*.c' | sort)
SRCS_irc := $(shell find $(ROOT)/lib/irc/src -name '*.c' | sort)
SRCS_msl := $(filter-out $(addprefix $(ROOT)/lib/msl/src/,$(MSL_SKIP)),$(shell find $(ROOT)/lib/msl/src -name '*.c' | sort))
SRCS_nitrowifi := $(shell find $(ROOT)/lib/nitrowifi/src -name '*.c' | sort)
SRCS_poke_net := $(shell find $(ROOT)/lib/poke_net/src -name '*.c' | sort)
SRCS_spl := $(shell find $(ROOT)/lib/spl/src -name '*.c' | sort)

CFLAGS := $(PORT_CFLAGS) $(PORT_INCLUDES)

.PHONY: all clean

all: $(foreach lib,$(LIBS),$(OUT)/lib$(lib).a)

define LIB_RULES
$(OUT)/$(1)/%.o: $(ROOT)/lib/$(1)/%.c
	@mkdir -p $$(dir $$@)
	@echo "  CC  $$(notdir $$<)"
	@$$(CC) $(CFLAGS) -MMD -MP -c $$< -o $$@
	@id='$$(OVL_ID_$$*.c)'; if [ -n "$$id" ]; then $$(OBJCOPY) --rename-section .data=ovl_data_$$id --rename-section .bss=ovl_bss_$$id $$@; fi

$(OUT)/lib$(1).a: $(patsubst $(ROOT)/lib/$(1)/%.c,$(OUT)/$(1)/%.o,$(SRCS_$(1))) dwc_socket_names.txt
	@rm -f $$@
	@$$(AR) rcs $$@ $$(filter %.o,$$^)
	@if [ "$(1)" = dwc ]; then $$(OBJCOPY) --redefine-syms=dwc_socket_names.txt $$@; fi
	@echo "built $$@"
endef

$(foreach lib,$(LIBS),$(eval $(call LIB_RULES,$(lib))))

-include $(shell find $(OUT) -name '*.d' 2>/dev/null)

clean:
	rm -rf $(OUT)
