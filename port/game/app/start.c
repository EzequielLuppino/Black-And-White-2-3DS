/*
 * The game's side of the 3DS program: mount the data pack, write the
 * firmware's state into the port's memory, start the virtual ARM7 services,
 * and run the game's own entry point.
 */
#include <nitro.h>
#include <nitro_port.h>
#include <nitro_port_fs.h>
#include <nitro_port_options.h>

#include <string.h>

#include "bw2.h"

/* The build IDs the pack's builder writes (port/builder/pack.py) */
#define BW2_PAK_BUILD_ID_BLACK2 "black2-nitrofs-1"
#define BW2_PAK_BUILD_ID_WHITE2 "white2-nitrofs-1"

void BW2Main(void);

/* The user's settings, as the DS's firmware would have left them. A later
 * version reads them from the 3DS's own settings; for now the defaults are
 * the American ones of the ROM. */
static int sPakIsWhite2;
static const u16 sNickname[] = { 'B', 'W', '2', 0 };

void NitroPort_Start(const char *pakPath, const char *manifestPath, const char *savePath)
{
    NitroPortFirmware firmware;
    PakResult pak;

    NitroPort_SetSavePath(savePath);

    if (NitroPort_GameFile()[0] != '\0') {
        /* (the player's own .nds, checked at the start: main_3ds.c) */
        NitroPort_Log("[pokebw2] opening the game file %s", NitroPort_GameFile());
        pak = NitroPort_OpenRom(NitroPort_GameFile());
    } else {
        NitroPort_Log("[pokebw2] opening the data pack %s", pakPath);
        pak = NitroPort_OpenPak(pakPath, manifestPath, BW2_PAK_BUILD_ID_BLACK2);
    }
    if (pak == PAK_ERR_BUILD_ID) {
        /* A White 2 pack: the same program plays both. */
        pak = NitroPort_OpenPak(pakPath, manifestPath, BW2_PAK_BUILD_ID_WHITE2);
        sPakIsWhite2 = 1;
    }
    if (pak != PAK_OK) {
        NitroPort_Log("[nitro] cannot open the data pack %s (error %d)", pakPath, (int)pak);
    } else {
        NitroPort_Log("[pokebw2] data pack opened");
    }

    memset(&firmware, 0, sizeof(firmware));
    firmware.nickname = sNickname;
    firmware.language = 1; /* English */
    firmware.birthMonth = 1;
    firmware.birthDay = 1;
    firmware.favoriteColor = 0;
    firmware.macAddress[0] = 0x00;
    firmware.macAddress[1] = 0x09;
    firmware.macAddress[2] = 0xBF;
    NitroPortPlatform_MacTail(&firmware.macAddress[3]);
    NitroPort_Log("[pokebw2] the DS's MAC address 00:09:bf:%02x:%02x:%02x", firmware.macAddress[3],
                  firmware.macAddress[4], firmware.macAddress[5]);
    NitroPort_BootFirmware(&firmware);

    /* The port has no cartridge, so the ROM header's tables are empty. Every
     * offset must read as one the DS mode may use: the DSi-only part starts
     * as far into the ROM as the field can say. */
    ((CARDRomHeader *)HW_ROM_HEADER_BUF)->twlRegionStart = 0xFFFF;
    /* The cartridge's identity, which the online login sends (DWC stops the
     * game when the game code is empty): from the player's ROM, or the US
     * cartridges' with a data pack. */
    {
        unsigned char id[0x20];

        if (!NitroPort_RomIdentity(id)) {
            memset(id, 0, sizeof(id));
            memcpy(id, sPakIsWhite2 ? "POKEMON W2\0\0IRDO01" : "POKEMON B2\0\0IREO01", 18);
        }
        memcpy((void *)HW_ROM_HEADER_BUF, id, 0x14);
        ((u8 *)HW_ROM_HEADER_BUF)[0x1e] = id[0x1e];
    }

    NitroPort_InitArm7Services();

    /* The program's overlays, for the SDK's overlay loads */
    NitroPort_SetGameOverlays();

    NitroPort_Log("[pokebw2] starting the game");
    BW2Main();
}
