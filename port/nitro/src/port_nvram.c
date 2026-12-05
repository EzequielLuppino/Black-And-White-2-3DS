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
 * The Wi-Fi configuration that the DWC library looks for here (the first
 * word of the user settings is its offset divided by 8, lib/dwc/src/bm/
 * dwc_nvram.c; 0x7FC0 puts it at 0x3FA00, as on a DS) holds one connection,
 * set up as a DS's Wi-Fi settings would be: the port's virtual access point
 * (port_wm.c, "BW2-3DS", no WEP, DHCP) and a DNS server, Kaeru WFC's by
 * default (settings.txt's wfc_dns), the community's replacement for the
 * Nintendo Wi-Fi Connection. Its four pages of 0x100 bytes (DWCMemPage,
 * lib/dwc/include/dwc/bm.h, each with its CRC-16) are kept in nvram.bin
 * beside the save whenever the game writes them: the Wi-Fi ID the game makes
 * at its first connection, and so its friend code, stays the same.
 */
#include <nitro.h>
#include <nitro_port.h>

#include <stdio.h>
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
 * there by 0x400 bytes: 0x7FC0 puts it at 0x3FA00, near the flash's end, as
 * on a DS (at 0 it lay under the user settings at 0x20 and the version at
 * 0x1FE, which broke two of its pages: the game reset them every start) */
#define NVRAM_WIFI_SETTINGS_OFFSET 0x7fc0
#define WIFI_BASE (NVRAM_WIFI_SETTINGS_OFFSET * 8 - 0x400)

/* The words of the command that is arriving, and how many have come */
#define NVRAM_WORDS 8
static u32 sWords[NVRAM_WORDS];
static u32 sWordCount;
static BOOL sWriteEnabled;

/* The flash image, made once from the settings that the boot firmware left */
static u8 sFlash[NVRAM_BYTES];
static BOOL sFlashReady;

/* ------------------------------------------------- the Wi-Fi settings */

#define WIFI_PAGES 4
#define WIFI_PAGE_BYTES 0x100
#define WIFI_BYTES (WIFI_PAGES * WIFI_PAGE_BYTES)
/* (DWCBMApInfo's fields, lib/dwc/include/dwc/bm.h) */
#define AP_SSID 0x40
#define AP_IP 0xc0
#define AP_DNS0 0xc8
#define AP_DNS1 0xcc
#define AP_WEP_MODE 0xe6
#define AP_SET_TYPE 0xe7
#define AP_STATE 0xef
#define PAGE_CRC 0xfe
#define SET_TYPE_NONE 0xff

const char NitroPort_WifiSsid[] = "BW2-3DS";
static char sNvramPath[256];
static u8 sDns[4] = { 178, 62, 43, 212 };   /* Kaeru WFC */

void NitroPort_SetNvramPath(const char *path)
{
    snprintf(sNvramPath, sizeof(sNvramPath), "%s", path != NULL ? path : "");
}

void NitroPort_SetWifiDns(const u8 dns[4])
{
    memcpy(sDns, dns, 4);
}

void NitroPort_GetWifiDns(u8 dns[4])
{
    memcpy(dns, sDns, 4);
}

/* CRC-16/ARC (the reflected 0xA001, from 0), as MATH_CalcCRC16 with the
 * table DWC makes */
static u16 crc16(const u8 *data, u32 size)
{
    u16 crc = 0;
    u32 i;
    int b;

    for (i = 0; i < size; i++) {
        crc ^= data[i];
        for (b = 0; b < 8; b++) {
            crc = (crc & 1) ? (u16)((crc >> 1) ^ 0xa001) : (u16)(crc >> 1);
        }
    }
    return crc;
}

static void seal_page(u8 *page)
{
    u16 crc = crc16(page, PAGE_CRC);

    page[PAGE_CRC] = (u8)crc;
    page[PAGE_CRC + 1] = (u8)(crc >> 8);
}

/* The pages from nvram.bin, or new ones; then the first connection set to
 * the virtual access point and the DNS server, whatever it held (the Wi-Fi
 * ID after it kept). */
static void make_wifi_pages(u8 *pages)
{
    FILE *f = sNvramPath[0] ? fopen(sNvramPath, "rb") : NULL;
    BOOL loaded = FALSE;
    int i;

    if (f != NULL) {
        loaded = fread(pages, 1, WIFI_BYTES, f) == WIFI_BYTES;
        fclose(f);
    }
    if (!loaded) {
        memset(pages, 0, WIFI_BYTES);
        for (i = 1; i < 3; i++) {
            pages[i * WIFI_PAGE_BYTES + AP_SET_TYPE] = SET_TYPE_NONE;
        }
    }
    memset(pages, 0, 0xf0);   /* (the connection; the Wi-Fi ID at 0xf0 stays) */
    memcpy(pages + AP_SSID, NitroPort_WifiSsid, sizeof(NitroPort_WifiSsid) - 1);
    memcpy(pages + AP_DNS0, sDns, 4);
    memcpy(pages + AP_DNS1, sDns, 4);
    pages[AP_WEP_MODE] = 0;
    pages[AP_SET_TYPE] = 0;
    /* (the first two pages carry the mask of the connections in use) */
    pages[AP_STATE] = 1;
    pages[WIFI_PAGE_BYTES + AP_STATE] = 1;
    for (i = 0; i < WIFI_PAGES; i++) {
        seal_page(pages + i * WIFI_PAGE_BYTES);
    }
    NitroPort_Log("[nvram] Wi-Fi settings: access point %s, DNS %u.%u.%u.%u (%s)", NitroPort_WifiSsid, sDns[0],
                  sDns[1], sDns[2], sDns[3], loaded ? "nvram.bin" : "new");
}

static void save_wifi_pages(void)
{
    char temp[sizeof(sNvramPath) + 8];
    FILE *f;

    if (!sNvramPath[0]) {
        return;
    }
    snprintf(temp, sizeof(temp), "%s.new", sNvramPath);
    f = fopen(temp, "wb");
    if (f == NULL) {
        return;
    }
    if (fwrite(sFlash + WIFI_BASE, 1, WIFI_BYTES, f) != WIFI_BYTES || fclose(f) != 0) {
        remove(temp);
        return;
    }
    remove(sNvramPath);
    rename(temp, sNvramPath);
}

static void make_flash(void)
{
    OSSystemWork *work = OS_GetSystemWork();

    if (sFlashReady) {
        return;
    }
    sFlashReady = TRUE;
    memset(sFlash, 0xff, sizeof(sFlash));
    make_wifi_pages(sFlash + WIFI_BASE);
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
            if (address < WIFI_BASE + WIFI_BYTES && address + size > WIFI_BASE) {
                save_wifi_pages();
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
