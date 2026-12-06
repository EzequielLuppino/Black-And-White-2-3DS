/*
 * The ARM7's side of the clock chip (nitro/rtc.h).
 *
 * The ARM9's library (lib/nitro/src/rtc) sends one word with the clock's PXI
 * tag: the command in bits 8 to 14. The ARM7 reads the chip, leaves the date
 * and the time as BCD bit fields in the shared memory (the ARM9's
 * real_time_clock, at the end of the system work) and answers with the
 * command and the result. The port answers from the 3DS's clock, as local
 * time, which is what the settings' offset means.
 */
#include <nitro.h>
#include <nitro_port.h>

#include <string.h>
#include <stdlib.h>
#include <time.h>

/* The commands and results, as nitro/rtc.h names them */
#define RTC_PXI_COMMAND_MASK 0x7f00
#define RTC_PXI_COMMAND_SHIFT 8
#define RTC_PXI_COMMAND_READ_DATETIME 0x10
#define RTC_PXI_COMMAND_READ_DATE 0x11
#define RTC_PXI_COMMAND_READ_TIME 0x12
#define RTC_PXI_COMMAND_WRITE_STATUS2 0x27
#define RTC_PXI_COMMAND_INTERRUPT 0x30
#define RTC_PXI_RESULT_SUCCESS 0
#define RTC_PXI_RESULT_INVALID_COMMAND 1
#define RTC_PXI_RESULT_FATAL_ERROR 4

static u32 bcd(unsigned int decimal)
{
    return ((decimal / 10u) << 4) | (decimal % 10u);
}

/* The date word: the year in its low byte, then the month, the day and the
 * day of the week (0 is Sunday), each a BCD field */
static u32 date_word(const struct tm *now)
{
    return bcd((unsigned int)((now->tm_year + 1900) % 100)) |
           (bcd((unsigned int)(now->tm_mon + 1)) << 8) |
           (bcd((unsigned int)now->tm_mday) << 16) |
           ((u32)now->tm_wday << 24);
}

/* The time word: the hour, whether it is after noon, the minute and the
 * second */
static u32 time_word(const struct tm *now)
{
    return bcd((unsigned int)now->tm_hour) |
           ((now->tm_hour >= 12 ? 1u : 0u) << 6) |
           (bcd((unsigned int)now->tm_min) << 8) |
           (bcd((unsigned int)now->tm_sec) << 16);
}

extern int NitroPort_ReplayClock(long long *seconds);

void NitroPort_HandleRtc(int tag, u32 data, BOOL err)
{
    u32 command = (data & RTC_PXI_COMMAND_MASK) >> RTC_PXI_COMMAND_SHIFT;
    u32 status = RTC_PXI_RESULT_SUCCESS;
    u32 *raw = OS_GetSystemWork()->real_time_clock;
    (void)tag;

    if (err) {
        NitroPort_Arm7Reply(PXI_FIFO_TAG_RTC,
                            (command << RTC_PXI_COMMAND_SHIFT) | RTC_PXI_RESULT_FATAL_ERROR, FALSE);
        return;
    }

    switch (command) {
    case RTC_PXI_COMMAND_READ_DATETIME:
    case RTC_PXI_COMMAND_READ_DATE:
    case RTC_PXI_COMMAND_READ_TIME: {
        time_t seconds = time(NULL);
        struct tm *local;
        struct tm now;
        long long replay;

        /* (a recording's or a playback's clock: NitroPort_ReplayClock) */
        if (NitroPort_ReplayClock(&replay)) {
            seconds = (time_t)replay;
        } else if (getenv("PORT_RTC_MINUTES") != NULL) {
            /* (PORT_RTC_MINUTES=N in env.txt, for testing: the DS's clock
             * that many minutes ahead of the 3DS's, past a game's wait such
             * as Random Matchup's hour after a lost connection) */
            seconds += (time_t)atol(getenv("PORT_RTC_MINUTES")) * 60;
        }

        if (seconds == (time_t)-1 || !(local = localtime(&seconds))) {
            status = RTC_PXI_RESULT_FATAL_ERROR;
            break;
        }
        now = *local; /* localtime's storage is shared */
        if (command != RTC_PXI_COMMAND_READ_TIME) {
            raw[0] = date_word(&now);
        }
        if (command != RTC_PXI_COMMAND_READ_DATE) {
            raw[1] = time_word(&now);
        }
        break;
    }
    case RTC_PXI_COMMAND_WRITE_STATUS2:
    case RTC_PXI_COMMAND_INTERRUPT:
        break;
    default:
        status = RTC_PXI_RESULT_INVALID_COMMAND;
        break;
    }
    NitroPort_Arm7Reply(PXI_FIFO_TAG_RTC,
                        (command << RTC_PXI_COMMAND_SHIFT) | status, FALSE);
}
