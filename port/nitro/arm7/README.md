# The ARM7 sound driver

The DS's sound sequencer ran on its ARM7. The port runs the original driver on an audio clock instead of rewriting it
(see "Audio" in [docs/3ds-port.md](../../../docs/3ds-port.md)).

`src/` and `include/` come from ntrtwl's [NitroSDK](https://github.com/ntrtwl/NitroSDK) decompilation, at revision
`eaae40f199c0a8827947afbc33227b6ba2f9d45c` (the one pret's pokeplatinum pins): `src/` is its
`libraries/snd/src` (the ARM7 and common files), `include/` its `include` tree. The port's changes are small, under
`SDK_PORT_3DS`: the driver is compiled with `SDK_ARM7`, and `port/nitro/Makefile` renames its global symbols to
`N7_*` so they don't collide with the game's ARM9 sound library.
