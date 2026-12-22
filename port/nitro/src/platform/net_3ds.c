/*
 * The virtual access point's network on the 3DS (nitro_port.h's
 * NitroPort_Net*): the game's own TCP/IP stack (NitroWiFi's CPS) sends its
 * frames through the wireless's DCF mode (port_wm.c), and this is the
 * network behind the access point, made of the 3DS's own sockets.
 *
 * A small network of its own, as an emulator's user-mode networking makes
 * it: the access point is the gateway, 10.0.2.2; the game gets 10.0.2.15
 * from the gateway's DHCP; ARP for any address finds the gateway. The
 * game's UDP (its DNS queries included) goes out through a 3DS UDP socket
 * for each of its ports and the address it sends to, and what comes back is
 * made into UDP packets from that address. Its TCP connections end here:
 * each one is a 3DS TCP socket connected to where the game connects, the
 * game's side of it played by a small TCP: the handshake once the 3DS's
 * connection is made, the data both ways with acknowledgements and the
 * game's window, retransmission, and the close. Pings are answered here.
 * The game's SSL (the Wi-Fi Connection's certificates) runs inside that TCP
 * as on a DS, so the servers see what a DS sends.
 *
 * A thread of its own does the work; the game's side only queues frames
 * (NitroPort_NetSend) and takes them (NitroPort_NetTake, at the V-blank).
 */

#include <3ds.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

/* From nitro_port.h, which can't be included next to libctru's headers. */
void NitroPort_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void NitroPort_GetWifiDns(uint8_t dns[4]);
uint16_t NitroPort_GetWifiPortShift(void);

/* The port a packet to ip:port really goes to: a server of the player's own
 * (wfc_port_shift) has its ports under 1024 moved up, at the DNS server's
 * address */
static uint16_t real_port(uint32_t ip, uint16_t port)
{
    uint8_t dns[4];
    uint16_t shift = NitroPort_GetWifiPortShift();

    NitroPort_GetWifiDns(dns);
    if (shift != 0 && port < 1024 && ip == ((uint32_t)dns[0] << 24 | (uint32_t)dns[1] << 16 | (uint32_t)dns[2] << 8 | dns[3])) {
        return (uint16_t)(port + shift);
    }
    return port;
}

/* --------------------------------------------------------------- frames */

#define FRAME_MAX 1600
#define SNAP 8 /* the LLC/SNAP header and the Ethernet type */
#define IN_FRAMES 48
#define OUT_FRAMES 96

typedef struct {
    uint16_t len;
    uint8_t data[FRAME_MAX];
} Frame;

static Frame sIn[IN_FRAMES], sOut[OUT_FRAMES];
static uint32_t sInHead, sInCount, sOutHead, sOutCount;
static LightLock sLock;
static volatile int sOn;
static int sThreadStarted;
static Thread sNetThread;
static volatile int sQuit;
static LightEvent sWake;

static const uint32_t GATEWAY = 0x0a000202;  /* 10.0.2.2 */
static const uint32_t CLIENT = 0x0a00020f;   /* 10.0.2.15 */
static const uint32_t NETMASK = 0xffffff00;

static uint32_t rd16(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | p[1];
}

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

void NitroPort_NetSend(const void *frame, uint32_t length)
{
    Frame *f;

    if (!sOn || length < SNAP || length > FRAME_MAX) {
        return;
    }
    LightLock_Lock(&sLock);
    if (sInCount < IN_FRAMES) {
        f = &sIn[(sInHead + sInCount) % IN_FRAMES];
        f->len = (uint16_t)length;
        memcpy(f->data, frame, length);
        sInCount++;
    }
    LightLock_Unlock(&sLock);
    LightEvent_Signal(&sWake);
}

uint32_t NitroPort_NetTake(void *frame, uint32_t max)
{
    uint32_t len = 0;

    if (!sOn) {
        return 0;
    }
    if (LightLock_TryLock(&sLock) != 0) {
        return 0; /* (busy: at the next V-blank) */
    }
    if (sOutCount > 0) {
        Frame *f = &sOut[sOutHead];

        len = f->len <= max ? f->len : 0;
        if (len) {
            memcpy(frame, f->data, len);
        }
        sOutHead = (sOutHead + 1) % OUT_FRAMES;
        sOutCount--;
    }
    LightLock_Unlock(&sLock);
    return len;
}

/* A frame for the game, from the gateway's side: ip is the IPv4 packet (or
 * ARP's), its length len */
static void to_game(uint16_t type, const uint8_t *packet, uint32_t len)
{
    Frame *f;

    if (len + SNAP > FRAME_MAX) {
        return;
    }
    LightLock_Lock(&sLock);
    if (sOutCount < OUT_FRAMES) {
        f = &sOut[(sOutHead + sOutCount) % OUT_FRAMES];
        f->len = (uint16_t)(len + SNAP);
        memcpy(f->data, "\xaa\xaa\x03\x00\x00\x00", 6);
        wr16(f->data + 6, type);
        memcpy(f->data + SNAP, packet, len);
        sOutCount++;
    } else {
        NitroPort_Log("[net] the game's queue is full: a packet dropped");
    }
    LightLock_Unlock(&sLock);
}

/* ----------------------------------------------------------- checksums */

static uint32_t sum_bytes(uint32_t sum, const uint8_t *p, uint32_t len)
{
    while (len > 1) {
        sum += rd16(p);
        p += 2;
        len -= 2;
    }
    if (len) {
        sum += (uint32_t)p[0] << 8;
    }
    return sum;
}

static uint16_t fold(uint32_t sum)
{
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

/* An IPv4 packet to the game: the header, then the payload (whose checksum,
 * for TCP and UDP, is filled in here with the pseudo-header) */
static void send_ip(uint8_t proto, uint32_t src, uint32_t dst, uint8_t *payload, uint32_t len)
{
    static uint16_t id;
    uint8_t pkt[FRAME_MAX];
    uint32_t sum;

    if (len + 20 > sizeof(pkt) - SNAP) {
        return;
    }
    memset(pkt, 0, 20);
    pkt[0] = 0x45;
    wr16(pkt + 2, 20 + len);
    wr16(pkt + 4, ++id);
    pkt[6] = 0x40; /* don't fragment */
    pkt[8] = 64;
    pkt[9] = proto;
    wr32(pkt + 12, src);
    wr32(pkt + 16, dst);
    wr16(pkt + 10, fold(sum_bytes(0, pkt, 20)));
    if (proto == 6 || proto == 17) {
        int at = proto == 6 ? 16 : 6;

        payload[at] = payload[at + 1] = 0;
        sum = sum_bytes(0, pkt + 12, 8) + proto + len;
        sum = fold(sum_bytes(sum, payload, len));
        if (proto == 17 && sum == 0) {
            sum = 0xffff;
        }
        wr16(payload + at, sum);
    }
    memcpy(pkt + 20, payload, len);
    to_game(0x0800, pkt, 20 + len);
}

static void send_udp(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, const uint8_t *data, uint32_t len)
{
    uint8_t udp[FRAME_MAX];

    if (len + 8 > sizeof(udp) - 40) {
        return;
    }
    wr16(udp, sport);
    wr16(udp + 2, dport);
    wr16(udp + 4, 8 + len);
    memcpy(udp + 8, data, len);
    send_ip(17, src, dst, udp, 8 + len);
}

/* ------------------------------------------------------- ARP and DHCP */

static uint8_t sStation[6], sAp[6];

static void arp(const uint8_t *p, uint32_t len)
{
    uint8_t r[28];

    if (len < 28 || rd16(p + 6) != 1) {
        return; /* (only requests) */
    }
    if (rd32(p + 24) == CLIENT) {
        return; /* (the game checking its own address is free) */
    }
    memcpy(r, p, 6);
    r[6] = 0;
    r[7] = 2; /* a reply */
    memcpy(r + 8, sAp, 6);
    memcpy(r + 14, p + 24, 4);
    memcpy(r + 18, p + 8, 6);
    memcpy(r + 24, p + 14, 4);
    to_game(0x0806, r, sizeof(r));
}

static void dhcp(const uint8_t *b, uint32_t len)
{
    uint8_t r[300], dns[4];
    int type = 0;
    uint32_t i, o;

    if (len < 240 || b[0] != 1 || rd32(b + 236) != 0x63825363) {
        return;
    }
    for (i = 240; i + 1 < len && b[i] != 255;) {
        if (b[i] == 0) {
            i++;
            continue;
        }
        if (b[i] == 53 && b[i + 1] >= 1 && i + 2 < len) {
            type = b[i + 2];
        }
        i += 2 + b[i + 1];
    }
    if (type != 1 && type != 3) {
        return; /* (DISCOVER and REQUEST) */
    }
    NitroPort_GetWifiDns(dns);
    memset(r, 0, sizeof(r));
    r[0] = 2;
    r[1] = 1;
    r[2] = 6;
    memcpy(r + 4, b + 4, 4);   /* xid */
    memcpy(r + 10, b + 10, 2); /* flags */
    wr32(r + 16, CLIENT);
    wr32(r + 20, GATEWAY);
    memcpy(r + 28, b + 28, 16); /* the client's hardware address */
    wr32(r + 236, 0x63825363);
    o = 240;
    r[o++] = 53, r[o++] = 1, r[o++] = type == 1 ? 2 : 5; /* OFFER, ACK */
    r[o++] = 54, r[o++] = 4, wr32(r + o, GATEWAY), o += 4;
    r[o++] = 51, r[o++] = 4, wr32(r + o, 86400), o += 4;
    r[o++] = 1, r[o++] = 4, wr32(r + o, NETMASK), o += 4;
    r[o++] = 3, r[o++] = 4, wr32(r + o, GATEWAY), o += 4;
    r[o++] = 6, r[o++] = 4, memcpy(r + o, dns, 4), o += 4;
    r[o++] = 255;
    NitroPort_Log("[net] DHCP %s: the game is 10.0.2.15, DNS %u.%u.%u.%u", type == 1 ? "offer" : "ack", dns[0], dns[1],
                  dns[2], dns[3]);
    send_udp(GATEWAY, 67, 0xffffffff, 68, r, o);
}

/* -------------------------------------------------------------- UDP */

#define UDP_MAX 16

/* One 3DS socket for each of the game's own UDP ports, whatever it sends to
 * from it, and whatever comes to it handed to the game from where it came:
 * one address and port that every peer sees the same, as a home router gives
 * games ("full cone"). GameSpy's NAT negotiation, which joins two games for
 * a battle or the Wi-Fi Club, learns a game's address from its server and
 * gives it to the other game: a socket per destination showed each a
 * different port. */
typedef struct {
    int used, sock;
    uint16_t cport;
    int dnsOnly;    /* (only lookups sent: closed once one is answered) */
    int viaGateway; /* (a lookup sent to the gateway: its answer comes from it) */
    u64 last;
} Udp;

static Udp sUdp[UDP_MAX];

static void udp_close(Udp *u)
{
    if (u->used) {
        closesocket(u->sock);
        u->used = 0;
    }
}

/* (PORT_NET_TRACE=1: each UDP datagram but the lookups logged, the first
 * 600, to see the games' own traffic to each other) */
static int sTrace;

static void udp_trace(const char *dir, uint16_t cport, uint32_t ip, uint16_t port, const uint8_t *d, uint32_t len)
{
    static int lines;
    char hex[3 * 48 + 1];
    uint32_t i, n = len < 48 ? len : 48;

    /* (the DNS answers left out, on 53 or the local server's shifted port) */
    if (!sTrace || port == 53 || port == 10053 || lines >= 4000) {
        return;
    }
    lines++;
    for (i = 0; i < n; i++) {
        snprintf(hex + 3 * i, 4, " %02x", d[i]);
    }
    hex[3 * n] = '\0';
    NitroPort_Log("[udp] %s game %u, %lu.%lu.%lu.%lu:%u, %lu bytes:%s", dir, cport, (unsigned long)(ip >> 24),
                  (unsigned long)(ip >> 16 & 255), (unsigned long)(ip >> 8 & 255), (unsigned long)(ip & 255), port,
                  (unsigned long)len, hex);
}

static uint32_t dns_address(void)
{
    uint8_t dns[4];

    NitroPort_GetWifiDns(dns);
    return rd32(dns);
}

static void udp_out(uint32_t dip, uint16_t cport, uint16_t dport, const uint8_t *data, uint32_t len)
{
    struct sockaddr_in to;
    uint32_t real = dip;
    Udp *u = NULL, *oldest = &sUdp[0];
    int i, gateway = 0;

    if (dip == GATEWAY && dport == 53) {
        real = dns_address();
        gateway = 1;
    } else if ((dip & ~NETMASK) == ~NETMASK || dip == 0xffffffff || (dip & NETMASK) == (GATEWAY & NETMASK)) {
        udp_trace("dropped", cport, dip, dport, data, len);
        return; /* (broadcasts and our little network: nobody else on it) */
    }
    for (i = 0; i < UDP_MAX; i++) {
        if (sUdp[i].used && sUdp[i].cport == cport) {
            u = &sUdp[i];
            break;
        }
        /* (a free slot first, whatever its time: a lookup's socket, closed
         * at once, left its slot a recent time, and the game's own socket,
         * older, went in its place, a new port at every heartbeat) */
        if (oldest->used && (!sUdp[i].used || sUdp[i].last < oldest->last)) {
            oldest = &sUdp[i];
        }
    }
    if (u == NULL) {
        u = oldest;
        if (u->used) {
            NitroPort_Log("[net] UDP: all %d sockets busy, the game's port %u's goes", UDP_MAX, u->cport);
        }
        udp_close(u);
        u->sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (u->sock < 0) {
            NitroPort_Log("[net] no UDP socket (%d)", errno);
            return;
        }
        {
            int fl = fcntl(u->sock, F_GETFL, 0);

            fcntl(u->sock, F_SETFL, (fl < 0 ? 0 : fl) | O_NONBLOCK);
        }
        u->used = 1;
        u->cport = cport;
        u->dnsOnly = 1;
        u->viaGateway = 0;
    }
    if (dport != 53) {
        u->dnsOnly = 0;
    }
    u->viaGateway |= gateway;
    u->last = osGetTime();
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(real_port(real, dport));
    to.sin_addr.s_addr = htonl(real);
    udp_trace("out", cport, real, dport, data, len);
    sendto(u->sock, data, len, 0, (struct sockaddr *)&to, sizeof(to));
}

static int udp_poll(void)
{
    uint8_t buf[1500];
    int i, busy = 0;
    u64 now = osGetTime();

    for (i = 0; i < UDP_MAX; i++) {
        Udp *u = &sUdp[i];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n;

        if (!u->used) {
            continue;
        }
        n = recvfrom(u->sock, buf, sizeof(buf) - 28, 0, (struct sockaddr *)&from, &flen);
        if (n > 0) {
            uint32_t sip = ntohl(from.sin_addr.s_addr);
            uint16_t sport = ntohs(from.sin_port), shift = NitroPort_GetWifiPortShift();

            busy = 1;
            u->last = now;
            /* (as the game addressed it: the DNS server's low ports moved
             * up, and the gateway answering for the DNS server) */
            if (shift != 0 && sip == dns_address() && sport >= shift && sport - shift < 1024) {
                sport = (uint16_t)(sport - shift);
            }
            if (u->viaGateway && sip == dns_address() && sport == 53) {
                sip = GATEWAY;
            }
            udp_trace("in", u->cport, ntohl(from.sin_addr.s_addr), ntohs(from.sin_port), buf, (uint32_t)n);
            send_udp(sip, sport, CLIENT, u->cport, buf, (uint32_t)n);
            if (u->dnsOnly && sport == 53) {
                /* (a lookup is one question and its answer: the socket goes
                 * at once, the 3DS's are few, 2026-12-05: the GTS's lookups
                 * left none for its validation server's connection) */
                udp_close(u);
            }
        } else if (now - u->last > 30000) {
            udp_close(u);
        }
    }
    return busy;
}

/* -------------------------------------------------------------- TCP */

#define TCP_MAX 12
#define TCP_BUF 32768
#define TCP_MSS 1400
#define TCP_WINDOW 16384

enum { TCP_FREE, TCP_CONNECTING, TCP_SYNACK_SENT, TCP_OPEN };

typedef struct {
    int state, sock;
    uint16_t cport, dport;
    uint32_t dip;
    uint32_t rcvNxt;          /* the next byte from the game */
    uint32_t sndIsn, sndUna, sndNxt;
    uint32_t window;          /* the game's */
    uint32_t mss;             /* the most it takes in a segment (its SYN's MSS) */
    uint8_t buf[TCP_BUF];     /* from the server, from sndUna on */
    uint32_t bufLen;
    int serverEof, finSent, gameFin;
    u64 rto, started, last;
    int retries;
    uint32_t toServer, toGame; /* (bytes, for the report at the end) */
} Tcp;

static Tcp *sTcp[TCP_MAX];

static int seq_lt(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

/* GameSpy's profile server (port 29900), plain text: the exchange logged,
 * the login's secrets masked (the tokens and proofs as "*"), so a refusal
 * the game only shows as a number says which step it was. */
static void gs_log(uint16_t port, const char *dir, const uint8_t *p, int n)
{
    static const char *const secret[] = { "authtoken", "lt", "proof", "response", "challenge", "sesskey",
                                          "passenc", "password", "partnerchallenge", "cdkey" };
    char text[600];
    int k, m = 0, mask = 0;

    if (port != 29900 && port != 29901) {
        return;
    }
    for (k = 0; k < n && m < (int)sizeof(text) - 2; k++) {
        char c = p[k] >= 0x20 && p[k] < 0x7F ? (char)p[k] : '.';

        if (c == '\\') {
            /* (a key starts after an odd backslash, a value after an even) */
            int j, keyLen = 0;
            const uint8_t *key = p + k + 1;

            mask = 0;
            {
                while (k + 1 + keyLen < n && key[keyLen] != '\\') {
                    keyLen++;
                }
                for (j = 0; j < (int)(sizeof(secret) / sizeof(secret[0])); j++) {
                    if ((int)strlen(secret[j]) == keyLen && memcmp(secret[j], key, keyLen) == 0) {
                        /* (the key, then its value masked) */
                        int w;

                        text[m++] = '\\';
                        for (w = 0; w < keyLen && m < (int)sizeof(text) - 3; w++) {
                            text[m++] = (char)key[w];
                        }
                        text[m++] = '\\';
                        text[m++] = '*';
                        k += keyLen + 1;
                        mask = 1;
                        break;
                    }
                }
                if (mask) {
                    continue;
                }
            }
            text[m++] = c;
            continue;
        }
        if (!mask) {
            text[m++] = c;
        }
    }
    text[m] = '\0';
    NitroPort_Log("[net] GameSpy %s (%d bytes): %s", dir, n, text);
}

static void tcp_segment(Tcp *t, uint32_t seq, uint8_t flags, const uint8_t *data, uint32_t len)
{
    uint8_t seg[FRAME_MAX];
    uint32_t hl = (flags & 0x02) ? 24 : 20;

    if (len + hl > sizeof(seg) - 40) {
        return;
    }
    memset(seg, 0, hl);
    wr16(seg, t->dport);
    wr16(seg + 2, t->cport);
    wr32(seg + 4, seq);
    wr32(seg + 8, (flags & 0x10) ? t->rcvNxt : 0);
    seg[12] = (uint8_t)((hl / 4) << 4);
    seg[13] = flags;
    wr16(seg + 14, TCP_WINDOW);
    if (hl == 24) {
        seg[20] = 2, seg[21] = 4, wr16(seg + 22, TCP_MSS); /* MSS */
    }
    if (len) {
        memcpy(seg + hl, data, len);
    }
    send_ip(6, t->dip, CLIENT, seg, hl + len);
}

static void tcp_rst(uint32_t dip, uint16_t dport, uint16_t cport, uint32_t seq, uint32_t ack)
{
    Tcp t;

    memset(&t, 0, sizeof(t));
    t.dip = dip;
    t.dport = dport;
    t.cport = cport;
    t.rcvNxt = ack;
    tcp_segment(&t, seq, 0x14, NULL, 0); /* RST, ACK */
}

static void tcp_free(int i)
{
    if (sTcp[i] != NULL) {
        Tcp *t = sTcp[i];

        NitroPort_Log("[net] TCP %u.%u.%u.%u:%u ended after %lu ms: %lu bytes to the server, %lu to the game%s%s",
                      (unsigned)(t->dip >> 24), (unsigned)(t->dip >> 16) & 255, (unsigned)(t->dip >> 8) & 255,
                      (unsigned)t->dip & 255, t->dport, (unsigned long)(osGetTime() - t->started),
                      (unsigned long)t->toServer, (unsigned long)t->toGame, t->serverEof ? ", the server closed" : "",
                      t->gameFin ? ", the game closed" : "");
        if (sTcp[i]->sock >= 0) {
            closesocket(sTcp[i]->sock);
        }
        free(sTcp[i]);
        sTcp[i] = NULL;
    }
}

static void tcp_abort(int i, const char *why)
{
    Tcp *t = sTcp[i];

    NitroPort_Log("[net] TCP %u.%u.%u.%u:%u closed: %s", (unsigned)(t->dip >> 24), (unsigned)(t->dip >> 16) & 255,
                  (unsigned)(t->dip >> 8) & 255, (unsigned)t->dip & 255, t->dport, why);
    tcp_segment(t, t->sndNxt, 0x14, NULL, 0);
    tcp_free(i);
}

/* A segment from the game */
static void tcp_in(uint32_t dip, const uint8_t *seg, uint32_t len)
{
    uint32_t hl = (uint32_t)(seg[12] >> 4) * 4, seq = rd32(seg + 4), ack = rd32(seg + 8), dlen;
    uint16_t cport = (uint16_t)rd16(seg), dport = (uint16_t)rd16(seg + 2);
    uint8_t flags = seg[13];
    const uint8_t *data = seg + hl;
    Tcp *t = NULL;
    int i, slot = -1;

    if (len < 20 || hl < 20 || hl > len) {
        return;
    }
    dlen = len - hl;
    for (i = 0; i < TCP_MAX; i++) {
        if (sTcp[i] != NULL && sTcp[i]->cport == cport && sTcp[i]->dip == dip && sTcp[i]->dport == dport) {
            t = sTcp[i];
            slot = i;
            break;
        }
    }
    if (flags & 0x04) { /* RST */
        if (t != NULL) {
            NitroPort_Log("[net] the game reset the connection");
            tcp_free(slot);
        }
        return;
    }
    if (t == NULL) {
        struct sockaddr_in to;

        if (!(flags & 0x02) || (flags & 0x10)) { /* only a SYN opens */
            tcp_rst(dip, dport, cport, ack, seq + dlen + ((flags & 0x01) ? 1 : 0));
            return;
        }
        for (i = 0; i < TCP_MAX && sTcp[i] != NULL; i++) {
        }
        if (i == TCP_MAX || (t = calloc(1, sizeof(Tcp))) == NULL) {
            tcp_rst(dip, dport, cport, 0, seq + 1);
            return;
        }
        sTcp[i] = t;
        t->cport = cport;
        t->dport = dport;
        t->dip = dip;
        t->rcvNxt = seq + 1;
        t->sndIsn = (uint32_t)svcGetSystemTick();
        t->sndUna = t->sndNxt = t->sndIsn;
        t->window = rd16(seg + 14);
        t->mss = 536; /* (TCP's default, without the option) */
        {
            uint32_t o = 20;

            while (o + 1 < hl) {
                if (seg[o] == 0) {
                    break;
                }
                if (seg[o] == 1) {
                    o++;
                    continue;
                }
                if (seg[o] == 2 && seg[o + 1] == 4 && o + 4 <= hl) {
                    t->mss = rd16(seg + o + 2);
                }
                if (seg[o + 1] < 2) {
                    break;
                }
                o += seg[o + 1];
            }
            if (t->mss > TCP_MSS) {
                t->mss = TCP_MSS;
            }
            if (t->mss < 64) {
                t->mss = 64;
            }
        }
        t->started = t->last = osGetTime();
        t->sock = socket(AF_INET, SOCK_STREAM, 0);
        if (t->sock < 0) {
            /* (the 3DS's sockets all taken: the UDP ones idle for a second
             * let go, and once more) */
            u64 now = osGetTime();
            int k, freed = 0;

            for (k = 0; k < UDP_MAX; k++) {
                if (sUdp[k].used && now - sUdp[k].last > 1000) {
                    udp_close(&sUdp[k]);
                    freed++;
                }
            }
            NitroPort_Log("[net] no socket for a TCP connection (errno %d): %d idle UDP ones let go", errno, freed);
            t->sock = socket(AF_INET, SOCK_STREAM, 0);
        }
        if (t->sock < 0) {
            tcp_abort(i, "no socket");
            return;
        }
        {
            int fl = fcntl(t->sock, F_GETFL, 0);

            fcntl(t->sock, F_SETFL, (fl < 0 ? 0 : fl) | O_NONBLOCK);
        }
        memset(&to, 0, sizeof(to));
        to.sin_family = AF_INET;
        to.sin_port = htons(real_port(dip, dport));
        to.sin_addr.s_addr = htonl(dip);
        if (connect(t->sock, (struct sockaddr *)&to, sizeof(to)) < 0 && errno != EINPROGRESS && errno != EAGAIN &&
            errno != EALREADY) {
            tcp_abort(i, "can't connect");
            return;
        }
        t->state = TCP_CONNECTING;
        NitroPort_Log("[net] TCP to %u.%u.%u.%u:%u", (unsigned)(dip >> 24), (unsigned)(dip >> 16) & 255,
                      (unsigned)(dip >> 8) & 255, (unsigned)dip & 255, dport);
        return;
    }
    t->last = osGetTime();
    if (flags & 0x02) {
        /* (the SYN again: our SYN-ACK went missing) */
        if (t->state == TCP_SYNACK_SENT) {
            tcp_segment(t, t->sndIsn, 0x12, NULL, 0);
        }
        return;
    }
    if (flags & 0x10) { /* ACK */
        if (t->state == TCP_SYNACK_SENT && ack == t->sndIsn + 1) {
            t->state = TCP_OPEN;
            t->sndUna = ack;
            t->retries = 0;
        } else if (t->state == TCP_OPEN && seq_lt(t->sndUna, ack) && !seq_lt(t->sndNxt, ack)) {
            uint32_t acked = ack - t->sndUna;

            if (t->finSent && ack == t->sndNxt) {
                acked--; /* (the FIN's sequence number holds no byte) */
            }
            if (acked > t->bufLen) {
                acked = t->bufLen;
            }
            memmove(t->buf, t->buf + acked, t->bufLen - acked);
            t->bufLen -= acked;
            t->sndUna = ack;
            t->retries = 0;
            t->rto = osGetTime() + 600;
        }
        t->window = rd16(seg + 14);
    }
    if (t->state != TCP_OPEN) {
        return;
    }
    if (dlen && seq == t->rcvNxt && !t->gameFin) {
        int n = send(t->sock, data, dlen, 0);

        if (n > 0) {
            gs_log(t->dport, "from the game", data, n);
            t->rcvNxt += (uint32_t)n;
            t->toServer += (uint32_t)n;
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            tcp_abort(slot, "send failed");
            return;
        }
    }
    if ((flags & 0x01) && seq + dlen == t->rcvNxt && !t->gameFin) { /* FIN, all its data taken */
        t->rcvNxt++;
        t->gameFin = 1;
        shutdown(t->sock, SHUT_WR);
    }
    if (dlen || (flags & 0x01)) {
        tcp_segment(t, t->sndNxt, 0x10, NULL, 0);
    }
}

/* The servers' sides: connections made, data to forward, retransmission,
 * the ends. 1 if anything happened. */
static int tcp_poll(void)
{
    u64 now = osGetTime();
    int i, busy = 0;

    for (i = 0; i < TCP_MAX; i++) {
        Tcp *t = sTcp[i];
        uint32_t inFlight, unsent, space;

        if (t == NULL) {
            continue;
        }
        if (t->state == TCP_CONNECTING) {
            /* (connect again: "already connected" once it's made, "in
             * progress" meanwhile, else why it failed; libctru's poll and
             * SO_ERROR on a connecting socket said "refused" at once) */
            struct sockaddr_in to;
            int r, e;

            memset(&to, 0, sizeof(to));
            to.sin_family = AF_INET;
            to.sin_port = htons(real_port(t->dip, t->dport));
            to.sin_addr.s_addr = htonl(t->dip);
            r = connect(t->sock, (struct sockaddr *)&to, sizeof(to));
            e = r < 0 ? errno : 0;
            if (r == 0 || e == EISCONN) {
                t->state = TCP_SYNACK_SENT;
                t->sndNxt = t->sndIsn + 1;
                tcp_segment(t, t->sndIsn, 0x12, NULL, 0); /* SYN, ACK */
                t->rto = now + 600;
                busy = 1;
            } else if (e != EINPROGRESS && e != EALREADY && e != EAGAIN && e != EWOULDBLOCK) {
                NitroPort_Log("[net] connect: errno %d", e);
                tcp_abort(i, "the server refused");
            } else if (now - t->started > 15000) {
                tcp_abort(i, "the server didn't answer");
            }
            continue;
        }
        if (t->state == TCP_SYNACK_SENT) {
            if (now > t->rto) {
                if (++t->retries > 6) {
                    tcp_abort(i, "the game didn't answer");
                    continue;
                }
                tcp_segment(t, t->sndIsn, 0x12, NULL, 0);
                t->rto = now + (600u << t->retries);
            }
            continue;
        }
        /* From the server, as much as the buffer takes */
        space = TCP_BUF - t->bufLen;
        if (space > 0 && !t->serverEof) {
            int n = recv(t->sock, t->buf + t->bufLen, space, 0);

            if (n > 0) {
                gs_log(t->dport, "from the server", t->buf + t->bufLen, n);
                t->bufLen += (uint32_t)n;
                t->toGame += (uint32_t)n;
                busy = 1;
            } else if (n == 0) {
                t->serverEof = 1;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                NitroPort_Log("[net] TCP recv: errno %d", errno);
                tcp_abort(i, "the server's side broke");
                continue;
            }
        }
        /* To the game, within its window */
        inFlight = t->sndNxt - t->sndUna - (t->finSent ? 1u : 0u);
        unsent = t->bufLen > inFlight ? t->bufLen - inFlight : 0;
        while (unsent > 0 && inFlight < t->window) {
            uint32_t n = unsent;

            if (n > t->mss) {
                n = t->mss;
            }
            if (n > t->window - inFlight) {
                n = t->window - inFlight;
            }
            tcp_segment(t, t->sndNxt, 0x18, t->buf + inFlight, n); /* PSH, ACK */
            if (t->sndNxt == t->sndUna) {
                t->rto = now + 600;
            }
            t->sndNxt += n;
            inFlight += n;
            unsent -= n;
            busy = 1;
        }
        if (t->serverEof && !t->finSent && unsent == 0) {
            tcp_segment(t, t->sndNxt, 0x11, NULL, 0); /* FIN, ACK */
            t->sndNxt++;
            t->finSent = 1;
            t->rto = now + 600;
        }
        /* What the game didn't acknowledge, again (from the first byte it
         * didn't) */
        if (t->sndUna != t->sndNxt && now > t->rto) {
            if (++t->retries > 8) {
                tcp_abort(i, "the game stopped acknowledging");
                continue;
            }
            t->sndNxt = t->sndUna;
            if (t->finSent) {
                t->finSent = 0;
            }
            t->rto = now + (600u << (t->retries < 4 ? t->retries : 4));
        }
        if (t->finSent && t->sndUna == t->sndNxt && t->gameFin) {
            tcp_free(i); /* (both sides closed) */
            continue;
        }
        if (now - t->last > 300000) {
            tcp_abort(i, "idle");
        }
    }
    return busy;
}

/* ------------------------------------------------------------ the thread */

static void packet_in(const uint8_t *f, uint32_t len)
{
    uint32_t type = rd16(f + 6), hl, total, src, dst;
    const uint8_t *ip = f + SNAP;
    len -= SNAP;
    if (type == 0x0806) {
        arp(ip, len);
        return;
    }
    if (type != 0x0800 || len < 20 || (ip[0] >> 4) != 4) {
        return;
    }
    hl = (uint32_t)(ip[0] & 15) * 4;
    total = rd16(ip + 2);
    if (hl < 20 || total < hl || total > len) {
        return;
    }
    src = rd32(ip + 12);
    dst = rd32(ip + 16);
    (void)src;
    switch (ip[9]) {
    case 1: /* ICMP: an echo request answered here */
        if (total - hl >= 8 && ip[hl] == 8) {
            uint8_t r[FRAME_MAX];
            uint32_t n = total - hl;

            memcpy(r, ip + hl, n);
            r[0] = 0;
            r[2] = r[3] = 0;
            wr16(r + 2, fold(sum_bytes(0, r, n)));
            send_ip(1, dst, CLIENT, r, n);
        }
        break;
    case 6:
        tcp_in(dst, ip + hl, total - hl);
        break;
    case 17:
        if (total - hl >= 8) {
            const uint8_t *u = ip + hl;
            uint32_t ulen = rd16(u + 4);

            if (ulen < 8 || ulen > total - hl) {
                break;
            }
            if (rd16(u + 2) == 67) {
                dhcp(u + 8, ulen - 8);
            } else {
                udp_out(dst, (uint16_t)rd16(u), (uint16_t)rd16(u + 2), u + 8, ulen - 8);
            }
        }
        break;
    default:
        break;
    }
}

/* (the socket service's buffer, when this code started the service: the
 * service keeps it mapped until socExit, past the program's end -- 1 MB of
 * the game's memory gone from every later launch until the console
 * restarts) */
static u32 *sSocCtx;
static int sSocOwned;

static int sock_ready(void)
{
    u32 *ctx = sSocCtx;
    static int ok, told;
    Result rc;

    if (ok) {
        return 1;
    }
    if (ctx == NULL) {
        ctx = sSocCtx = memalign(0x1000, 0x100000);
        if (ctx == NULL) {
            return 0;
        }
    }
    rc = socInit(ctx, 0x100000);
    if (R_FAILED(rc)) {
        /* (already started, by the network console of a debug build: this
         * libctru answers a second socInit with an error; sockets that can
         * be made say the service is there) */
        int probe = socket(AF_INET, SOCK_DGRAM, 0);

        if (probe >= 0) {
            closesocket(probe);
            free(ctx);
            sSocCtx = NULL;
            ok = 1;
            aptSetSleepAllowed(false);
            NitroPort_Log("[net] the 3DS's network is up (the socket service already started)");
            return 1;
        }
    }
    if (R_FAILED(rc)) {
        if (!told) {
            told = 1;
            NitroPort_Log("[net] the 3DS's network isn't there (socInit %08lx): is Wi-Fi on?", (unsigned long)rc);
        }
        return 0;
    }
    ok = 1;
    sSocOwned = 1;
    aptSetSleepAllowed(false);
    NitroPort_Log("[net] the 3DS's network is up");
    return 1;
}

static void net_thread(void *arg)
{
    (void)arg;
    for (;;) {
        Frame f;
        int busy = 0, i;

        if (!sOn || sQuit) {
            /* (the game left the access point: its connections end) */
            for (i = 0; i < TCP_MAX; i++) {
                tcp_free(i);
            }
            for (i = 0; i < UDP_MAX; i++) {
                udp_close(&sUdp[i]);
            }
            if (sQuit) {
                return;
            }
            LightEvent_WaitTimeout(&sWake, 100000000LL);
            continue;
        }
        if (!sock_ready()) {
            LightEvent_WaitTimeout(&sWake, 100000000LL);
            continue;
        }
        for (;;) {
            int got = 0;

            LightLock_Lock(&sLock);
            if (sInCount > 0) {
                f = sIn[sInHead];
                sInHead = (sInHead + 1) % IN_FRAMES;
                sInCount--;
                got = 1;
            }
            LightLock_Unlock(&sLock);
            if (!got) {
                break;
            }
            packet_in(f.data, f.len);
            busy = 1;
        }
        busy |= udp_poll();
        busy |= tcp_poll();
        if (!busy) {
            LightEvent_WaitTimeout(&sWake, 2000000LL); /* 2 ms */
        }
    }
}

void NitroPort_NetStart(const uint8_t stationMac[6], const uint8_t apMac[6])
{
    memcpy(sStation, stationMac, 6);
    memcpy(sAp, apMac, 6);
    sTrace = getenv("PORT_NET_TRACE") != NULL && atoi(getenv("PORT_NET_TRACE")) != 0;
    if (!sThreadStarted) {
        s32 prio = 0x30;

        LightLock_Init(&sLock);
        LightEvent_Init(&sWake, RESET_ONESHOT);
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        /* (on the game's core, just above its priority: it sleeps nearly
         * always, waking every 2 ms while there's traffic. On the system
         * core, core 1, the app's small share of it held each packet for
         * seconds: the game's DNS answers came after it had given up) */
        sNetThread = threadCreate(net_thread, NULL, 64 * 1024, prio - 1, -2, false);
        if (sNetThread == NULL) {
            /* (why: the process's threads against its limit; then once more
             * with a smaller stack, which is plenty for this thread) */
            Handle limit;
            ResourceLimitType type = RESLIMIT_THREAD;
            s64 now = -1, most = -1;

            if (R_SUCCEEDED(svcGetResourceLimit(&limit, CUR_PROCESS_HANDLE))) {
                svcGetResourceLimitCurrentValues(&now, limit, &type, 1);
                svcGetResourceLimitLimitValues(&most, limit, &type, 1);
                svcCloseHandle(limit);
            }
            NitroPort_Log("[net] no thread for the network (threads %d of %d); again with a 16 KB stack", (int)now,
                          (int)most);
            sNetThread = threadCreate(net_thread, NULL, 16 * 1024, prio - 1, -2, false);
        }
        if (sNetThread == NULL) {
            extern void NitroPort_ThreadCensus(const char *why);

            NitroPort_Log("[net] no thread for the network");
            NitroPort_ThreadCensus("no network thread");
            return;
        }
        sThreadStarted = 1;
    }
    LightLock_Lock(&sLock);
    sInCount = sOutCount = 0;
    LightLock_Unlock(&sLock);
    sOn = 1;
    LightEvent_Signal(&sWake);
    NitroPort_Log("[net] the access point's network is on");
}

/* The program closing: the thread closes its sockets and ends before exit() closes the socket service under it */
void NitroPort_NetShutdown(void)
{
    if (sThreadStarted) {
        sQuit = 1;
        LightEvent_Signal(&sWake);
        if (R_FAILED(threadJoin(sNetThread, 500000000ULL))) {
            /* (its sockets still in use: left to the system) */
            NitroPort_Log("[net] closing: the network's thread still busy, the sockets left open");
            return;
        }
        sThreadStarted = 0;
    }
    if (sSocOwned) {
        socExit();
        sSocOwned = 0;
        NitroPort_Log("[net] closing: the socket service given back");
    }
}

void NitroPort_NetStop(void)
{
    if (sOn) {
        sOn = 0;
        LightEvent_Signal(&sWake);
        NitroPort_Log("[net] the access point's network is off");
    }
}
