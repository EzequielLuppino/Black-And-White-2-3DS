# ---------------------------------------------------------------------------
# Settings shared by everything the port compiles: the game's own C, the
# in-tree NitroSDK, NitroSystem, TwlSDK and MSL, and the port's runtime.
# Included by the per-directory Makefiles; not run on its own.
#
# Defines, for the including Makefile:
#   TARGET       host (PC, for tests), host32 (32-bit PC) or 3ds (default: host)
#   IS_HOST      yes for host and host32
#   ROOT         repository root
#   PORT         port/
#   GEN          port/build/$(TARGET)/gen, the generated headers and blobs
#   CC, AR, NM, OBJCOPY  the toolchain for TARGET
#   PORT_CFLAGS  flags every file is compiled with
#   PORT_INCLUDES  include paths for the game and the three SDKs
#   LDFLAGS      link flags for test programs (host only)
# ---------------------------------------------------------------------------

TARGET ?= host
ROOT   := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))..)
PORT   := $(ROOT)/port
GEN    := $(PORT)/build/$(TARGET)/gen

# The same SDK configuration the game builds with, minus the Metrowerks
# compiler (SDK_CW), plus SDK_PORT_3DS which turns on the port's blocks.
PORT_DEFINES := -DSDK_ARM9 -DSDK_TS -DSDK_4M -DSDK_CODE_ARM -DSDK_FINALROM \
                -DNNS_FINALROM -DSDK_PORT_3DS
# The version the game's sources compile for: BLACK2 or WHITE2 chooses the
# version's resource IDs, text, maps and menus. It must match the data pack
# (the pack is built from the same ROM); compiled without it, the sources
# took the White 2 branches even for a Black 2 pack, and the title loaded
# the other Kyurem (white instead of Black 2's dark one).
GAME_VERSION ?= b2_us
ifeq ($(GAME_VERSION),b2_us)
PORT_DEFINES += -DBLACK2
else
PORT_DEFINES += -DWHITE2
endif

# Matching how Metrowerks compiled the originals:
#   gnu89 inline rules match how the SDK's .c files use `inline`.
#   No strict aliasing: the SDK reinterprets memory through casts on purpose.
#   Enums are always 4 bytes ("-enum int"); ARM GCC would otherwise shrink
#   them and break structure layouts.
#   char is signed ("-char signed"); on ARM, GCC's char is unsigned by
#   default, which silently changes comparisons like `c < 0`.
#   wchar_t is 2 bytes, as on the DS: the game's wide strings are u16 arrays.
#   Overflow, out-of-range indexes and null pointers do what the DS's code
#   did: signed arithmetic wraps, and GCC doesn't drop loop iterations or
#   null checks on the grounds that the code can't rely on them.
#   incompatible-pointer-types: Metrowerks accepted the game's few mismatched
#   pointer arguments; GCC 14 and later make them an error, so keep them a
#   warning rather than change the game's C.
PORT_CFLAGS := -std=gnu99 -fgnu89-inline -fno-strict-aliasing -fno-short-enums \
               -fshort-wchar -fsigned-char -fwrapv -fno-aggressive-loop-optimizations \
               -fno-delete-null-pointer-checks -O2 -g \
               -Wall -Wno-unused-function -Wno-unused-variable -Wno-missing-braces \
               -Wno-unknown-pragmas -Wno-unused-but-set-variable -Wno-parentheses \
               -Wno-switch -Wno-multichar -Wno-error=incompatible-pointer-types \
               -fno-builtin -fno-tree-loop-distribute-patterns \
               $(PORT_DEFINES)
# (the sources' paths in the program, as the asserts' and the log's file
# names, relative to the repository: no build machine's folders in it)
PORT_CFLAGS += -ffile-prefix-map=$(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)/=

# The game's overlays, from the config's delinks files: which source belongs
# to which overlay (for renaming its data sections), and the table of their
# bounds. Every library's object rule uses the same fragment, since an
# overlay can hold sources from the game and from the libraries it uses.
GAME_VERSION ?= b2_us
OVERLAY_DIR  := $(ROOT)/config/$(GAME_VERSION)/arm9/overlays
OVERLAY_GEN  := $(PORT)/build/$(TARGET)/gen
OVERLAY_MK   := $(OVERLAY_GEN)/overlay_sources.mk
OVERLAY_TABLE_C := $(OVERLAY_GEN)/overlay_table.c
OVERLAY_DELINKS := $(shell find $(OVERLAY_DIR) -name 'delinks.txt' 2>/dev/null | sort)

$(OVERLAY_TABLE_C) $(OVERLAY_MK) &: $(OVERLAY_DELINKS) $(PORT)/tools/game_overlays.py
	@mkdir -p $(OVERLAY_GEN)
	@python3 $(PORT)/tools/game_overlays.py table $(OVERLAY_DIR) $(OVERLAY_GEN)

-include $(OVERLAY_MK)

# Give an object its overlay's data sections, as the table expects them.
# Outside a rule $* is empty, so this is written as a recipe fragment.
PORT_RENAME_OVERLAY = @id='$(OVL_ID_$*.c)'; if [ -n "$$id" ]; then \
	$(OBJCOPY) --rename-section .data=ovl_data_$$id --rename-section .bss=ovl_bss_$$id $@; fi

# The game's headers first, then each library's public headers, then the
# port's own, then the generated constants and message IDs.
PORT_INCLUDES := -I$(ROOT)/include \
                 -I$(ROOT)/lib/nitro/include \
                 -I$(ROOT)/lib/twl/include \
                 -I$(ROOT)/lib/nnsys/include \
                 -I$(PORT)/nitro/include \
                 -I$(PORT)/pak/include \
                 -I$(GEN) \
                 -I$(ROOT)/lib/dpw/include \
                 -I$(ROOT)/lib/dsprot/include \
                 -I$(ROOT)/lib/dwc/include \
                 -I$(ROOT)/lib/dwcutil/include \
                 -I$(ROOT)/lib/dwcutilui/include \
                 -I$(ROOT)/lib/irc/include \
                 -I$(ROOT)/lib/nitrowifi/include \
                 -I$(ROOT)/lib/poke_net/include \
                 -I$(ROOT)/lib/spl/include

# The port's own C, as opposed to the game's and the SDK's, uses the
# compiler's C library, not CodeWarrior's. The game's include/ holds MSL's
# stdio.h, stdlib.h, string.h and the like under the standard names, so it is
# searched after the system's headers here: <stdio.h> is the machine's, while
# <types.h>, <string.h> from a game header, and the game's own headers still
# resolve through it.
PORT_OWN_INCLUDES := $(filter-out -I$(ROOT)/include,$(PORT_INCLUDES)) -idirafter $(ROOT)/include

# The port's own C (not the game's nor the SDKs', which keep -fno-builtin for
# MSL's own string and memory functions) with the compiler's builtins: a
# small memcpy of a known size (a word read through memcpy, a structure
# copied) is a load and a store, and sqrtf the VFP's instruction, instead of
# a call each. Under -fno-builtin every such memcpy was a call into MSL's,
# and the texture cache's change check, a call for every 4 bytes of every
# texture each frame, was most of the 3D's preparation (2026-11-25).
PORT_OWN_CFLAGS := -fbuiltin

ifeq ($(TARGET),3ds)
  ifeq ($(strip $(DEVKITARM)),)
    $(error Set DEVKITARM (install devkitPro with 3ds-dev))
  endif
  PREFIX := $(DEVKITARM)/bin/arm-none-eabi-
  CC     := $(PREFIX)gcc
  AR     := $(PREFIX)gcc-ar
  NM     := $(PREFIX)nm
  OBJCOPY := $(PREFIX)objcopy
  # The 3DS's ARM11 MPCore, with its VFP floating-point unit.
  PORT_CFLAGS += -march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -mtp=soft \
                 -mword-relocations -ffunction-sections -D__3DS__
else ifneq ($(filter host host32,$(TARGET)),)
  IS_HOST := yes
  CC     ?= cc
  AR     ?= ar
  NM     ?= nm
  OBJCOPY ?= objcopy
  # The game stores addresses in 32-bit integers. On a 64-bit PC that only
  # works if the program's data sits below 4 GB, which a non-PIE executable
  # guarantees.
  PORT_CFLAGS += -fno-pie -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
  LDFLAGS += -no-pie -pthread
  ifeq ($(TARGET),host32)
    # Nintendo's file formats hold 4-byte pointers that the libraries fix up
    # in place, so those parts only work with 32-bit pointers, as on the 3DS.
    # -malign-double aligns 64-bit values to 8 bytes like ARM (x86 uses 4).
    PORT_CFLAGS += -m32 -malign-double
    LDFLAGS += -m32
  endif
else
  $(error TARGET must be host, host32 or 3ds)
endif
