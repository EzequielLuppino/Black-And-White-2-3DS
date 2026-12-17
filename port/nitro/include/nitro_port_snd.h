/*
 * The original NitroSDK ARM7 sound driver, as the port builds it
 * (port/nitro/arm7/): its globals are renamed N7_* there, so that its
 * SND_Init, SNDi_Work and the rest don't collide with the ARM9 library's.
 * Only what port_snd.c drives is declared.
 */
#ifndef NITRO_PORT_SND_H
#define NITRO_PORT_SND_H

#include <nitro.h>

#ifdef __cplusplus
extern "C" {
#endif

void N7_SND_Init(u32 priority);
void N7_SND_CommandProc(void);
void N7_SND_UpdateExChannel(void);
void N7_SND_SeqMain(BOOL periodic);
void N7_SND_ExChannelMain(BOOL periodic);
void N7_SND_UpdateSharedWork(void);
u16 N7_SND_CalcRandom(void);
u32 N7_SND_GetLockedChannel(u32 flags);

#ifdef __cplusplus
}
#endif
#endif
