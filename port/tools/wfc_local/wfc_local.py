#!/usr/bin/env python3
"""A Nintendo WFC server of your own for the 3DS port, in front of dwc_network_server_emulator.

The game's Wi-Fi code needs four things a server project leaves to the machine it runs on, and this provides them
without administrator rights (the port moves the low ports up: settings.txt wfc_port_shift):

  - a DNS server that sends Nintendo's and GameSpy's names to this machine (port 53 + shift);
  - an HTTP front (80 + shift): the connection test answered here, the rest passed on by host name;
  - an SSL 3.0 front with RC4, the only kind the DS speaks (443 + shift), passing the decrypted login on;
  - a certificate authority of its own, with a server certificate it signs: the port trusts it from wfc-ca.txt in
    the game's folder (the DS trusts only the ROM's list otherwise).

Usage:
  wfc_local.py certs [--dir D]          make the authority and the server certificate (once), and D/wfc-ca.txt
  wfc_local.py run [--ip A] [--shift N] [--dir D]
                                        serve; A is this machine's address on the network (found if left out)

Standard library only. The emulator's own servers (NAS on 9000, game stats 9002, download 9003, GameSpy on 27900
and up) run beside it: see README.md.
"""
import argparse
import hashlib
import hmac  # noqa: F401  (SSL 3.0's MAC is its own, below)
import os
import secrets
import socket
import socketserver
import struct
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))

# The names sent to this machine; anything else is looked up upstream
OUR_SUFFIXES = (".nintendowifi.net", ".gamespy.com", ".gs.nintendowifi.net", "nintendowifi.net", "gamespy.com")
UPSTREAM_DNS = ("1.1.1.1", 53)

# The emulator's HTTP servers, by host name (the rest go to the NAS)
BACKENDS = {
    "nas.nintendowifi.net": 9000,
    "gamestats.gs.nintendowifi.net": 9002,
    "gamestats2.gs.nintendowifi.net": 9002,
    "dls1.nintendowifi.net": 9003,
}
NAS_PORT = 9000

CONNTEST_BODY = (b'<!DOCTYPE html PUBLIC "-//W3C//DTD XHTML 1.0 Transitional//EN" '
                 b'"http://www.w3.org/TR/xhtml1/DTD/xhtml1-transitional.dtd">\n'
                 b'<html><head><title>HTML Page</title></head><body bgcolor="#FFFFFF">'
                 b'This is test.html page</body></html>\n')

LOCK = threading.Lock()


def log(*parts):
    with LOCK:
        print(time.strftime("%H:%M:%S"), *parts, flush=True)


# ------------------------------------------------------------------ RSA and certificates

def is_probable_prime(n, rounds=40):
    if n < 4:
        return n in (2, 3)
    for p in (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37):
        if n % p == 0:
            return n == p
    d, r = n - 1, 0
    while d % 2 == 0:
        d //= 2
        r += 1
    for _ in range(rounds):
        a = secrets.randbelow(n - 3) + 2
        x = pow(a, d, n)
        if x in (1, n - 1):
            continue
        for _ in range(r - 1):
            x = pow(x, 2, n)
            if x == n - 1:
                break
        else:
            return False
    return True


def random_prime(bits):
    while True:
        p = secrets.randbits(bits) | (1 << (bits - 1)) | (1 << (bits - 2)) | 1
        if is_probable_prime(p):
            return p


def rsa_key(bits):
    e = 65537
    while True:
        p, q = random_prime(bits // 2), random_prime(bits // 2)
        phi = (p - 1) * (q - 1)
        if p != q and phi % e != 0:
            n = p * q
            if n.bit_length() == bits:
                return {"n": n, "e": e, "d": pow(e, -1, phi)}


def der(tag, content):
    n = len(content)
    if n < 0x80:
        length = bytes([n])
    else:
        b = n.to_bytes((n.bit_length() + 7) // 8, "big")
        length = bytes([0x80 | len(b)]) + b
    return bytes([tag]) + length + content


def der_int(v):
    b = v.to_bytes(max(1, (v.bit_length() + 8) // 8), "big")
    return der(0x02, b)


def der_seq(*items):
    return der(0x30, b"".join(items))


OID_SHA1_RSA = bytes.fromhex("06092a864886f70d010105")
OID_RSA = bytes.fromhex("06092a864886f70d010101")
OID_C, OID_O, OID_CN = bytes.fromhex("0603550406"), bytes.fromhex("060355040a"), bytes.fromhex("0603550403")


def der_name(country, org, cn):
    def rdn(oid, tag, value):
        return der(0x31, der_seq(oid, der(tag, value.encode())))
    return der_seq(rdn(OID_C, 0x13, country), rdn(OID_O, 0x0C, org), rdn(OID_CN, 0x0C, cn))


def sign_sha1(key, data):
    digest_info = bytes.fromhex("3021300906052b0e03021a05000414") + hashlib.sha1(data).digest()
    k = (key["n"].bit_length() + 7) // 8
    block = b"\x00\x01" + b"\xff" * (k - 3 - len(digest_info)) + b"\x00" + digest_info
    return pow(int.from_bytes(block, "big"), key["d"], key["n"]).to_bytes(k, "big")


def certificate(serial, issuer, subject, subject_key, issuer_key):
    """An X.509 version 1 certificate (no extensions: the DS's parser needs none), SHA-1 with RSA"""
    alg = der_seq(OID_SHA1_RSA, b"\x05\x00")
    spki = der_seq(der_seq(OID_RSA, b"\x05\x00"),
                   der(0x03, b"\x00" + der_seq(der_int(subject_key["n"]), der_int(subject_key["e"]))))
    validity = der_seq(der(0x17, b"250101000000Z"), der(0x17, b"491231235959Z"))
    tbs = der_seq(der_int(serial), alg, issuer, validity, subject, spki)
    return der_seq(tbs, alg, der(0x03, b"\x00" + sign_sha1(issuer_key, tbs)))


CA_NAME = ("US", "BW2-3DS Local WFC", "BW2-3DS Local WFC CA")
SERVER_NAME = ("US", "BW2-3DS Local WFC", "*.*.*")  # (as Kaeru's: the DS matches it to any host name)


def save_key(path, key):
    with open(path, "w") as f:
        for k in ("n", "e", "d"):
            f.write(f"{k} {key[k]:x}\n")


def load_key(path):
    key = {}
    with open(path) as f:
        for line in f:
            k, v = line.split()
            key[k] = int(v, 16)
    return key


def make_certs(d):
    os.makedirs(d, exist_ok=True)
    if os.path.exists(os.path.join(d, "server.der")):
        print(f"{d}: the certificates are there already")
    else:
        print("making the authority's key (2048 bits) and the server's (1024)...")
        ca, server = rsa_key(2048), rsa_key(1024)
        cert = certificate(2, der_name(*CA_NAME), der_name(*SERVER_NAME), server, ca)
        save_key(os.path.join(d, "ca.key"), ca)
        save_key(os.path.join(d, "server.key"), server)
        with open(os.path.join(d, "server.der"), "wb") as f:
            f.write(cert)
    ca = load_key(os.path.join(d, "ca.key"))
    k = (ca["n"].bit_length() + 7) // 8
    with open(os.path.join(d, "wfc-ca.txt"), "w") as f:
        # (the name as the DS's SSL code puts an issuer together: the values, ", " between)
        f.write(f"dn {', '.join(CA_NAME)}\n")
        f.write(f"modulus {ca['n'].to_bytes(k, 'big').hex()}\n")
        f.write(f"exponent {ca['e']:06x}\n")
    print(f"{os.path.join(d, 'wfc-ca.txt')}: copy it to the game's folder on the SD card")


# ------------------------------------------------------------------ DNS

def dns_answer(query, ip):
    """The answer for one question: this machine for our names, upstream's otherwise (None: ask upstream)"""
    if len(query) < 12:
        return None
    i, labels = 12, []
    while i < len(query) and query[i] != 0:
        n = query[i]
        labels.append(query[i + 1:i + 1 + n].decode(errors="replace"))
        i += 1 + n
    name = ".".join(labels).lower()
    qtype = struct.unpack(">H", query[i + 1:i + 3])[0] if i + 3 <= len(query) else 0
    question = query[12:i + 5]
    if not any(name == s.lstrip(".") or name.endswith(s) for s in OUR_SUFFIXES):
        return None
    log(f"DNS  {name} -> {ip}")
    head = query[:2] + b"\x81\x80" + b"\x00\x01" + (b"\x00\x01" if qtype == 1 else b"\x00\x00") + b"\x00\x00\x00\x00"
    answer = b""
    if qtype == 1:
        answer = b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x3c\x00\x04" + socket.inet_aton(ip)
    return head + question + answer


def dns_server(port, ip):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("0.0.0.0", port))
    log(f"DNS on port {port}: Nintendo's and GameSpy's names -> {ip}")
    while True:
        q, peer = s.recvfrom(1500)
        a = dns_answer(q, ip)
        if a is None:
            try:
                u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                u.settimeout(3)
                u.sendto(q, UPSTREAM_DNS)
                a, _ = u.recvfrom(1500)
                u.close()
            except OSError:
                continue
        s.sendto(a, peer)


# ------------------------------------------------------------------ HTTP

def read_head(conn, first=b""):
    data = first
    while b"\r\n\r\n" not in data:
        d = conn.recv(4096)
        if not d:
            break
        data += d
    return data


def host_of(head):
    for line in head.split(b"\r\n")[1:]:
        if line.lower().startswith(b"host:"):
            return line[5:].strip().split(b":")[0].decode(errors="replace").lower()
    return ""


def pipe(src_recv, dst_send, done):
    try:
        while True:
            d = src_recv()
            if not d:
                break
            dst_send(d)
    except OSError:
        pass
    done.set()


class HttpFront(socketserver.BaseRequestHandler):
    def handle(self):
        c = self.request
        head = read_head(c)
        host = host_of(head)
        line = head.split(b"\r\n", 1)[0].decode(errors="replace")
        log(f"HTTP {host} {line}")
        if host.startswith("conntest."):
            c.sendall(b"HTTP/1.0 200 OK\r\nContent-type: text/html\r\nX-Organization: Nintendo\r\n"
                      b"Connection: close\r\nContent-Length: %d\r\n\r\n" % len(CONNTEST_BODY) + CONNTEST_BODY)
            return
        forward(head, BACKENDS.get(host, NAS_PORT), lambda: c.recv(16384), c.sendall)


def forward(first, port, recv, send):
    """first and the rest of the client's side to the emulator's server on port, its answer back"""
    try:
        b = socket.create_connection(("127.0.0.1", port), 10)
    except OSError as e:
        log(f"  the emulator's server on port {port} isn't there ({e})")
        return
    b.sendall(first)
    done = threading.Event()
    threading.Thread(target=pipe, args=(recv, b.sendall, done), daemon=True).start()
    pipe(lambda: b.recv(16384), send, done)
    b.close()


# ------------------------------------------------------------------ SSL 3.0 with RC4

class Rc4:
    def __init__(self, key):
        s = list(range(256))
        j = 0
        for i in range(256):
            j = (j + s[i] + key[i % len(key)]) & 255
            s[i], s[j] = s[j], s[i]
        self.s, self.i, self.j = s, 0, 0

    def crypt(self, data):
        s, i, j = self.s, self.i, self.j
        out = bytearray(data)
        for k in range(len(out)):
            i = (i + 1) & 255
            j = (j + s[i]) & 255
            s[i], s[j] = s[j], s[i]
            out[k] ^= s[(s[i] + s[j]) & 255]
        self.i, self.j = i, j
        return bytes(out)


RC4_MD5, RC4_SHA = 0x0004, 0x0005


class Ssl3Error(Exception):
    pass


class Ssl3Server:
    """The server's side of an SSL 3.0 connection with TLS_RSA_WITH_RC4_128_{MD5,SHA}, as the DS's NitroWiFi
    connects: an RSA key exchange, one certificate, no client certificate, no session resumption"""

    def __init__(self, conn, cert, key):
        self.c, self.cert, self.key = conn, cert, key
        self.buf = b""
        self.transcript = b""
        self.read_cipher = self.write_cipher = None
        self.read_seq = self.write_seq = 0

    # records
    def recv_exact(self, n):
        while len(self.buf) < n:
            d = self.c.recv(16384)
            if not d:
                raise Ssl3Error("the client closed the connection")
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def mac(self, secret, seq, ctype, data):
        h = hashlib.md5 if self.suite == RC4_MD5 else hashlib.sha1
        pad = 48 if self.suite == RC4_MD5 else 40
        inner = h(secret + b"\x36" * pad + struct.pack(">QBH", seq, ctype, len(data)) + data).digest()
        return h(secret + b"\x5c" * pad + inner).digest()

    def read_record(self):
        ctype, major, minor, length = struct.unpack(">BBBH", self.recv_exact(5))
        if major != 3:
            raise Ssl3Error(f"not an SSL 3 record (version {major}.{minor}, type {ctype})")
        data = self.recv_exact(length)
        if self.read_cipher is not None:
            data = self.read_cipher.crypt(data)
            mlen = 16 if self.suite == RC4_MD5 else 20
            data, got = data[:-mlen], data[-mlen:]
            if got != self.mac(self.client_mac, self.read_seq, ctype, data):
                raise Ssl3Error("a record's MAC is wrong")
            self.read_seq += 1
        if ctype == 21:
            raise Ssl3Error(f"alert from the client: level {data[0]}, description {data[1]}")
        return ctype, data

    def write_record(self, ctype, data):
        if self.write_cipher is not None:
            data = self.write_cipher.crypt(data + self.mac(self.server_mac, self.write_seq, ctype, data))
            self.write_seq += 1
        self.c.sendall(struct.pack(">BBBH", ctype, 3, 0, len(data)) + data)

    def read_handshake(self, want):
        while len(getattr(self, "hs_buf", b"")) < 4 or len(self.hs_buf) < 4 + int.from_bytes(self.hs_buf[1:4], "big"):
            ctype, data = self.read_record()
            if ctype != 22:
                raise Ssl3Error(f"wanted a handshake message, got record type {ctype}")
            self.hs_buf = getattr(self, "hs_buf", b"") + data
        n = 4 + int.from_bytes(self.hs_buf[1:4], "big")
        msg, self.hs_buf = self.hs_buf[:n], self.hs_buf[n:]
        if msg[0] != want:
            raise Ssl3Error(f"wanted handshake message {want}, got {msg[0]}")
        return msg

    # the handshake
    def finished(self, sender):
        ms = self.master
        md5 = hashlib.md5(ms + b"\x5c" * 48 + hashlib.md5(self.transcript + sender + ms + b"\x36" * 48).digest())
        sha = hashlib.sha1(ms + b"\x5c" * 40 + hashlib.sha1(self.transcript + sender + ms + b"\x36" * 40).digest())
        return md5.digest() + sha.digest()

    def handshake(self):
        hello = self.read_handshake(1)
        self.transcript += hello
        body = hello[4:]
        self.client_random = body[2:34]
        sid_len = body[34]
        at = 35 + sid_len
        n = struct.unpack(">H", body[at:at + 2])[0]
        suites = [struct.unpack(">H", body[at + 2 + k:at + 4 + k])[0] for k in range(0, n, 2)]
        if RC4_SHA in suites:
            self.suite = RC4_SHA
        elif RC4_MD5 in suites:
            self.suite = RC4_MD5
        else:
            raise Ssl3Error(f"no RC4 suite offered: {[hex(s) for s in suites]}")
        log(f"SSL  hello: version {body[0]}.{body[1]}, suites {[hex(s) for s in suites]} -> {hex(self.suite)}")
        self.server_random = struct.pack(">I", int(time.time())) + secrets.token_bytes(28)
        sh_body = b"\x03\x00" + self.server_random + b"\x20" + secrets.token_bytes(32) + struct.pack(">H", self.suite) + b"\x00"
        msgs = b"\x02" + len(sh_body).to_bytes(3, "big") + sh_body
        certs = len(self.cert).to_bytes(3, "big") + self.cert
        certs = len(certs).to_bytes(3, "big") + certs
        msgs += b"\x0b" + len(certs).to_bytes(3, "big") + certs
        msgs += b"\x0e\x00\x00\x00"
        self.transcript += msgs
        self.write_record(22, msgs)

        cke = self.read_handshake(16)
        self.transcript += cke
        k = (self.key["n"].bit_length() + 7) // 8
        enc = cke[4:]
        if len(enc) == k + 2:  # (TLS's length prefix, if a client sends it)
            enc = enc[2:]
        block = pow(int.from_bytes(enc, "big"), self.key["d"], self.key["n"]).to_bytes(k, "big")
        if block[:2] != b"\x00\x02" or b"\x00" not in block[2:]:
            raise Ssl3Error("the pre-master secret didn't decrypt")
        pre = block[block.index(b"\x00", 2) + 1:]
        if len(pre) != 48:
            raise Ssl3Error(f"a pre-master secret of {len(pre)} bytes")
        cr, sr = self.client_random, self.server_random
        self.master = b"".join(hashlib.md5(pre + hashlib.sha1(l + pre + cr + sr).digest()).digest()
                               for l in (b"A", b"BB", b"CCC"))
        block = b""
        r = 0
        while len(block) < 2 * (16 + 20):
            label = bytes([ord("A") + r]) * (r + 1)
            block += hashlib.md5(self.master + hashlib.sha1(label + self.master + sr + cr).digest()).digest()
            r += 1
        mlen = 16 if self.suite == RC4_MD5 else 20
        self.client_mac, self.server_mac = block[:mlen], block[mlen:2 * mlen]
        client_key, server_key = block[2 * mlen:2 * mlen + 16], block[2 * mlen + 16:2 * mlen + 32]

        ctype, data = self.read_record()
        if ctype != 20:
            raise Ssl3Error(f"wanted the client's change cipher spec, got record type {ctype}")
        self.read_cipher = Rc4(client_key)
        fin = self.read_handshake(20)
        if fin[4:] != self.finished(b"CLNT"):
            raise Ssl3Error("the client's Finished is wrong")
        self.transcript += fin
        self.write_record(20, b"\x01")
        self.write_cipher = Rc4(server_key)
        mine = self.finished(b"SRVR")
        self.write_record(22, b"\x14" + len(mine).to_bytes(3, "big") + mine)
        log("SSL  handshake done")

    def recv(self):
        while True:
            try:
                ctype, data = self.read_record()
            except Ssl3Error:
                return b""
            if ctype == 23:
                return data

    def send(self, data):
        for i in range(0, len(data), 16384):
            self.write_record(23, data[i:i + 16384])


class SslFront(socketserver.BaseRequestHandler):
    cert = key = None

    def handle(self):
        ssl = Ssl3Server(self.request, SslFront.cert, SslFront.key)
        try:
            ssl.handshake()
        except (Ssl3Error, OSError, IndexError, struct.error) as e:
            log(f"SSL  failed: {e}")
            return
        head = b""
        while b"\r\n\r\n" not in head:
            d = ssl.recv()
            if not d:
                return
            head += d
        host = host_of(head)
        log(f"SSL  {host} {head.split(chr(13).encode(), 1)[0].decode(errors='replace')}")
        forward(head, BACKENDS.get(host, NAS_PORT), ssl.recv, ssl.send)


class Server(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


def my_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))
        return s.getsockname()[0]
    finally:
        s.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=("certs", "run"))
    ap.add_argument("--dir", default=os.path.join(HERE, "state"), help="where the keys and certificates are kept")
    ap.add_argument("--ip", help="this machine's address as the console reaches it")
    ap.add_argument("--shift", type=int, default=10000, help="settings.txt's wfc_port_shift (default 10000)")
    a = ap.parse_args()
    if a.command == "certs":
        make_certs(a.dir)
        return
    if not os.path.exists(os.path.join(a.dir, "server.der")):
        make_certs(a.dir)
    SslFront.cert = open(os.path.join(a.dir, "server.der"), "rb").read()
    SslFront.key = load_key(os.path.join(a.dir, "server.key"))
    ip = a.ip or my_ip()
    threading.Thread(target=dns_server, args=(53 + a.shift, ip), daemon=True).start()
    http = Server(("0.0.0.0", 80 + a.shift), HttpFront)
    threading.Thread(target=http.serve_forever, daemon=True).start()
    log(f"HTTP on port {80 + a.shift}")
    https = Server(("0.0.0.0", 443 + a.shift), SslFront)
    log(f"SSL 3.0 on port {443 + a.shift}")
    print(f"\nsettings.txt on the console:\n  wfc_dns {ip}\n  wfc_port_shift {a.shift}\n"
          f"and {os.path.join(a.dir, 'wfc-ca.txt')} in the game's folder.\n", flush=True)
    try:
        https.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    sys.exit(main())
