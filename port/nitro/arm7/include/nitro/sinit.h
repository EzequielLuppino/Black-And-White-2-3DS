#if defined(SDK_PORT_3DS)
    /* A pointer to the function in section .sinit. The game build gathers
     * an overlay's pointers into a table of its own (tools/game_overlays.py),
     * and FS_StartOverlay calls them once the overlay is loaded. */
    static void NitroStaticInit(void);

    __attribute__((section(".sinit"), used))
    static void (*NitroStaticInit_[])(void) = { NitroStaticInit };
#elif defined(SDK_CW) || defined(__MWERKS__)
    static void NitroStaticInit(void);

    #pragma define_section SINIT ".sinit" abs32 RWX
    #pragma section        SINIT begin

    SDK_FORCE_EXPORT static void * NitroStaticInit_[] = { NitroStaticInit };
    #pragma section        SINIT end
#elif defined(SDK_ADS)
    TO BE DEFINED
#elif defined(SDK_GCC)
    TO BE DEFINED
#endif
