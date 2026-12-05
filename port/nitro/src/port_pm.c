/*
 * The ARM7's side of power management (nitro/pm.h).
 *
 * The ARM9's library (lib/nitro/src/spi/pm.c) sends one or two PXI words
 * with the power management's tag: the first has SPI_PXI_START_BIT and the
 * command in bits 8 to 14, the second SPI_PXI_END_BIT, its index and a
 * halfword of data. This file keeps the power chip's registers, answers the
 * requests the game makes, and acknowledges the sleep. The console's real
 * power stays the program's (it is a 3DS, not a DS).
 *
 * The command and request numbers, and the registers, are the ones that the
 * ARM9's library uses; nitro/pm.h names its public results and settings.
 */
#include <nitro.h>
#include <nitro_port.h>

/* The framing of the words the ARM9 sends */
#define SPI_PXI_START_BIT 0x02000000
#define SPI_PXI_END_BIT 0x01000000
#define PM_PXI_COMMAND(command) ((command) << 8)
#define PM_PXI_INDEX(index) ((index) << 16)
#define SPI_PXI_RESULT_COMMAND_MASK 0x7f00
#define SPI_PXI_RESULT_COMMAND_SHIFT 8
#define SPI_PXI_RESULT_DATA_MASK 0xff
#define SPI_PXI_DATA_MASK 0xffff

/* The commands */
#define SPI_PXI_COMMAND_PM_SYNC 0x60
#define PM_PXI_COMMAND_REQUEST 0x61
#define PM_PXI_COMMAND_SLEEP_START 0x62
#define PM_PXI_COMMAND_WOKE_UP 0x63

/* The requests, in the low byte of the first word */
#define PM_UTIL_LED_ON 1
#define PM_UTIL_LED_BLINK_HIGH_SPEED 2
#define PM_UTIL_LED_BLINK_LOW_SPEED 3
#define PM_UTIL_LCD1_BACKLIGHT_ON 4
#define PM_UTIL_LCD1_BACKLIGHT_OFF 5
#define PM_UTIL_LCD2_BACKLIGHT_ON 6
#define PM_UTIL_LCD2_BACKLIGHT_OFF 7
#define PM_UTIL_LCD12_BACKLIGHT_ON 8
#define PM_UTIL_LCD12_BACKLIGHT_OFF 9
#define PM_UTIL_FORCE_POWER_OFF 0xe
#define PM_REQ_READ_REGISTER 0xf
#define PM_REQ_SET_AMP 0x10
#define PM_REQ_SET_AMP_GAIN 0x11
#define PM_REQ_SET_LED_PATTERN 0x12
#define PM_REQ_SHUTDOWN 0x13
#define PM_REQ_RESET 0x14
#define PM_REQ_SET_AMP_GAIN_LEVEL 0x16

/* The registers that PM_REQ_READ_REGISTER reads, and the bits of the
 * backlight one: the bottom screen's (LCD1) and the top screen's (LCD2) */
#define PM_REG_BATTERY 0
#define PM_REG_BATTERY_LEVEL 1
#define PM_REG_BACKLIGHT 3
#define PM_REG_AMP 6
#define PM_REG_LED_PATTERN 8
#define PMIC_REG_NUMS 9
#define PMIC_CTL_BKLT1 0x04
#define PMIC_CTL_BKLT2 0x08

/* The LED pattern that the game starts with: on */
#define PM_LED_PATTERN_ON 1

static u8 sRegisters[PMIC_REG_NUMS];
static u32 sCommand;
static u32 sFirstByte;
static BOOL sPending;
static BOOL sWakePending;

void NitroPort_ResetPmState(void)
{
    unsigned int i;

    for (i = 0; i < PMIC_REG_NUMS; ++i) {
        sRegisters[i] = 0;
    }
    /* Both backlights are on, the battery is high (its register reads 0),
     * and the amplifier starts off. */
    sRegisters[PM_REG_BACKLIGHT] = PMIC_CTL_BKLT1 | PMIC_CTL_BKLT2;
    sRegisters[PM_REG_LED_PATTERN] = PM_LED_PATTERN_ON;
    sPending = FALSE;
    sWakePending = FALSE;
    sCommand = 0;
    sFirstByte = 0;
}

/* The reply to a command: the command in bits 8 to 14 and a byte of data */
static void reply(u32 command, u32 value)
{
    NitroPort_Arm7Reply(PXI_FIFO_TAG_PM,
                        PM_PXI_COMMAND(command) | (value & SPI_PXI_RESULT_DATA_MASK), FALSE);
}

static void apply_utility(u32 request)
{
    switch (request) {
    case PM_UTIL_LCD1_BACKLIGHT_ON:
        sRegisters[PM_REG_BACKLIGHT] |= PMIC_CTL_BKLT1;
        break;
    case PM_UTIL_LCD1_BACKLIGHT_OFF:
        sRegisters[PM_REG_BACKLIGHT] &= (u8)~PMIC_CTL_BKLT1;
        break;
    case PM_UTIL_LCD2_BACKLIGHT_ON:
        sRegisters[PM_REG_BACKLIGHT] |= PMIC_CTL_BKLT2;
        break;
    case PM_UTIL_LCD2_BACKLIGHT_OFF:
        sRegisters[PM_REG_BACKLIGHT] &= (u8)~PMIC_CTL_BKLT2;
        break;
    case PM_UTIL_LCD12_BACKLIGHT_ON:
        sRegisters[PM_REG_BACKLIGHT] |= PMIC_CTL_BKLT1 | PMIC_CTL_BKLT2;
        break;
    case PM_UTIL_LCD12_BACKLIGHT_OFF:
        sRegisters[PM_REG_BACKLIGHT] &= (u8)~(PMIC_CTL_BKLT1 | PMIC_CTL_BKLT2);
        break;
    case PM_UTIL_FORCE_POWER_OFF:
        /* The 3DS's power is the player's: acknowledge and keep running. */
        NitroPort_Log("[nitro] the game asked for the power off");
        break;
    default:
        break;
    }
}

static void finish_request(u32 request, u32 data)
{
    u32 value = 0;

    switch (request) {
    case PM_REQ_READ_REGISTER:
        value = data < PMIC_REG_NUMS ? sRegisters[data] : 0;
        break;
    case PM_REQ_SET_AMP:
        sRegisters[PM_REG_AMP] = data != 0;
        break;
    case PM_REQ_SET_LED_PATTERN:
        sRegisters[PM_REG_LED_PATTERN] = (u8)data;
        break;
    case PM_REQ_SET_AMP_GAIN:
    case PM_REQ_SET_AMP_GAIN_LEVEL:
        break;
    case PM_REQ_SHUTDOWN:
    case PM_REQ_RESET:
        NitroPort_Log("[nitro] the game asked for the console's %s",
                      request == PM_REQ_SHUTDOWN ? "shutdown" : "reset");
        break;
    default:
        apply_utility(request);
        break;
    }
    /* The answer to a request has the request's number in the command and
     * the byte in the data; the ARM9's callback takes it for the result and
     * for the value that a read returns. */
    reply(PM_PXI_COMMAND_REQUEST, value);
}

static void finish_command(u32 command, u32 first, u32 data)
{
    switch (command) {
    case PM_PXI_COMMAND_REQUEST:
        finish_request(first, data);
        break;
    case SPI_PXI_COMMAND_PM_SYNC:
        reply(SPI_PXI_COMMAND_PM_SYNC, 0);
        break;
    case PM_PXI_COMMAND_SLEEP_START:
        reply(PM_PXI_COMMAND_SLEEP_START, 0);
        /* The ARM7 wakes the system on its own: the port sends the wake-up
         * word at the next V-blank, so the game's sleep loop ends. */
        sWakePending = TRUE;
        break;
    default:
        reply(command, 0);
        break;
    }
}

void NitroPort_HandlePm(int tag, u32 data, BOOL err)
{
    (void)tag;
    if (err) {
        /* The ARM9's library sends the words without the error bit; an
         * error is not a command. */
        return;
    }
    if (data & SPI_PXI_START_BIT) {
        sCommand = (data & SPI_PXI_RESULT_COMMAND_MASK) >> SPI_PXI_RESULT_COMMAND_SHIFT;
        sFirstByte = data & SPI_PXI_RESULT_DATA_MASK;
        sPending = (data & SPI_PXI_END_BIT) == 0;
        if (!sPending) {
            finish_command(sCommand, sFirstByte, 0);
        }
        return;
    }
    if (!sPending) {
        return;
    }
    if (data & SPI_PXI_END_BIT) {
        sPending = FALSE;
        finish_command(sCommand, sFirstByte, data & SPI_PXI_DATA_MASK);
    }
}

/* The wake-up word, once per sleep, at the V-blank that the port raises */
void NitroPort_PmVBlank(void)
{
    if (!sWakePending) {
        return;
    }
    sWakePending = FALSE;
    NitroPort_Arm7Reply(PXI_FIFO_TAG_PM, PM_PXI_COMMAND(PM_PXI_COMMAND_WOKE_UP), FALSE);
}
