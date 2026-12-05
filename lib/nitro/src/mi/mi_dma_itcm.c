// The ITCM part of NitroSDK's mi_dma.c: set up a DMA channel and wait for its register writes to settle.
#include "nitro/mi.h"
#include "nitro/os.h"
#if defined(SDK_PORT_3DS)
#include "nitro_port.h"
#endif

#if defined(SDK_PORT_3DS)
#define MIi_DMA_CLEAR_DATA_BUF (HW_IOREG + 0x000e0)
#else
#define MIi_DMA_CLEAR_DATA_BUF 0x040000e0
#endif
#define MIi_DUMMY_CNT (MI_DMA_ENABLE | MI_DMA_SRC_FIX | MI_DMA_DEST_FIX | 1)

void MIi_DmaSetParameters(u32 dmaNo, u32 src, u32 dest, u32 ctrl, u32 flags) {
    OSIntrMode interrupts;
    MIDmaRegs *dma;

    if (!(flags & MI_DMA_SET_NO_INTR)) {
        interrupts = OS_DisableInterrupts();
    }

    dma = &MI_DMA_REGS[dmaNo];
    if (flags & MI_DMA_SET_FILL32) {
        vu32 *fill = (vu32 *)(MIi_DMA_CLEAR_DATA_BUF + dmaNo * sizeof(u32));
        *fill = src;
        src = (u32)fill;
    } else if (flags & MI_DMA_SET_FILL16) {
        vu16 *fill = (vu16 *)(MIi_DMA_CLEAR_DATA_BUF + dmaNo * sizeof(u32));
        *fill = src;
        src = (u32)fill;
    }

    dma->src = src;
    dma->dest = dest;
    dma->cnt = ctrl;
#if defined(SDK_PORT_3DS)
    /* The DS's DMA runs by itself once the control word is written; the
     * port's transfers are software, so the write starts it and clears
     * the busy bit when it is done. */
    NitroPort_DmaStart(dmaNo);
#endif

    if (flags & MI_DMA_SET_WAIT) {
        (void)MI_DMA_REGS[0].src;
        (void)MI_DMA_REGS[0].src;
        if (!(flags & MI_DMA_SET_NO_DMA0_FIX) && dmaNo == 0) {
            dma->src = 0;
            dma->dest = 0;
            dma->cnt = MIi_DUMMY_CNT;
        }
    }

    if (!(flags & MI_DMA_SET_NO_INTR)) {
        OS_RestoreInterrupts(interrupts);
    }
    if (flags & MI_DMA_SET_WAIT) {
        (void)MI_DMA_REGS[0].src;
        (void)MI_DMA_REGS[0].src;
    }
}
