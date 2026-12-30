#!/usr/bin/env python3
"""The list server for online play: one file, nothing to install (Python 3.8 or newer).   python3 conr_server.py [port, 36110 if left out]
It keeps the list of open sessions, introduces two consoles to each other so that both routers let them through (nobody opens ports), and passes packets
on for the few pairs where that fails. It never sees passwords; what it passes on is encrypted between the consoles. Nothing is written to disk.
Every request must carry a cookie that was sent to that address, so nobody can make this server flood somebody else."""
import hashlib, os, random, socket, struct, sys, time
REG, COOKIE, REGOK, LIST, LISTR, PUNCH, PUNCHREQ, BYE, RELAYC, RELAYH, RELAYD = range(20, 31)
INFO = 58; MAGIC = b"CNR1"

class Server:
    LIFE, RELAY_LIFE = 45, 90; MAX, MAX_IP, MAX_RELAY = 1000, 4, 2000; RATE, RATE_RELAY = 60, 60000      # packets/s for an address; relayed bytes/s for a pair
    def __init__(self, send):
        self.send, self.key = send, os.urandom(32); self.s, self.rid, self.pair, self.rate = {}, {}, {}, {}; self.swept = 0
    def cookie(self, a, e): return hashlib.blake2b(("%s|%d|%d" % (a[0], a[1], e)).encode(), key=self.key, digest_size=16).digest()
    def ok(self, a, c, now):
        e = int(now // 3600); return any(hashlib.blake2b(c, key=self.key).digest() == hashlib.blake2b(self.cookie(a, k), key=self.key).digest() for k in (e, e - 1))
    def spend(self, k, n, per_s, now):
        t, last = self.rate.get(k, (per_s * 2, now)); t = min(per_s * 2, t + (now - last) * per_s)
        self.rate[k] = (t - n if t >= n else t, now); return t >= n
    def sweep(self, now):
        if now - self.swept < 5: return
        self.swept = now
        for k in [k for k, v in self.s.items() if now - v["t"] > self.LIFE]: del self.s[k]
        for r in [r for r, v in self.rid.items() if now - v["t"] > self.RELAY_LIFE]: self.pair.pop((self.rid[r]["c"], self.rid[r]["sid"]), None); del self.rid[r]
        for k in [k for k, v in self.rate.items() if now - v[1] > 30]: del self.rate[k]
    def packet(self, b, a, now):
        if len(b) < 21 or len(b) > 1600 or b[:4] != MAGIC: return
        self.sweep(now); t = b[4]
        if t not in (REG, LIST, PUNCH, BYE, RELAYC, RELAYH): return
        if t not in (RELAYC, RELAYH) and not self.spend(a[0], 1, self.RATE, now): return
        if not self.ok(a, b[5:21], now):
            if self.spend("c" + a[0], 1, self.RATE, now) and len(b) >= 22: self.send(MAGIC + bytes([COOKIE, t]) + self.cookie(a, int(now // 3600)), a)
            return
        b2 = b[21:]
        if t == REG and len(b2) == INFO:
            sid = b2[:16]; e = self.s.get(sid)
            if e and e["a"] != a and e["a"][0] != a[0]: return
            if not e and (len(self.s) >= self.MAX or sum(v["a"][0] == a[0] for v in self.s.values()) >= self.MAX_IP): return
            self.s[sid] = {"a": a, "i": b2, "t": now}; self.send(MAGIC + bytes([REGOK]) + pack(a), a)
        elif t == LIST and len(b) >= 512:
            build = b2[4:8]; l = [v for v in self.s.values() if v["i"][16:20] == build and not v["i"][57]]; random.shuffle(l); l = l[:32]
            for p in range(0, max(1, len(l)), 16): q = l[p:p + 16]; self.send(MAGIC + bytes([LISTR]) + b2[:4] + bytes([p // 16, 1 + (len(l) - 1) // 16 if l else 1, len(q)]) + b"".join(pack(v["a"]) + v["i"] for v in q), a)
        elif t == PUNCH and len(b2) == 16:
            e = self.s.get(b2)
            if e and not e["i"][57]: self.send(MAGIC + bytes([PUNCHREQ]) + pack(a), e["a"])
        elif t == BYE and len(b2) == 16:
            e = self.s.get(b2)
            if e and e["a"] == a: del self.s[b2]
        elif t == RELAYC and len(b2) > 21:
            sid, m = b2[:16], b2[16:]; e = self.s.get(sid); r = self.pair.get((a, sid))
            if m[:4] != MAGIC or m[4] >= 20 or not e: return
            if r is None:
                if len(self.rid) >= self.MAX_RELAY or not self.spend("r" + a[0], 1, 2, now): return
                r = random.getrandbits(32) or 1
                while r in self.rid: r = random.getrandbits(32) or 1
                self.rid[r] = {"c": a, "sid": sid, "t": now}; self.pair[(a, sid)] = r
            self.rid[r]["t"] = now
            if self.spend(r, len(b), self.RATE_RELAY, now): self.send(MAGIC + bytes([RELAYD]) + struct.pack("<I", r) + m, e["a"])
        elif t == RELAYH and len(b2) > 9:
            r, m = struct.unpack("<I", b2[:4])[0], b2[4:]; v = self.rid.get(r); e = v and self.s.get(v["sid"])
            if not e or e["a"] != a or m[:4] != MAGIC or m[4] >= 20: return
            v["t"] = now
            if self.spend(r, len(b), self.RATE_RELAY, now): self.send(MAGIC + bytes([RELAYD]) + bytes(4) + m, v["c"])

def pack(a): return struct.pack("<IH", struct.unpack(">I", socket.inet_aton(a[0]))[0], a[1])

def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 36110
    k = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); k.bind(("0.0.0.0", port)); k.settimeout(5)
    if hasattr(socket, "SIO_UDP_CONNRESET"): k.ioctl(socket.SIO_UDP_CONNRESET, False)
    def send(b, a):
        try: k.sendto(b, a)
        except OSError: pass
    s = Server(send); print("list server on UDP port", port, flush=True); shown = None
    while True:
        try: b, a = k.recvfrom(2048)
        except socket.timeout: s.sweep(time.time())
        except OSError: continue
        else:
            try: s.packet(b, a, time.time())
            except Exception as e: print("bad packet from", a[0], repr(e), flush=True)
        n = (len(s.s), len(s.rid))
        if n != shown: shown = n; print(time.strftime("%H:%M:%S"), "sessions", n[0], "relayed pairs", n[1], flush=True)

if __name__ == "__main__": main()
