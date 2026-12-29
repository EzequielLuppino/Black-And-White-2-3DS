# bw2-host (port/tools/bw2_host): the scripted test loop's console end, a
# 3dsx. make (DEVKITPRO set, as for the port) -> bw2-host.3dsx; copy it to
# sdmc:/3ds/bw2-host.3dsx.
DEVKITPRO ?= $(HOME)/.cache/foxholen3ds/sdk
DEVKITARM ?= $(DEVKITPRO)/devkitARM
CTRU := $(DEVKITPRO)/libctru
CC := $(DEVKITARM)/bin/arm-none-eabi-gcc
ARCH := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS := -O2 -g -Wall -Wextra -Wno-unused-parameter $(ARCH) -D__3DS__ -I$(CTRU)/include
LDFLAGS := -specs=3dsx.specs -g $(ARCH) -L$(CTRU)/lib
TOOLS := $(DEVKITPRO)/tools/bin

bw2-host.3dsx: bw2-host.elf bw2-host.smdh
	$(TOOLS)/3dsxtool $< $@ --smdh=bw2-host.smdh

bw2-host.elf: source/main.c
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS) -lctru -lm

bw2-host.smdh: $(CTRU)/default_icon.png
	$(TOOLS)/smdhtool --create "bw2-host" "The test loop's console end" "Black and White 2 3DS" $< $@

clean:
	rm -f bw2-host.3dsx bw2-host.elf bw2-host.smdh
.PHONY: clean
