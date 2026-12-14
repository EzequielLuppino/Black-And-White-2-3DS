/* What the 2D renderer needs from the rest of the port, for the replay
 * (render2d_replay.c): its memory areas and nothing else (no 3D image, no
 * wider screen, no wide art). */
#include <stddef.h>
#include <stdint.h>
#include <nitro_port.h>
#include <nitro_port_wide.h>
#include <nitro_port_wideart.h>

unsigned char NitroPort_IoReg[0x110000] __attribute__((aligned(32)));
unsigned char NitroPort_BgVram[0x80000] __attribute__((aligned(32)));
unsigned char NitroPort_DbBgVram[0x20000] __attribute__((aligned(32)));
unsigned char NitroPort_ObjVram[0x40000] __attribute__((aligned(32)));
unsigned char NitroPort_DbObjVram[0x20000] __attribute__((aligned(32)));
unsigned char NitroPort_LcdcVram[0xA4000] __attribute__((aligned(4096)));
/* (port_memory.c's: a snapshot has each bank in its LCDC slot) */
unsigned char *NitroPort_VramBankHome(int bank)
{
    static const unsigned slot[9] = {0x00000, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000, 0x98000, 0xa0000};

    return NitroPort_LcdcVram + slot[bank];
}
unsigned char NitroPort_Pltt[0x800] __attribute__((aligned(32)));
unsigned char NitroPort_Oam[0x800] __attribute__((aligned(32)));
NitroLineRegs NitroPort_LineRegs;

void NitroPort_Log(const char *fmt, ...) { (void)fmt; }
int NitroPort_Unimplemented(const char *what) { (void)what; return 0; }
int NitroPort_OverlayLoadedNamed(const char *name) { (void)name; return 0; }
const uint16_t *NitroPort_Gx3dAcquireImage(void) { return NULL; }
void NitroPort_Gx3dReleaseImage(const uint16_t *image) { (void)image; }
const uint8_t *NitroPort_Gx3dImageAlpha(const uint16_t *image) { (void)image; return NULL; }
int NitroPort_Gx3dImageTranslucent(const uint16_t *image) { (void)image; return 0; }
uint32_t NitroPort_Gx3dImageCount(void) { return 0; }
#ifndef RENDER2D_REC
int NitroPort_WideWindows(int engine, int bg, NitroWideWindow *out, int max) { (void)engine; (void)bg; (void)out; (void)max; return 0; }
int NitroPort_WidePictures(void) { return 0; }
uint32_t NitroPort_WideWindowsSerial(void) { return 0; }
int NitroPort_WideSplits(int engine, NitroWideSplit *out) { (void)engine; (void)out; return 0; }
int NitroPort_WideParts(int engine, NitroWidePart *out) { (void)engine; (void)out; return 0; }
#endif
void NitroPort_WideLayout(int engine, struct NitroRender2DSplit *split) { (void)engine; (void)split; }
#ifndef RENDER2D_REC
int NitroPort_WideArtCount(void) { return 0; }
#endif
const uint16_t *NitroPort_WideArtPicture(int picture, int *w, int *h, int *dx, int *dy) { (void)picture; (void)w; (void)h; (void)dx; (void)dy; return NULL; }
uint32_t NitroPort_WideArtSerial(void) { return 0; }
const uint16_t *NitroPort_WideArtFindNear(uint64_t key, int curH, int curV, int periodH, int periodV, int maxH,
                                          int maxV, int *hofs, int *vofs, int *full)
{ (void)key; (void)curH; (void)curV; (void)periodH; (void)periodV; (void)maxH; (void)maxV; (void)hofs; (void)vofs; (void)full; return NULL; }
int NitroPort_WideArtExtent(const uint16_t *pixels, int *left, int *right) { (void)pixels; (void)left; (void)right; return 0; }
const uint8_t *NitroPort_WideArtRows(const uint16_t *pixels) { (void)pixels; return NULL; }
int NitroPort_WideArtMovedOffset(int moved, int left, int right) { (void)moved; (void)left; (void)right; return 0; }
int NitroPort_WideArtUnshared(void) { return 0; }
int NitroPort_WideArtToShare(uint64_t key, int i, const uint16_t **pixels, int *hofs, int *vofs, int *full,
                             char *name, size_t nameSize)
{ (void)key; (void)i; (void)pixels; (void)hofs; (void)vofs; (void)full; (void)name; (void)nameSize; return 0; }
int NitroPort_WideArtShareWrite(const char *name, const uint16_t *pixels) { (void)name; (void)pixels; return 0; }
char *getenv(const char *name)
{
    (void)name;
    return NULL;
}

/* (the heap: a bump allocator over a fixed area; nothing is freed back) */
static unsigned char sHeap[8u << 20] __attribute__((aligned(8)));
static size_t sHeapUsed;

void *malloc(size_t n)
{
    void *p;

    n = (n + 7u) & ~(size_t)7u;
    if (sHeapUsed + n > sizeof(sHeap)) {
        return NULL;
    }
    p = &sHeap[sHeapUsed];
    sHeapUsed += n;
    return p;
}

void *calloc(size_t a, size_t b)
{
    unsigned char *p = malloc(a * b);
    size_t i;

    if (p != NULL) {
        for (i = 0; i < a * b; i++) {
            p[i] = 0;
        }
    }
    return p;
}

void *realloc(void *old, size_t n)
{
    unsigned char *p = malloc(n);
    size_t i;

    if (p != NULL && old != NULL) {
        for (i = 0; i < n; i++) {
            p[i] = ((unsigned char *)old)[i];
        }
    }
    return p;
}

void free(void *p)
{
    (void)p;
}
