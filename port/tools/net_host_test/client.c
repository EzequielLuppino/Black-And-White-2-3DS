/* Plays the game's TCP/IP stack against net_3ds.c on the PC: DHCP, a DNS query to Kaeru's server, then a TCP
 * connection to the connection test server with an HTTP request, as the game's conntest does. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

void NitroPort_NetStart(const uint8_t s[6], const uint8_t a[6]);
void NitroPort_NetSend(const void *f, uint32_t n);
uint32_t NitroPort_NetTake(void *f, uint32_t max);

void NitroPort_Log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("  log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}
void NitroPort_GetWifiDns(uint8_t d[4]) { d[0] = 178, d[1] = 62, d[2] = 43, d[3] = 212; }
uint16_t NitroPort_GetWifiPortShift(void) { return 0; }
void NitroPort_ThreadCensus(const char *why) { (void)why; }

static uint32_t rd16(const uint8_t *p) { return (p[0] << 8) | p[1]; }
static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static void wr16(uint8_t *p, uint32_t v) { p[0] = v >> 8, p[1] = v; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v; }

static const uint32_t ME = 0x0a00020f;

static void send_ip(uint8_t proto, uint32_t src, uint32_t dst, const uint8_t *pl, uint32_t len)
{
    uint8_t f[1600];
    memcpy(f, "\xaa\xaa\x03\x00\x00\x00\x08\x00", 8);
    memset(f + 8, 0, 20);
    f[8] = 0x45, wr16(f + 10, 20 + len), f[16] = 64, f[17] = proto;
    wr32(f + 20, src), wr32(f + 24, dst);
    memcpy(f + 28, pl, len);
    NitroPort_NetSend(f, 28 + len);
}

/* The next IPv4 packet for the game (its payload, protocol), waiting up to ms */
static int take(uint8_t *ip, int ms)
{
    uint8_t f[1600];
    int i;
    for (i = 0; i < ms; i++) {
        uint32_t n = NitroPort_NetTake(f, sizeof(f));
        if (n > 8 && rd16(f + 6) == 0x0800) {
            memcpy(ip, f + 8, n - 8);
            return (int)(n - 8);
        }
        usleep(1000);
    }
    return 0;
}

static uint32_t sSeq, sAck;
static uint16_t sDport = 80;
static void tcp(uint32_t dst, uint8_t flags, const char *data, uint32_t len)
{
    uint8_t s[1500];
    memset(s, 0, 20);
    wr16(s, sDport == 80 ? 40000 : 40001), wr16(s + 2, sDport), wr32(s + 4, sSeq), wr32(s + 8, sAck);
    s[12] = 5 << 4, s[13] = flags, wr16(s + 14, 8192);
    memcpy(s + 20, data, len);
    send_ip(6, ME, dst, s, 20 + len);
}

/* The login's start, as the game's SSL begins it: a TLS 1.0 hello (RC4 suites, as the DS offers) to Kaeru's
 * login server, port 443, and its answer (several packets: the certificates) through to the end of the
 * server's hello */
static int tls_hello(uint32_t nas)
{
    static uint8_t hello[] = {
        0x16, 0x03, 0x01, 0x00, 0x2f, 0x01, 0x00, 0x00, 0x2b, 0x03, 0x01,
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29,
        30, 31, 32,
        0x00, 0x00, 0x04, 0x00, 0x05, 0x00, 0x04, 0x01, 0x00,
    };
    static uint8_t rx[16384];
    uint8_t ip[1600];
    uint32_t rlen = 0, at;
    int n, idle = 0, done = 0;

    sDport = 443, sSeq = 5000, sAck = 0;
    tcp(nas, 0x02, "", 0);
    { /* (past the first connection's last packets) */
        int k = 0;
        do {
            n = take(ip, 16000);
            k++;
        } while (n && k < 200 && !(ip[9] == 6 && rd16(ip + 20) == 443));
    }
    if (!n || (ip[20 + 13] & 0x12) != 0x12) {
        printf("TLS: no SYN-ACK from the login server (%d bytes, flags %02x)\n", n, n ? ip[33] : 0);
        return 3;
    }
    sSeq = 5001, sAck = rd32(ip + 20 + 4) + 1;
    tcp(nas, 0x18, (const char *)hello, sizeof(hello));
    sSeq += sizeof(hello);
    while (idle < 30 && !done) {
        n = take(ip, 100);
        if (!n) {
            idle++;
            continue;
        }
        idle = 0;
        if (ip[9] == 6) {
            uint32_t hl = (ip[20 + 12] >> 4) * 4, dl = rd16(ip + 2) - 20 - hl, seq = rd32(ip + 24);
            if (dl && seq == sAck && rlen + dl <= sizeof(rx)) {
                memcpy(rx + rlen, ip + 20 + hl, dl), rlen += dl, sAck += dl;
            } else if (dl) {
                printf("TLS: a segment out of order (seq %u, wanted %u, %u bytes)\n", seq, sAck, dl);
            }
            if (rd16(ip + 20) != 443 || (ip[33] & 0x04)) {
                continue;
            }
            if (ip[33] & 0x01) {
                printf("TLS: the server closed the connection\n");
                break;
            }
            tcp(nas, 0x10, "", 0);
            /* (the records so far: done at the server hello's end, handshake type 14) */
            for (at = 0; at + 5 <= rlen;) {
                uint32_t len = rd16(rx + at + 3), h;
                if (at + 5 + len > rlen) {
                    break;
                }
                for (h = at + 5; rx[at] == 0x16 && h + 4 <= at + 5 + len; h += 4 + ((rx[h + 1] << 16) | rd16(rx + h + 2))) {
                    done |= rx[h] == 14;
                }
                at += 5 + len;
            }
        }
    }
    printf("TLS: %u bytes from the login server%s\n", rlen, done ? ", through its hello's end" : " (unfinished)");
    tcp(nas, 0x04, "", 0);
    return done ? 0 : 4;
}

int main(void)
{
    static const uint8_t st[6] = { 0, 9, 0xbf, 0, 0, 1 }, ap[6] = { 2, 0xb2, 0x3d, 0x50, 0, 1 };
    uint8_t ip[1600], q[64], u[300];
    uint32_t conntest = 0;
    int n, i, got = 0, fin = 0;
    char resp[4096] = "";
    size_t rlen = 0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    NitroPort_NetStart(st, ap);
    /* DHCP discover */
    memset(u, 0, sizeof(u));
    wr16(u, 68), wr16(u + 2, 67), wr16(u + 4, 8 + 244);
    u[8] = 1, u[9] = 1, u[10] = 6, wr32(u + 12, 0x1234), memcpy(u + 36, st, 6), wr32(u + 8 + 236, 0x63825363);
    u[8 + 240] = 53, u[8 + 241] = 1, u[8 + 242] = 1, u[8 + 243] = 255;
    send_ip(17, 0, 0xffffffff, u, 8 + 244);
    n = take(ip, 2000);
    printf("DHCP: %s (yiaddr %08x)\n", n ? "answered" : "NO ANSWER", n ? rd32(ip + 28 + 16) : 0);
    /* DNS query for conntest.nintendowifi.net */
    {
        const char *name = "\x08" "conntest" "\x0c" "nintendowifi" "\x03" "net";
        uint32_t ql = 12 + strlen(name) + 1 + 4;
        memset(q, 0, sizeof(q));
        wr16(q, 0xbeef), q[2] = 1, wr16(q + 4, 1);
        strcpy((char *)q + 12, name);
        wr16(q + ql - 4, 1), wr16(q + ql - 2, 1);
        memset(u, 0, 8), wr16(u, 3000), wr16(u + 2, 53), wr16(u + 4, 8 + ql);
        memcpy(u + 8, q, ql);
        send_ip(17, ME, 0xb23e2bd4, u, 8 + ql);
        n = take(ip, 3000);
        if (n > 28 + 12) {
            const uint8_t *d = ip + 28; /* the DNS answer; the last 4 bytes are the A record's address */
            uint32_t dl = rd16(ip + 24) - 8;
            conntest = rd32(d + dl - 4);
        }
        printf("DNS: conntest -> %u.%u.%u.%u\n", conntest >> 24, (conntest >> 16) & 255, (conntest >> 8) & 255,
               conntest & 255);
    }
    if (!conntest) {
        return 1;
    }
    /* TCP: SYN, SYN-ACK, ACK + the request */
    sSeq = 1000, sAck = 0;
    tcp(conntest, 0x02, "", 0);
    n = take(ip, 16000);
    if (!n || (ip[20 + 13] & 0x12) != 0x12) {
        printf("TCP: no SYN-ACK (%d bytes, flags %02x)\n", n, n ? ip[33] : 0);
        return 1;
    }
    sSeq = 1001, sAck = rd32(ip + 20 + 4) + 1;
    printf("TCP: SYN-ACK\n");
    {
        const char *req = "GET / HTTP/1.0\r\nHost: conntest.nintendowifi.net\r\n\r\n";
        tcp(conntest, 0x18, req, strlen(req));
        sSeq += strlen(req);
    }
    for (i = 0; i < 200 && !fin; i++) {
        n = take(ip, 100);
        if (!n || ip[9] != 6) {
            continue;
        }
        {
            uint32_t hl = (ip[20 + 12] >> 4) * 4, dl = rd16(ip + 2) - 20 - hl, seq = rd32(ip + 24);
            if (dl && seq == sAck) {
                if (rlen + dl < sizeof(resp)) {
                    memcpy(resp + rlen, ip + 20 + hl, dl), rlen += dl, resp[rlen] = 0;
                }
                sAck += dl, got += dl;
            }
            if (ip[20 + 13] & 0x01) {
                sAck++, fin = 1;
            }
            tcp(conntest, 0x10 | (fin ? 0x01 : 0), "", 0);
        }
    }
    printf("TCP: %d bytes received%s\n---\n%.300s\n---\n", got, fin ? ", closed by the server" : "", resp);
    if (!strstr(resp, "X-Organization: Nintendo")) {
        return 2;
    }
    return tls_hello(0xb23e2bd4);
}
