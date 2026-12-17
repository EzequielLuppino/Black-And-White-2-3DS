/* The DS's sound channels on the 3DS's DSP's voices (an Old 3DS):
 * port_sound_dsp.c. */
#ifndef PORT_SOUND_DSP_H
#define PORT_SOUND_DSP_H

#include <3ds.h>

/* After ndspInit: the PSG's tables, the voices, the DSP's frame clock. 0 if
 * it couldn't (no linear memory): the CPU mixer then, as before. */
int NitroPortDsp_Init(void);
int NitroPortDsp_On(void);
/* The sound thread's loop while *running: the driver on the DSP's clock,
 * the CPU's channels (streams) into channel 0's nbufs buffers of frames. */
void NitroPortDsp_Run(volatile int *running, ndspWaveBuf *bufs, int nbufs, int frames);
/* (debug) the [snddsp] line, its counts since the last */
void NitroPortDsp_LogStats(void);

#endif
