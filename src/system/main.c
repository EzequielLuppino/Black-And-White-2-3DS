#include "types.h"
#include "gfl/g3d.h"
#include "gfl/net.h"
#include "gfl/net_system.h"
#include "gfl/overlay.h"
#include "gfl/proc.h"
#include "gfl/sound.h"
#include "gfl/std.h"
#include "nitro/gx.h"
#include "nitro/hw.h"
#include "nitro/mi.h"
#include "nitro/os.h"
#include "pml/poke_party.h"
#include "pml/species_names.h"
#include "save/config.h"
#include "save/high_link.h"
#include "save/join_avenue.h"
#include "save/save_control.h"
#include "save/trainer_data_savedata.h"
#include "system/boot_proc.h"
#include "system/brightness.h"
#include "system/game_beacon.h"
#include "system/gfl_use.h"
#include "system/machine_use.h"
#include "system/main.h"
#include "system/printsys.h"
#include "system/text_speed.h"
#include "system/wih_dwc.h"
#include "system/wipe.h"
#if defined(SDK_PORT_3DS)
#include "nitro_port.h"
#define PORT_LOG(...) NitroPort_Log(__VA_ARGS__)
#else
#define PORT_LOG(...)
#endif

// The game's main file: the main loop, the game's setup and its per-frame updates. The file name is a guess, as the
// ROM does not embed it. Names from swan (https://github.com/ds-pokemon-hacking/swan, GPL-3.0), except those of the
// statics

static BOOL IsMainMemoryPriorityFree(void);
static void GFLAppIRQHBlank(void);
static void GFLAppIRQVBlank(void);
static void GameUpdateVBlank(void);
static void GameInit(void);
static void GameUpdate(void);
static void setMonoSnd(const Config *config);

// Not static: it is the first object of .bss, and the boot code's parameter block (0x02004fb8), which is not
// decompiled, points at the start of .bss through this symbol
BOOL g_MainMemoryPriorityBlocked;

void main(void) {
    PORT_LOG("[game] main");
    SystemInit();
    PORT_LOG("[game] SystemInit");
    GFLAppInit();
    PORT_LOG("[game] GFLAppInit");
    OS_SetIrqFunction(OS_IE_H_BLANK, GFLAppIRQHBlank);
    OS_SetIrqFunction(OS_IE_V_BLANK, GFLAppIRQVBlank);
    OS_EnableIrqMask(OS_IE_V_BLANK | OS_IE_H_BLANK);
    (void)OS_EnableIrq();
    GX_HBlankIntr(TRUE);
    GX_VBlankIntr(TRUE);
    OS_EnableInterrupts();
    PORT_LOG("[game] interrupts");
    GameInit();
    PORT_LOG("[game] GameInit");

    while (TRUE) {
        BOOL priority;

        Machine_ProcessExitRequest();
        GFLAppUpdate();
        GameUpdate();
        GflUse_NoOpFrameHook();
        GFL_G3DSysCheckSwapBuffers();

        // The ARM9 has the main memory first while it waits for the VBlank, and the sound thread waits with it
        priority = IsMainMemoryPriorityFree();
        if (priority) {
            MI_SetMainMemoryPriority(MI_PROCESSOR_ARM9);
        }
        if (!OS_IsThreadTerminated(&g_GFLSndThread)) {
            OS_SleepThreadDirect(&g_GFLSndThread, NULL);
        }
        OS_WaitIrq(TRUE, OS_IE_V_BLANK);
        GameUpdateVBlank();
        if (!OS_IsThreadTerminated(&g_GFLSndThread)) {
            OS_WakeupThreadDirect(&g_GFLSndThread);
        }
        if (priority) {
            MI_SetMainMemoryPriority(MI_PROCESSOR_ARM7);
        }
    }
}

void SetMainMemoryPriorityBlocked(BOOL blocked) {
    g_MainMemoryPriorityBlocked = blocked;
}

// FALSE while the network, a sound stream or SetMainMemoryPriorityBlocked needs the ARM7 to keep its priority
static BOOL IsMainMemoryPriorityFree(void) {
    if (NetSystem_CountConnected() > 1) {
        return FALSE;
    }
    if (GFL_NetIsInfrared()) {
        return FALSE;
    }
    if (GFL_NetIsWifi()) {
        return FALSE;
    }
    if (GFL_SndStreamCheckInit()) {
        return FALSE;
    }
    if (g_MainMemoryPriorityBlocked == FALSE) {
        return TRUE;
    }
    return FALSE;
}

static void GFLAppIRQHBlank(void) {
    GFL_HBlankTCBUpdate();
}

static void GFLAppIRQVBlank(void) {
    GFL_VBlankExecCallback();
    OS_SetIrqCheckFlag(OS_IE_V_BLANK);
    MI_WaitDma(3);
}

static void GameUpdateVBlank(void) {
    SystemUpdateVBlank();
    GFL_VBlankUpdate();
}

static void GameInit(void) {
    PORT_LOG("[game] ovl 12");
    GFL_OvlLoad(OVERLAY_ID(12));
    PORT_LOG("[game] ovl 27");
    GFL_OvlLoad(OVERLAY_ID(27));
    PORT_LOG("[game] text");
    GFL_TextRndInit(0);
    g_MainMemoryPriorityBlocked = FALSE;
    PORT_LOG("[game] net boot");
    GFL_NetBoot(1, 0, 1, 12);
    PORT_LOG("[game] download play config");
    setupDownloadPlayConfig(12);
    downloadPlayConfigForWifi();
    PORT_LOG("[game] title proc");
    GCTX_ProcMgrQueueProc(OVERLAY_NONE, &EVENT_TITLE_FUNCS, NULL);

    PORT_LOG("[game] save control");
    SaveControl_Create(7);
    PORT_LOG("[game] save config");
    Config_ApplyMsgLanguage(&getTrainerDataBlkAddress(SaveControl_GetInstance())->config);
    saveMainSaveAreaAddress(SaveControl_GetInstance());
    setImportantJABlockAddresses(SaveControl_GetInstance());

    PORT_LOG("[game] net heap");
    GFL_NetHeapInit();
    GFL_NetErrInit(8);
    GFL_DebugSetAssertFailCallback(AssertFailErrorDisp);
    PORT_LOG("[game] species names");
    PML_SpeciesNamesResidentInit(0);
    PORT_LOG("[game] personal");
    PML_PersonalInit(0);
    PORT_LOG("[game] snd init");
    GFL_SndInit();
    PORT_LOG("[game] poke voice");
    PokeVoice_Init(1, getResIDFunc, getWaveInfoFunc);
    setMonoSnd(&getTrainerDataBlkAddress(SaveControl_GetInstance())->config);
    PORT_LOG("[game] key blk");
    initKeyBlk();
    PORT_LOG("[game] beacon");
    GameBeaconSys_Create(1);
    PORT_LOG("[game] pass power");
    PassPower_Init();
}

static void GameUpdate(void) {
    BrightnessController_Update();
    GFL_WipeMain();
    GFL_NetErrUpdate();
    GFL_SndUpdate();
    PokeVoice_Update();
    GameBeaconSys_Update();
    PassPower_Update();
}

// Sets the sound's output from the options
static void setMonoSnd(const Config *config) {
    if (getSoundFlags(config) == 0) {
        GFL_SndSetStereo(TRUE);
    } else {
        GFL_SndSetStereo(FALSE);
    }
}
