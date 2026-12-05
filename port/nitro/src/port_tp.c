/*
 * The ARM7's side of the touch panel (nitro/tp.h).
 *
 * The ARM9's library (lib/nitro/src/spi/tp.c) asks for a sample, or for
 * automatic sampling, with one or two words on the touch panel's PXI tag.
 * The ARM7 writes the sample to the shared memory, as a word of bit fields,
 * and answers. The program gives screen positions (256x192, the DS's lower
 * screen); the panel reports raw readings, which the game turns back into
 * screen positions with the calibration in the settings (TP_GetUserInfo).
 * The calibration NitroPort_BootFirmware stores maps a screen position to
 * raw = position * NITRO_PORT_TP_RAW_SCALE, so that is what is reported.
 */
#include <nitro.h>
#include <nitro_port.h>

/* The framing of the words the ARM9 sends, and the commands */
#define SPI_PXI_START_BIT 0x02000000
#define SPI_PXI_END_BIT 0x01000000
#define TP_PXI_COMMAND(command) ((command) << 8)
#define SPI_PXI_RESULT_COMMAND_MASK 0x7f00
#define SPI_PXI_RESULT_COMMAND_SHIFT 8
#define SPI_PXI_RESULT_DATA_MASK 0xff

#define SPI_PXI_COMMAND_TP_SAMPLING 0
#define SPI_PXI_COMMAND_TP_AUTO_ON 1
#define SPI_PXI_COMMAND_TP_AUTO_OFF 2
/* Sent with every sample of the automatic sampling */
#define SPI_PXI_COMMAND_TP_AUTO_SAMPLING 0x10

#define TP_PXI_RESULT_SUCCESS 0
#define TP_PXI_RESULT_INVALID_COMMAND 1

/* A sample as the ARM7 writes it, in the two halfwords of the shared memory
 * (the layout is the ARM9 library's: x and y of 12 bits, then the bits) */
typedef union SPITpData {
    u32 raw;
    u16 halfs[2];
    struct {
        u32 x : 12;
        u32 y : 12;
        u32 touch : 1;
        u32 validity : 2;
        u32 reserved : 5;
    } e;
} SPITpData;

static BOOL sAutoSampling;
static BOOL sAwaitAutoConfig;

static void publish_touch(BOOL down, u16 x, u16 y)
{
    OSSystemWork *work = OS_GetSystemWork();
    SPITpData sample;

    sample.raw = 0;
    sample.e.touch = down ? 1 : 0;
    sample.e.x = down ? (u16)((x > 255 ? 255 : x) * NITRO_PORT_TP_RAW_SCALE) : 0;
    sample.e.y = down ? (u16)((y > 191 ? 191 : y) * NITRO_PORT_TP_RAW_SCALE) : 0;
    sample.e.validity = TP_VALIDITY_VALID;
    work->touchPanelX = sample.halfs[0];
    work->touchPanelY = sample.halfs[1];
}

void NitroPort_ResetTouchState(void)
{
    sAutoSampling = FALSE;
    sAwaitAutoConfig = FALSE;
    publish_touch(FALSE, 0, 0);
}

void NitroPort_SetTouch(BOOL down, u16 x, u16 y)
{
    publish_touch(down, x, y);
    if (sAutoSampling) {
        /* A sample of the automatic sampling has no end bit: the ARM9's
         * callback takes it for the newest sample of its ring. */
        NitroPort_Arm7Reply(PXI_FIFO_TAG_TOUCHPANEL,
                            TP_PXI_COMMAND(SPI_PXI_COMMAND_TP_AUTO_SAMPLING), FALSE);
    }
}

static void complete(u32 command)
{
    NitroPort_Arm7Reply(PXI_FIFO_TAG_TOUCHPANEL,
                        SPI_PXI_END_BIT | TP_PXI_COMMAND(command) | TP_PXI_RESULT_SUCCESS, FALSE);
}

void NitroPort_HandleTp(int tag, u32 data, BOOL err)
{
    u32 command;
    (void)tag;

    if (err) {
        /* The ARM9's library sends the words without the error bit. */
        return;
    }
    if (sAwaitAutoConfig) {
        if (data & SPI_PXI_END_BIT) {
            sAwaitAutoConfig = FALSE;
            sAutoSampling = TRUE;
            complete(SPI_PXI_COMMAND_TP_AUTO_ON);
        }
        return;
    }
    if (!(data & SPI_PXI_START_BIT)) {
        return;
    }
    command = (data & SPI_PXI_RESULT_COMMAND_MASK) >> SPI_PXI_RESULT_COMMAND_SHIFT;

    switch (command) {
    case SPI_PXI_COMMAND_TP_SAMPLING:
        complete(command);
        break;
    case SPI_PXI_COMMAND_TP_AUTO_ON:
        if (!(data & SPI_PXI_END_BIT)) {
            sAwaitAutoConfig = TRUE;
        } else {
            sAutoSampling = TRUE;
            complete(command);
        }
        break;
    case SPI_PXI_COMMAND_TP_AUTO_OFF:
        sAutoSampling = FALSE;
        complete(command);
        break;
    default:
        NitroPort_Arm7Reply(PXI_FIFO_TAG_TOUCHPANEL,
                            SPI_PXI_END_BIT | TP_PXI_COMMAND(command) | TP_PXI_RESULT_INVALID_COMMAND, FALSE);
        break;
    }
}
