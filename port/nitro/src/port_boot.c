/*
 * What the DS's firmware and ARM7 have set up by the time a game's main
 * starts, and the buttons.
 *
 * Before the game runs, the DS firmware copies the cartridge's header into
 * main memory and the user's settings (name, birthday, language, touch
 * screen calibration ...) next to it, and the ARM7 keeps the state of the
 * X/Y buttons and the lid there. Games and the SDK read all of these
 * directly. NitroPort_BootFirmware writes the same things into the port's
 * main memory; the program calls it before the game's main.
 */

#include <nitro.h>
#include <nitro_port.h>
#include <string.h>

/* The key register's bits, active low, as GBATEK gives them. */
#define PAD_KEY_A 0x0001
#define PAD_KEY_B 0x0002
#define PAD_KEY_SELECT 0x0004
#define PAD_KEY_START 0x0008
#define PAD_KEY_RIGHT 0x0010
#define PAD_KEY_LEFT 0x0020
#define PAD_KEY_UP 0x0040
#define PAD_KEY_DOWN 0x0080
#define PAD_KEY_R 0x0100
#define PAD_KEY_L 0x0200
#define PAD_KEY_X 0x0400
#define PAD_KEY_Y 0x0800
#define PAD_KEYINPUT_MASK 0x0fff

/* HW_BUTTON_XY_BUF, as the ARM7 keeps it: X, Y and the debug button
 * (1 = not pressed) and the lid (1 = closed). */
#define XY_BUTTON_X 0x0400
#define XY_BUTTON_Y 0x0800
#define XY_BUTTON_DEBUG 0x2000
#define XY_FOLD 0x8000

/* The allowed wireless channels sit right after the settings' MAC address
 * (HW_WM_ALLOWED_CHANNEL_BUF, 0x7a bytes into the settings block). */
#define NVRAM_ALLOWED_CHANNEL_OFFSET 0x7a

void NitroPort_BootFirmware(const NitroPortFirmware *fw)
{
    OSSystemWork *work = OS_GetSystemWork();
    NVRAMConfig *nvram = (NVRAMConfig *)work->nvramUserInfo;
    u32 i;

    /* The cartridge header (the CARD library copies it on to
     * HW_CARD_ROM_HEADER itself). */
    MI_CpuFill8((void *)HW_ROM_HEADER_BUF, 0, HW_CARD_ROM_HEADER_SIZE);
    if (fw->romHeader != NULL) {
        u32 size = fw->romHeaderSize;

        if (size > HW_CARD_ROM_HEADER_SIZE) {
            size = HW_CARD_ROM_HEADER_SIZE;
        }
        MI_CpuCopy8(fw->romHeader, (void *)HW_ROM_HEADER_BUF, size);
    }

    /* The user's settings. */
    memset(nvram, 0, sizeof(*nvram));
    nvram->owner.favoriteColor = (u8)(fw->favoriteColor & 0xF);
    nvram->owner.birthday.month = fw->birthMonth;
    nvram->owner.birthday.day = fw->birthDay;
    for (i = 0; i < OS_OWNERINFO_NICKNAME_MAX && fw->nickname != NULL && fw->nickname[i]; i++) {
        nvram->owner.nickName[i] = fw->nickname[i];
    }
    nvram->owner.nickNameLength = (u8)i;
    nvram->language = (u16)(fw->language & 7);
    nvram->rtcOffset = fw->rtcOffset;
    /* Touch screen calibration: two points whose raw readings are 16 x the
     * screen position (see NITRO_PORT_TP_RAW_SCALE), so the calibration
     * returns the position itself. The DS firmware's values cover the whole
     * screen; a 32/24 origin would shift every touch. */
    nvram->tp.raw_x1 = 0;
    nvram->tp.raw_y1 = 0;
    nvram->tp.dx1 = 0;
    nvram->tp.dy1 = 0;
    nvram->tp.raw_x2 = 255 * NITRO_PORT_TP_RAW_SCALE;
    nvram->tp.raw_y2 = 191 * NITRO_PORT_TP_RAW_SCALE;
    nvram->tp.dx2 = 255;
    nvram->tp.dy2 = 191;
    memcpy(nvram->macAddress, fw->macAddress, 6);
    /* After it, the wireless channels allowed (what WM_GetAllowedChannel
     * reads: 0 would mean no wireless at all). */
    *(u16 *)((u8 *)nvram + NVRAM_ALLOWED_CHANNEL_OFFSET) = NITRO_PORT_WM_CHANNELS;

    /* The game booted from its cartridge (the data pack). The DS's boot code
     * leaves this word, and the card library enables the backup memory only
     * for a ROM boot (CARD_CheckEnabled terminates otherwise). */
    *(u16 *)HW_BOOT_CHECK_INFO_BUF = OS_BOOTTYPE_ROM;

    /* The ARM7's V-blank count starts at zero. */
    *(vu32 *)HW_VBLANK_COUNT_BUF = 0;

    /* No buttons held, lid open. */
    NitroPort_SetButtons(0, FALSE);
    *(u32 *)HW_RESET_PARAMETER_BUF = 0;
}

void NitroPort_SetButtons(u16 held, BOOL lidClosed)
{
    u16 xy = XY_BUTTON_X | XY_BUTTON_Y | XY_BUTTON_DEBUG;

    /* Both are active-low: a 0 bit is a held button. The SDK declares the
     * key register read-only, as it is to the DS's CPU for the game's own
     * pad reads; the ARM7 writes the port's. */
    reg_PAD_KEYINPUT = (u16)(PAD_KEYINPUT_MASK & ~held);
    if (held & PAD_KEY_X) {
        xy &= ~XY_BUTTON_X;
    }
    if (held & PAD_KEY_Y) {
        xy &= ~XY_BUTTON_Y;
    }
    if (lidClosed) {
        xy |= XY_FOLD;
    }
    *(vu16 *)HW_BUTTON_XY_BUF = xy;
}
