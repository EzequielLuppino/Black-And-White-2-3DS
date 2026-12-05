/*
 * The ARM7's side of the NVRAM, the firmware's flash (nitro/nvram.h).
 *
 * The ARM9's library (lib/nitro/src/nvram) sends the flash's commands over
 * the NVRAM PXI tag: write enable and disable, read status, read bytes, page
 * write, and the software reset. The port keeps a flash image in memory,
 * erased to 0xFF like a blank chip, with the user settings that
 * NitroPort_BootFirmware made in the shared memory at the offset the flash
 * keeps them (0x20) and a version at 0x1FE that says the console has no TWL
 * pages.
 *
 * The Wi-Fi configuration that the DWC library looks for here is left empty:
 * nothing sets it up, and a game that asks for it reads 0xFF. The first word
 * of the user settings is the offset of that configuration divided by 8
 * (see lib/dwc/src/bm/dwc_nvram.c); 0x80 puts it at the start of the image,
 * where the DWC's four pages of 0x100 bytes are.
 */
#include <nitro.h>
#include <nitro_port.h>

#include <string.h>

/* The framing of the words that the ARM9 sends, as nitro/nvram.h's library
 * uses it: the first has the start bit and the command in bits 8 to 14, the
 * others their index in bits 16 to 22 and 16 bits of data, and the last the
 * end bit */
#define NVRAM_PXI_START_BIT 0x02000000
#define NVRAM_PXI_END_BIT 0x01000000
#define NVRAM_PXI_COMMAND_MASK 0x7f00
#define NVRAM_PXI_COMMAND_SHIFT 8
#define NVRAM_PXI_RESULT_DATA_MASK 0xff

/* The commands */
#define NVRAM_PXI_COMMAND_WREN 0x20
#define NVRAM_PXI_COMMAND_WRDI 0x21
#define NVRAM_PXI_COMMAND_RDSR 0x22
#define NVRAM_PXI_COMMAND_READ 0x23
#define NVRAM_PXI_COMMAND_PW 0x25
#define NVRAM_PXI_COMMAND_SR 0x2d

/* The flash of a DS: 256 KiB, and where its settings live */
#define NVRAM_BYTES 0x40000
#define NVRAM_USER_SETTINGS_ADDRESS 0x20
#define NVRAM_USER_SETTINGS_BYTES 0x80
#define NVRAM_VERSION_ADDRESS 0x1fe
#define NVRAM_VERSION_NO_TWL_PAGES 0x10
/* The Wi-Fi configuration's address, in units of 8 bytes, counted back from
 * the user settings by 0x400 bytes: 0x80 puts it at 0. */
#define NVRAM_WIFI_SETTINGS_OFFSET 0x80

/* The words of the command that is arriving, and how many have come */
#define NVRAM_WORDS 8
static u32 sWords[NVRAM_WORDS];
static u32 sWordCount;
static BOOL sWriteEnabled;

/* The flash image, made once from the settings that the boot firmware left */
static u8 sFlash[NVRAM_BYTES];
static BOOL sFlashReady;

static void make_flash(void)
{
    OSSystemWork *work = OS_GetSystemWork();

    if (sFlashReady) {
        return;
    }
    sFlashReady = TRUE;
    memset(sFlash, 0xff, sizeof(sFlash));
    memcpy(sFlash + NVRAM_USER_SETTINGS_ADDRESS, work->nvramUserInfo,
           NVRAM_USER_SETTINGS_BYTES);
    sFlash[NVRAM_USER_SETTINGS_ADDRESS] = NVRAM_WIFI_SETTINGS_OFFSET & 0xff;
    sFlash[NVRAM_USER_SETTINGS_ADDRESS + 1] = NVRAM_WIFI_SETTINGS_OFFSET >> 8;
    sFlash[NVRAM_VERSION_ADDRESS] = NVRAM_VERSION_NO_TWL_PAGES;
}

/* The 16 bits of data of a word after the first, and the low byte of the
 * first */
static u32 word_data(u32 index)
{
    return sWords[index] & 0xffff;
}

static void reply(u32 command)
{
    NitroPort_Arm7Reply(PXI_FIFO_TAG_NVRAM, (command << NVRAM_PXI_COMMAND_SHIFT), FALSE);
}

void NitroPort_HandleNvram(int tag, u32 data, BOOL err)
{
    u32 command;
    u32 address;
    u32 size;
    void *buffer;
    u32 i;
    (void)tag;
    (void)err;

    make_flash();

    if (data & NVRAM_PXI_START_BIT) {
        sWordCount = 0;
    }
    if (sWordCount < NVRAM_WORDS) {
        sWords[sWordCount] = data;
    }
    sWordCount++;
    if ((data & NVRAM_PXI_END_BIT) == 0) {
        return;
    }

    command = (sWords[0] & NVRAM_PXI_COMMAND_MASK) >> NVRAM_PXI_COMMAND_SHIFT;
    switch (command) {
    case NVRAM_PXI_COMMAND_WREN:
        sWriteEnabled = TRUE;
        break;
    case NVRAM_PXI_COMMAND_WRDI:
        sWriteEnabled = FALSE;
        break;
    case NVRAM_PXI_COMMAND_RDSR: {
        /* The status byte goes where the three words say: the high byte in
         * the first word, the middle in the second, the low in the third. */
        u32 target = ((sWords[0] & 0xff) << 24) | (word_data(1) << 8) | ((sWords[2] >> 8) & 0xff);
        *(u8 *)(uptr)target = 0;
        break;
    }
    case NVRAM_PXI_COMMAND_READ:
        address = ((sWords[0] & 0xff) << 16) | word_data(1);
        size = (word_data(2) << 16) | word_data(3);
        buffer = (void *)(uptr)((word_data(4) << 16) | word_data(5));
        if (address + size > NVRAM_BYTES) {
            size = (address < NVRAM_BYTES) ? NVRAM_BYTES - address : 0;
        }
        for (i = 0; i < size; i++) {
            ((u8 *)buffer)[i] = sFlash[address + i];
        }
        NitroPort_Log("[nvram] rd %05lx %lu -> %02x %02x", (unsigned long)address, (unsigned long)size,
                      size > 0 ? ((u8 *)buffer)[0] : 0, size > 1 ? ((u8 *)buffer)[1] : 0);
        break;
    case NVRAM_PXI_COMMAND_PW:
        address = ((sWords[0] & 0xff) << 16) | word_data(1);
        size = word_data(2);
        buffer = (void *)(uptr)((word_data(3) << 16) | word_data(4));
        if (sWriteEnabled && address < NVRAM_BYTES) {
            if (address + size > NVRAM_BYTES) {
                size = NVRAM_BYTES - address;
            }
            /* The ARM9's library has no erase command: a page write must
             * replace the bytes, as the firmware's programmer makes it. */
            for (i = 0; i < size; i++) {
                sFlash[address + i] = ((u8 *)buffer)[i];
            }
        }
        NitroPort_Log("[nvram] pw %05lx %lu <- %02x %02x", (unsigned long)address, (unsigned long)size,
                      size > 0 ? ((u8 *)buffer)[0] : 0, size > 1 ? ((u8 *)buffer)[1] : 0);
        break;
    case NVRAM_PXI_COMMAND_SR:
        break;
    default:
        NitroPort_Unimplemented("NVRAM command");
        break;
    }
    reply(command);
}
