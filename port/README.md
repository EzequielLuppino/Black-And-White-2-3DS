# port/

The 3DS port. Installing, building and the credits are in the [README at the repository's root](../README.md);
the architecture, the compatibility layer, the graphics and every performance step are in
[docs/3ds-port.md](../docs/3ds-port.md).

- `nitro/`: the NitroSDK compatibility layer (OS, FS, GX, sound, the 2D renderer) and the ARM7 services.
- `game/`: the program: `app/main_3ds.c` (start-up, the display and present threads), the GPU renderer
  (`app/port_gx3d_pica.c`), the menus' look (`app/port_osd.c`, `app/port_lowermenu.c`), the game-file browser
  (`app/port_rompick.c`), and the debug harness (`app/debug/`, `PORT_DEBUG=1` builds).
- `pak/`: the reader of the game's files: the player's `.nds` in place (`pak_open_nds`), or a data pack.
- `builder/`: the optional PC tools that make a data pack from a ROM (the old way; not needed any more).
- `text_ids/`: the message IDs' names and numbers, generated from the decompilation's text, no text in them.
- `tools/`: build helpers and the network console script.
