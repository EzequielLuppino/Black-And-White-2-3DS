/*
 * Virtual ARM7 wireless: a DS radio with nobody else around.
 *
 * On the DS the wireless hardware belongs to the ARM7. The game's WM
 * library (NitroSDK's ARM9 side, built as it is) sends each request to it
 * through the PXI FIFO: the address of a small command buffer. The ARM7
 * carries it out, keeps the shared WMStatus up to date (its state, the
 * parent parameters, the MP buffers) and answers with the address of a
 * callback record, which the library hands to the game's callback. WVR, the
 * library that loads the wireless driver into VRAM for the ARM7, asks the
 * same way first.
 *
 * The port has no DS radio to talk to, but the wireless menus can't start
 * without one: the game stops itself when WVR doesn't start. So this plays
 * the ARM7's part for a radio that works and never finds anyone: a parent
 * starts and sends its beacons, a scan finds no parent, every channel is
 * quiet. The game then plays as on a DS with nobody nearby, alone.
 *
 * One access point is there, though: the port's own ("BW2-3DS", the
 * connection the firmware's Wi-Fi settings hold, port_nvram.c), for the
 * Nintendo Wi-Fi Connection. A scan for it finds it, the connection is
 * made, and the DCF mode's frames go to the 3DS's own network
 * (NitroPort_NetSend, platform/net_3ds.c; nothing on the PC, host.c) and
 * come back from it, each in a receive buffer of ours, a few each V-blank.
 *
 * The status fields written here are Black 2's own WMStatus (lib/nitro/
 * include/nitro/wm.h), whose named fields are the ones the game's WM
 * library reads; the rest of its buffer stays as WM_Init cleared it.
 *
 * Answers come back as the ARM7's would, later and in order: each is due a
 * number of V-blanks after its request (a scan after its channel time) and
 * is delivered at that V-blank (NitroPort_WmVBlank), never from inside the
 * request, since the game asks for the next scan from inside the last
 * one's callback.
 */
#include <nitro.h>
#include <nitro_port.h>
#include <nitro/wm.h>

#include <stddef.h>
#include <string.h>

/* (a diagnosis: every request logged) */
#define PORT_WM_TRACE 0

/* (the WVR driver's greetings, nitro/wvr/common/wvr_common.h) */
#define WVR_PXI_COMMAND_STARTUP 0x00010000u
#define WVR_PXI_COMMAND_TERMINATE 0x00020000u
#define WVR_RESULT_SUCCESS 0

/* (the request that Black 2's WM library sends to start a scan, as its
 * wm_standard.c builds it: the fields of WMScanExParam in these places;
 * our public header doesn't name it, the library's file keeps it private) */
typedef struct PortWmStartScanReq {
    u16 apiid;
    u16 channelList;
    WMBssDesc *scanBuf;
    u16 scanBufSize;
    u16 maxChannelTime;
    u8 bssid[6];
    u16 scanType;
    u16 ssidLength;
    u8 ssid[32];
    u16 ssidMatchLength;
    u8 rsv2[0xe];
} PortWmStartScanReq;

typedef struct PortWmStartScanOldReq {
    u16 apiid;
    u16 channel;
    WMBssDesc *scanBuf;
    u16 maxChannelTime;
    u8 bssid[6];
} PortWmStartScanOldReq;

typedef struct PortWmStartMpReq {
    u16 apiid;
    u16 rsv1;
    void *recvBuf;
    u32 recvBufSize;
    void *sendBuf;
    u32 sendBufSize;
    u8 param[0x1c];
} PortWmStartMpReq;

typedef struct PortWmMeasureChannelReq {
    u16 apiid;
    u16 ccaMode;
    u16 edThreshold;
    u16 channel;
    u16 measureTime;
} PortWmMeasureChannelReq;

typedef struct PortWmStartScanCallback {
    u16 apiid;
    u16 errcode;
    u16 wlCmdID;
    u16 wlResult;
    u16 state;
    u16 channel;
} PortWmStartScanCallback;

/* (the manager's private ids that our header doesn't name) */
#define PORT_WM_APIID_START_SCAN 0xa
#define PORT_WM_APIID_INIT_W_COUNTER 0x1f
#define PORT_WM_APIID_GET_W_COUNTER 0x20
#define PORT_WM_APIID_SET_ENTRY 0x21
#define PORT_WM_APIID_AUTO_DEAUTH 0x22
#define PORT_WM_APIID_SET_MP_PARAMETER 0x23
#define PORT_WM_APIID_SET_BEACON_PERIOD 0x24
#define PORT_WM_APIID_AUTO_DISCONNECT 0x25
#define PORT_WM_APIID_SET_PS_MODE 0x28

/* (WM_HEADER_* and the key-sharing sizes, nitro/wm/common/wm.h) */
#define PORT_WM_HEADER_PARENT_MAX_SIZE 4
#define PORT_WM_HEADER_CHILD_MAX_SIZE 2
#define PORT_WM_SIZE_KS_PARENT_DATA 36
#define PORT_WM_SIZE_KS_CHILD_DATA 2
#define PORT_WM_SIZE_MP_PARENT_PADDING (2 + PORT_WM_HEADER_PARENT_MAX_SIZE)
#define PORT_WM_SIZE_MP_CHILD_PADDING (2 + PORT_WM_HEADER_CHILD_MAX_SIZE)

/* Answer records: handed to the ARM9 by address, so each stays untouched
 * until it has been delivered. More than can ever be waiting at once. */
#define WM_REPLIES 64

typedef struct PendingReply {
    u32 due;       /* the V-blank it's delivered at */
    int tag;       /* PXI_FIFO_TAG_WM or PXI_FIFO_TAG_WVR */
    u32 data;      /* WM: the record's address; WVR: the result word */
} PendingReply;

static u32 sReplyBufs[WM_REPLIES][WM_FIFO_BUF_SIZE / sizeof(u32)] ATTRIBUTE_ALIGN(32);
static u32 sNextBuf;
static PendingReply sQueue[WM_REPLIES];
static u32 sQueueHead;
static u32 sQueueCount;
static u32 sVBlank;

/* The ARM9's shared buffers (from WM_Initialize / WM_Enable). */
static WMStatus *sStatus;
/* (a parent) the parameters the game set, and the next beacon's V-blank */
static WMParentParam sParam;
static u32 sNextBeacon;
static BOOL sReported[WM_NUM_OF_CALLBACK];

/* ------------------------------------------------- the access point */

/* Its address (a locally administered one) and the station's (the
 * firmware's) */
static const u8 sApMac[6] = { 0x02, 0xb2, 0x3d, 0x50, 0x00, 0x01 };
static u8 sStationMac[6];
static BOOL sDcf;
/* The frames that came in, each in its own buffer till the game has read it
 * (the indication's recvBuf; the WCM reads it in the callback), a few each
 * V-blank */
#define DCF_BUFS 24
#define DCF_PER_VBLANK 8
#define DCF_BUF_BYTES 0x620
static u8 sDcfBufs[DCF_BUFS][DCF_BUF_BYTES] ATTRIBUTE_ALIGN(32);
static u32 sNextDcfBuf;

extern void OS_GetMacAddress(u8 *macAddress);
static void *NewReply(u16 apiid, u16 errcode);
static void Send(void *reply, u32 delay);

/* Whether a scan would see the access point: one for any network (the
 * Wi-Fi Connection's searches name none and compare the names themselves)
 * or for its SSID, as much of it as the scan matches; not one aimed at
 * another BSSID. (The local wireless's searches look for DS game hosts by
 * their game info, which the access point hasn't: they pass it by.) */
static BOOL ScanWantsAp(const PortWmStartScanReq *req)
{
    static const u8 any[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    u32 len = sizeof("BW2-3DS") - 1, n;

    if (memcmp(req->bssid, any, 6) != 0 && memcmp(req->bssid, sApMac, 6) != 0) {
        return FALSE;
    }
    if (req->ssidLength == 0) {
        return TRUE;
    }
    if (req->ssidLength > 32) {
        return FALSE;
    }
    n = req->ssidMatchLength != 0 && req->ssidMatchLength < req->ssidLength ? req->ssidMatchLength : req->ssidLength;
    if (n > len) {
        return req->ssidLength == len && memcmp(req->ssid, NitroPort_WifiSsid, len) == 0;
    }
    return memcmp(req->ssid, NitroPort_WifiSsid, n) == 0;
}

static void FillAp(WMBssDesc *desc, u16 channel)
{
    u32 len = sizeof("BW2-3DS") - 1;

    memset(desc, 0, sizeof(*desc));
    desc->length = (u16)(offsetof(WMBssDesc, gameInfo) / 2);
    desc->rssi = 0xd0;
    memcpy(desc->bssid, sApMac, 6);
    desc->ssidLength = (u16)len;
    memcpy(desc->ssid, NitroPort_WifiSsid, len);
    desc->capaInfo = 0x0001;       /* an access point (ESS), no WEP */
    desc->rateSetBasic = 0x0003;   /* 1 and 2 Mbps */
    desc->rateSetSupport = 0x0003;
    desc->beaconPeriod = 100;
    desc->dtimPeriod = 1;
    desc->channel = channel;
}

/* The frames that came in from the network, to the game: at most a few a
 * V-blank, each in its buffer */
static void DeliverDcf(void)
{
    int n;

    for (n = 0; n < DCF_PER_VBLANK && sDcf && sStatus != NULL; n++) {
        WMDcfRecvBuf *buf = (WMDcfRecvBuf *)sDcfBufs[sNextDcfBuf];
        u32 max = DCF_BUF_BYTES - offsetof(WMDcfRecvBuf, data);
        u32 len = NitroPort_NetTake(buf->data, max);
        WMStartDCFCallback *cb;

        if (len == 0) {
            break;
        }
        sNextDcfBuf = (sNextDcfBuf + 1) % DCF_BUFS;
        buf->frameID = 0;
        buf->length = (u16)len;
        buf->rate_rssi = 0xd000;
        memcpy(buf->destAdrs, sStationMac, 6);
        memcpy(buf->srcAdrs, sApMac, 6);
        cb = NewReply(WM_APIID_START_DCF, WM_ERRCODE_SUCCESS);
        cb->state = 15; /* a frame came in */
        cb->recvBuf = buf;
        Send(cb, 1);
    }
}

static u32 MsToVBlanks(u32 ms)
{
    u32 v = (ms * 60u + 999u) / 1000u;

    return v ? v : 1;
}

static void Queue(int tag, u32 data, u32 delay)
{
    PendingReply *p;
    u32 due = sVBlank + (delay ? delay : 1);

    if (sQueueCount == WM_REPLIES) {
        NitroPort_Log("[wm] answer queue full: answer dropped");
        return;
    }
    /* In order: never before the answer queued ahead of it. */
    if (sQueueCount) {
        const PendingReply *last = &sQueue[(sQueueHead + sQueueCount - 1) % WM_REPLIES];

        if ((s32)(due - last->due) < 0) {
            due = last->due;
        }
    }
    p = &sQueue[(sQueueHead + sQueueCount) % WM_REPLIES];
    p->due = due;
    p->tag = tag;
    p->data = data;
    sQueueCount++;
}

/* A cleared answer record, its apiid and errcode filled in. */
static void *NewReply(u16 apiid, u16 errcode)
{
    WMCallback *cb = (WMCallback *)sReplyBufs[sNextBuf];

    sNextBuf = (sNextBuf + 1) % WM_REPLIES;
    memset(cb, 0, WM_FIFO_BUF_SIZE);
    cb->apiid = apiid;
    cb->errcode = errcode;
    return cb;
}

static void Send(void *reply, u32 delay)
{
    Queue(PXI_FIFO_TAG_WM, (u32)(uintptr_t)reply, delay);
}

static void Plain(u16 apiid, u16 errcode)
{
    Send(NewReply(apiid, errcode), 1);
}

/* Sizes the MP buffers need, as the ARM7 works them out from the parent
 * parameters (what WM_GetMPSendBufferSize and WM_GetMPReceiveBufferSize
 * read back). */
static void SetMpSizes(void)
{
    u16 ks = sParam.KS_Flag ? 1 : 0;

    if (sStatus == NULL) {
        return;
    }
    sStatus->mp_maxSendSize = (u16)(sParam.parentMaxSize + PORT_WM_HEADER_PARENT_MAX_SIZE +
                                    (ks ? PORT_WM_SIZE_KS_PARENT_DATA + PORT_WM_SIZE_MP_PARENT_PADDING : 0));
    sStatus->mp_maxRecvSize = (u16)(sParam.childMaxSize + PORT_WM_HEADER_CHILD_MAX_SIZE +
                                    (ks ? PORT_WM_SIZE_KS_CHILD_DATA + PORT_WM_SIZE_MP_CHILD_PADDING : 0));
}

static void Attach(const u32 *cmd)
{
    sStatus = (WMStatus *)(uintptr_t)cmd[2];
    if (sStatus != NULL) {
        sStatus->linkLevel = WM_LINK_LEVEL_0;
        sStatus->aid = 0;
        sStatus->child_bitmap = 0;
        sStatus->mp_flag = FALSE;
        sStatus->pwrMgtMode = 0;
        sStatus->mp_sendBuf = NULL;
        sStatus->mp_recvBufSize = 0;
        sStatus->mp_readyBitmap = 0;
    }
}

static void SetState(u16 state)
{
    if (sStatus != NULL) {
        sStatus->state = state;
    }
}

static u16 State(void)
{
    return sStatus != NULL ? sStatus->state : WM_STATE_READY;
}

static void HandleCommand(const u32 *cmd)
{
    u16 apiid = (u16)(*(const u16 *)cmd & ~WM_API_REQUEST_ACCEPTED);

#if PORT_WM_TRACE
    NitroPort_Log("[wm] request %u (state %u)", apiid, State());
#endif

    switch (apiid) {
    case WM_APIID_INITIALIZE:
        Attach(cmd);
        SetState(WM_STATE_IDLE);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_ENABLE:
        Attach(cmd);
        SetState(WM_STATE_STOP);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_DISABLE:
        SetState(WM_STATE_READY);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_POWER_ON:
        SetState(WM_STATE_IDLE);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_POWER_OFF:
        SetState(WM_STATE_STOP);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_RESET:
        if (sStatus != NULL) {
            sStatus->mp_flag = FALSE;
            sStatus->child_bitmap = 0;
            sStatus->aid = 0;
        }
        SetState(WM_STATE_IDLE);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_END:
        /* (the library then lets go of its buffers, WM_Finish: no more
         * beacons from them) */
        SetState(WM_STATE_READY);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        sStatus = NULL;
        break;
    case WM_APIID_SET_P_PARAM:
        memcpy(&sParam, (const void *)(uintptr_t)cmd[1], sizeof(sParam));
        SetMpSizes();
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_START_PARENT: {
        WMStartParentCallback *cb = NewReply(apiid, WM_ERRCODE_SUCCESS);

        SetState(WM_STATE_PARENT);
        if (sStatus != NULL) {
            sStatus->aid = 0;
            sStatus->child_bitmap = 0;
            cb->parentSize = sParam.parentMaxSize;
            cb->childSize = sParam.childMaxSize;
        }
        cb->state = WM_STATECODE_PARENT_START;
        Send(cb, 1);
        sNextBeacon = sVBlank + 1 + MsToVBlanks(sParam.beaconPeriod ? sParam.beaconPeriod : 200);
        break;
    }
    case WM_APIID_END_PARENT:
        SetState(WM_STATE_IDLE);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case PORT_WM_APIID_START_SCAN: {
        const PortWmStartScanOldReq *req = (const PortWmStartScanOldReq *)cmd;
        PortWmStartScanCallback *cb = NewReply(apiid, WM_ERRCODE_SUCCESS);

        SetState(WM_STATE_SCAN);
        cb->state = WM_STATECODE_PARENT_NOT_FOUND;
        cb->channel = req->channel;
        Send(cb, MsToVBlanks(req->maxChannelTime));
        break;
    }
    case WM_APIID_START_SCAN_EX: {
        const PortWmStartScanReq *req = (const PortWmStartScanReq *)cmd;
        WMStartScanExCallback *cb = NewReply(apiid, WM_ERRCODE_SUCCESS);
        u32 channels = 0, c;

        for (c = req->channelList; c; c &= c - 1) {
            channels++;
        }
        SetState(WM_STATE_SCAN);
        cb->state = WM_STATECODE_PARENT_NOT_FOUND;
        cb->channelList = req->channelList;
        cb->bssDescCount = 0;
        if (ScanWantsAp(req) && req->scanBuf != NULL && req->scanBufSize >= sizeof(WMBssDesc)) {
            u16 channel = 1;

            while (channel < 14 && !(req->channelList & (1u << (channel - 1)))) {
                channel++;
            }
            FillAp(req->scanBuf, channel);
            cb->state = WM_STATECODE_PARENT_FOUND;
            cb->bssDescCount = 1;
            cb->bssDesc[0] = req->scanBuf;
            cb->linkLevel[0] = WM_LINK_LEVEL_3;
            {
                static int told;

                if (told++ < 3) {
                    NitroPort_Log("[wm] a scan: the access point %s found (SSID asked: %u bytes)", NitroPort_WifiSsid,
                                  (unsigned)req->ssidLength);
                }
            }
        } else if (req->ssidLength != 0) {
            NitroPort_Log("[wm] a scan for SSID %.*s (%u of it): nothing", (int)(req->ssidLength > 32 ? 32 : req->ssidLength),
                          (const char *)req->ssid, (unsigned)req->ssidMatchLength);
        }
        Send(cb, MsToVBlanks(req->maxChannelTime * (channels ? channels : 1)));
        break;
    }
    case WM_APIID_END_SCAN:
        SetState(WM_STATE_IDLE);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_START_CONNECT: {
        /* (the request: apiid, a halfword, then the description of what
         * to connect to; lib/nitro/src/wm/wm_standard.c's WMStartConnectReq) */
        const WMBssDesc *desc = *(const WMBssDesc *const *)((const u8 *)cmd + 4);
        WMStartConnectCallback *cb;

        if (desc == NULL || memcmp(desc->bssid, sApMac, 6) != 0) {
            /* No DS parent is ever found, so there's none to connect to. */
            cb = NewReply(apiid, WM_ERRCODE_FAILED);
            cb->state = WM_STATECODE_CONNECT_START;
            Send(cb, 1);
            break;
        }
        OS_GetMacAddress(sStationMac);
        cb = NewReply(apiid, WM_ERRCODE_SUCCESS);
        cb->state = WM_STATECODE_CONNECT_START;
        Send(cb, 1);
        cb = NewReply(apiid, WM_ERRCODE_SUCCESS);
        cb->state = WM_STATECODE_CONNECTED;
        cb->aid = 1;
        memcpy(cb->macAddress, sApMac, 6);
        Send(cb, 2);
        SetState(WM_STATE_CHILD);
        if (sStatus != NULL) {
            sStatus->linkLevel = WM_LINK_LEVEL_3;
        }
        NitroPort_Log("[wm] connected to the access point %s", NitroPort_WifiSsid);
        break;
    }
    case WM_APIID_START_DCF: {
        WMStartDCFCallback *cb = NewReply(apiid, WM_ERRCODE_SUCCESS);

        sDcf = TRUE;
        if (sStatus != NULL) {
            sStatus->dcf_flag = TRUE;
        }
        SetState(WM_STATE_DCF_CHILD);
        cb->state = 14; /* the DCF mode started */
        cb->recvBuf = (WMDcfRecvBuf *)(uintptr_t)cmd[1];
        Send(cb, 1);
        NitroPort_NetStart(sStationMac, sApMac);
        break;
    }
    case WM_APIID_SET_DCF_DATA: {
        /* (dst in two words, then the frame and its length) */
        const void *frame = (const void *)(uintptr_t)cmd[3];
        u32 len = cmd[4] & 0xffff;

        if (sDcf && frame != NULL && len != 0) {
            NitroPort_NetSend(frame, len);
        }
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    }
    case WM_APIID_END_DCF:
        sDcf = FALSE;
        if (sStatus != NULL) {
            sStatus->dcf_flag = FALSE;
        }
        SetState(WM_STATE_CHILD);
        NitroPort_NetStop();
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_DISCONNECT: {
        WMDisconnectCallback *cb = NewReply(apiid, WM_ERRCODE_SUCCESS);

        if (sDcf || State() == WM_STATE_CHILD || State() == WM_STATE_DCF_CHILD) {
            /* (from the access point) */
            sDcf = FALSE;
            if (sStatus != NULL) {
                sStatus->dcf_flag = FALSE;
            }
            NitroPort_NetStop();
            SetState(WM_STATE_IDLE);
        }

        cb->tryBitmap = (u16)cmd[1];
        cb->disconnectedBitmap = 0;
        Send(cb, 1);
        break;
    }
    case WM_APIID_START_MP: {
        const PortWmStartMpReq *req = (const PortWmStartMpReq *)cmd;
        WMStartMPCallback *cb = NewReply(apiid, WM_ERRCODE_SUCCESS);

        if (sStatus != NULL) {
            sStatus->mp_flag = TRUE;
            sStatus->mp_recvBufSize = (u16)req->recvBufSize;
            sStatus->mp_sendBuf = req->sendBuf;
        }
        SetState(State() == WM_STATE_CHILD ? WM_STATE_MP_CHILD : WM_STATE_MP_PARENT);
        cb->state = WM_STATECODE_MP_START;
        Send(cb, 1);
        break;
    }
    case WM_APIID_END_MP:
        if (sStatus != NULL) {
            sStatus->mp_flag = FALSE;
        }
        SetState(State() == WM_STATE_MP_CHILD ? WM_STATE_CHILD : WM_STATE_PARENT);
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_SET_MP_DATA: {
        /* (only with someone connected, which never happens: the library
         * itself refuses while no child is there) */
        Plain(WM_APIID_PORT_SEND, WM_ERRCODE_FAILED);
        break;
    }
    case WM_APIID_SET_GAMEINFO:
        sParam.userGameInfo = (u16 *)(uintptr_t)cmd[1];
        sParam.userGameInfoLength = (u16)cmd[2];
        sParam.ggid = cmd[3];
        sParam.tgid = (u16)cmd[4];
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case PORT_WM_APIID_SET_ENTRY:
        sParam.entryFlag = (u16)cmd[1];
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case PORT_WM_APIID_SET_BEACON_PERIOD:
        sParam.beaconPeriod = (u16)cmd[1];
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    case WM_APIID_MEASURE_CHANNEL: {
        const PortWmMeasureChannelReq *req = (const PortWmMeasureChannelReq *)cmd;
        WMMeasureChannelCallback *cb = NewReply(apiid, WM_ERRCODE_SUCCESS);

        cb->channel = req->channel;
        cb->ccaBusyRatio = 0; /* nobody on any channel */
        Send(cb, MsToVBlanks(req->measureTime));
        break;
    }
    case WM_APIID_SET_LIFETIME:
    case WM_APIID_SET_BEACON_IND:
    case WM_APIID_SET_WEPKEY:
    case WM_APIID_SET_WEPKEY_EX:
    case PORT_WM_APIID_INIT_W_COUNTER:
    case PORT_WM_APIID_GET_W_COUNTER:
    case PORT_WM_APIID_AUTO_DEAUTH:
    case PORT_WM_APIID_SET_MP_PARAMETER:
    case PORT_WM_APIID_AUTO_DISCONNECT:
    case PORT_WM_APIID_SET_PS_MODE:
        Plain(apiid, WM_ERRCODE_SUCCESS);
        break;
    default:
        if (apiid < WM_NUM_OF_CALLBACK && !sReported[apiid]) {
            sReported[apiid] = TRUE;
            NitroPort_Log("[wm] request %u not played: answered as failed", apiid);
        }
        if (apiid < WM_NUM_OF_CALLBACK - 2) {
            Plain(apiid, WM_ERRCODE_FAILED);
        }
        break;
    }
}

void NitroPort_HandleWm(int tag, u32 data, BOOL err)
{
    u32 *cmd = (u32 *)(uintptr_t)data;

    (void)tag;
    if (err || cmd == NULL) {
        return;
    }
    HandleCommand(cmd);
    /* The command buffer is the ARM9's to use again. */
    *(u16 *)cmd |= WM_API_REQUEST_ACCEPTED;
}

void NitroPort_HandleWvr(int tag, u32 data, BOOL err)
{
    (void)tag;
    if (err) {
        return;
    }
#if PORT_WM_TRACE
    NitroPort_Log("[wm] WVR %08lx", (unsigned long)data);
#endif
    switch (data & 0xffff0000u) {
    case WVR_PXI_COMMAND_STARTUP:
        NitroPort_Log("[wm] the wireless driver started (a radio with nobody around)");
        Queue(PXI_FIFO_TAG_WVR, WVR_PXI_COMMAND_STARTUP | WVR_RESULT_SUCCESS, 2);
        break;
    case WVR_PXI_COMMAND_TERMINATE:
        Queue(PXI_FIFO_TAG_WVR, WVR_PXI_COMMAND_TERMINATE | WVR_RESULT_SUCCESS, 2);
        break;
    default:
        break;
    }
}

void NitroPort_ResetWmState(void)
{
    sQueueHead = 0;
    sQueueCount = 0;
    sNextBuf = 0;
    sStatus = NULL;
    sVBlank = 0;
    sNextBeacon = 0;
    sDcf = FALSE;
    memset(&sParam, 0, sizeof(sParam));
    memset(sReported, 0, sizeof(sReported));
}

/* Each V-blank (interrupts masked; they're taken when the V-blank's are):
 * the answers now due, and a parent's beacons. */
void NitroPort_WmVBlank(void)
{
    sVBlank++;
    if (sStatus != NULL && (sStatus->state == WM_STATE_PARENT || sStatus->state == WM_STATE_MP_PARENT) &&
        (s32)(sVBlank - sNextBeacon) >= 0) {
        WMStartParentCallback *cb = NewReply(WM_APIID_START_PARENT, WM_ERRCODE_SUCCESS);

        cb->state = WM_STATECODE_BEACON_SENT;
        cb->parentSize = sParam.parentMaxSize;
        cb->childSize = sParam.childMaxSize;
        Send(cb, 1);
        sNextBeacon = sVBlank + MsToVBlanks(sParam.beaconPeriod ? sParam.beaconPeriod : 200);
    }
    DeliverDcf();
    while (sQueueCount && (s32)(sVBlank - sQueue[sQueueHead].due) >= 0) {
        PendingReply p = sQueue[sQueueHead];

        sQueueHead = (sQueueHead + 1) % WM_REPLIES;
        sQueueCount--;
        NitroPort_Arm7Reply(p.tag, p.data, FALSE);
    }
}
