#if !defined(NITRO_FS_OVERLAY_H_)
#define NITRO_FS_OVERLAY_H_

#include <nitro/misc.h>
#include <nitro/types.h>
#include <nitro/mi.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef u32 FSOverlayID;

#ifdef SDK_PORT_3DS
// The linker places this symbol at the overlay's number. Declared as u32,
// GCC would assume its address is a multiple of 4 and fold comparisons such
// as FS_OVERLAY_ID(overlay5) == 5 to false; as bytes it assumes nothing.
#define FS_EXTERN_OVERLAY(name) extern u8 SDK_OVERLAY_ ## name ## _ID[1]
// The port uses the number itself, a constant from a header generated from
// the linker spec (tools/prepare_game_overlay_ids.py): an address doesn't
// fit a 32-bit overlay ID on a 64-bit PC.
#define FS_OVERLAY_ID(name) ((u32)SDK_PORT_OVERLAY_ID_ ## name)
#else
#define FS_EXTERN_OVERLAY(name) extern u32 SDK_OVERLAY_ ## name ## _ID[1]
#define FS_OVERLAY_ID(name) ((u32) & (SDK_OVERLAY_ ## name ## _ID))
#endif

typedef void (*FSOverlayInitFunc) (void);

typedef struct {
	u32 id;
	u8 * ram_address;
	u32 ram_size;
	u32 bss_size;
	FSOverlayInitFunc * sinit_init;
	FSOverlayInitFunc * sinit_init_end;
	u32 file_id;
	u32 compressed : 24;
	u32 flag : 8;
} FSOverlayInfoHeader;

typedef struct {
	FSOverlayInfoHeader header;
	MIProcessor target;
	CARDRomRegion file_pos;
} FSOverlayInfo;

BOOL FS_LoadOverlayInfo(FSOverlayInfo * p_ovi, MIProcessor target, FSOverlayID id);

static inline u32 FS_GetOverlayTotalSize (const FSOverlayInfo * p_ovi)
{
	return (u32)(p_ovi->header.ram_size + p_ovi->header.bss_size);
}

static inline u32 FS_GetOverlayImageSize (const FSOverlayInfo * p_ovi)
{
	return (u32)(p_ovi->header.ram_size);
}

static inline void * FS_GetOverlayAddress (const FSOverlayInfo * p_ovi)
{
	return p_ovi->header.ram_address;
}

FSFileID FS_GetOverlayFileID(const FSOverlayInfo * p_ovi);

void FS_ClearOverlayImage(FSOverlayInfo * p_ovi);

BOOL FS_LoadOverlayImage(FSOverlayInfo * p_ovi);
BOOL FS_LoadOverlayImageAsync(FSOverlayInfo * p_ovi, FSFile * p_file);

void FS_StartOverlay(FSOverlayInfo * p_ovi);
void FS_EndOverlay(FSOverlayInfo * p_ovi);

BOOL FS_UnloadOverlayImage(FSOverlayInfo * p_ovi);
BOOL FS_LoadOverlay(MIProcessor target, FSOverlayID id);
BOOL FS_UnloadOverlay(MIProcessor target, FSOverlayID id);

void FS_AttachOverlayTable(MIProcessor target, const void * ptr, u32 len);

static inline void FS_RegisterOverlayToDebugger (const FSOverlayInfo * p_ovi, const FSFile * p_file)
{
	(void)p_ovi;
	(void)p_file;
}

#ifdef __cplusplus
}
#endif

#endif
