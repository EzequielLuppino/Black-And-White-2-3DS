/*
 * DS Protect's entry points, for the port.
 *
 * On the DS these are hand-written assembly that verify their own machine
 * code, and a check that fails runs the game's "tampered" callback. The port
 * builds them as C, so their code can never be the words the check sums.
 * The game's checks are told to pass (DSPROT_CHECKSUM_MATCHES in
 * dsprot/dsprot.h), and these functions run the game's normal callback, which
 * is what the verified code did.
 */
#include <nitro.h>

#include "dsprot/dsprot.h"

DSProtCallback DSProt_Callbacks[2];
u32 DSProt_NopIndex;

void DSProt_Init(void)
{
}

/* The callback that the game put where its normal path goes */
static void *callNormal(void *arg0, void *arg1)
{
    DSProtCallback callback = DSProt_Callbacks[DSProt_NopIndex & 1];

    if (callback == NULL) {
        return NULL;
    }
    return callback(arg0, arg1);
}

void *DSProt_CallRunChecks1(void *arg0, void *arg1)
{
    return callNormal(arg0, arg1);
}

void *DSProt_CallRunChecks2(void *arg0, void *arg1)
{
    return callNormal(arg0, arg1);
}

void *DSProt_CallRunChecks3(void *arg0, void *arg1)
{
    return callNormal(arg0, arg1);
}

void *DSProt_CallRunChecks4(void *arg0, void *arg1)
{
    return callNormal(arg0, arg1);
}

/* Overlay 165's copy: a callback run through the check */
void *DSProt_CallRunChecks(DSProtCallback callback, void *arg0, void *arg1)
{
    return callback(arg0, arg1);
}

/* What the party list calls when the check's own code was changed */
void *DSProt_CallCrash(void *arg0, void *arg1)
{
    (void)arg0;
    (void)arg1;
    return NULL;
}
