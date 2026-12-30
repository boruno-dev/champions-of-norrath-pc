"""Tests of the online code (runtime/net/conet.c) and the list server, in a made-up network: delay, loss, doubled and reordered packets, routers that let nothing
in from outside, attackers. Time is simulated.   python tests/net_test.py [name...]   needs gcc (build once: see build())"""
import ctypes as C, heapq, os, random, struct, subprocess, sys, tempfile
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "server")); import conr_server
R = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
def build():
    o = os.path.join(tempfile.gettempdir(), "conr_net_%d.dll" % os.getpid())
    subprocess.check_call(["gcc", "-O2", "-g", "-shared", "-o", o, R + "/tests/net_shim.c", R + "/runtime/net/conet.c", R + "/runtime/net/monocypher.c", *(["-static"] if os.name == "nt" else ["-fPIC"]), "-fsanitize=undefined", "-fsanitize-undefined-trap-on-error"]); return C.CDLL(o)
L = build(); SEND = C.CFUNCTYPE(None, C.c_void_p, C.c_uint32, C.c_uint16, C.POINTER(C.c_uint8), C.c_int); RND = C.CFUNCTYPE(None, C.POINTER(C.c_uint8), C.c_size_t)
L.t_new.restype = C.c_void_p
def ipn(s): return struct.unpack(">I", bytes(map(int, s.split("."))))[0]
def ips(n): return ".".join(map(str, struct.pack(">I", n)))
MASTER, STUN = ("9.9.9.9", 36110), ("8.8.8.8", 3478)

class Net:
    """nodes at addresses; a router (nat) gives (public ip, port) and lets in only what its rule allows"""
    def __init__(self, seed=1, delay=20, jitter=5, loss=0.0, dup=0.0):
        self.r = random.Random(seed); self.now = 1000.0; self.q = []; self.k = 0; self.node = {}; self.delay, self.jitter, self.loss, self.dup = delay, jitter, loss, dup
        self.nat, self.count, self.tap = {}, {}, None; self.srv = conr_server.Server(lambda b, a: self.wire(MASTER, a, b)); self.cb = []; self.master_up = True
        self.rnd = RND(self._rnd)
    def _rnd(self, b, n):
        for i in range(n): b[i] = self.r.randrange(256)
    def add(self, ip, nat=None, kind=None, port=36100, servers=True):
        n = Node(self, ip, port); self.node[(ip, port)] = n
        if nat: self.nat.setdefault(nat, {"kind": kind, "map": {}, "in": {}, "next": 40000})["map"]; n.nat = nat
        if servers: L.t_servers(C.c_void_p(n.c), ipn(MASTER[0]), MASTER[1], ipn(STUN[0]), STUN[1])
        return n
    def out(self, n, ip, port, b):
        src = (n.ip, n.port)
        if ip in ("255.255.255.255",):
            for (i, p), m in self.node.items():
                if m is not n and p == port and m.lan() == n.lan(): self.wire(src, (i, p), b, n)
            return
        if n.nat and not ip.startswith(n.ip.rsplit(".", 1)[0] + "."):
            t = self.nat[n.nat]; key = (src, (ip, port)) if t["kind"] == "symmetric" else src
            if key not in t["map"]: t["map"][key] = t["next"]; t["in"][t["next"]] = (src, set()); t["next"] += 1
            e = t["map"][key]; t["in"][e][1].add((ip, port)); src = (n.nat, e)
        self.wire(src, (ip, port), b)
    def wire(self, src, dst, b, frm=None):
        if self.tap: b = self.tap(src, dst, b)
        if b is None: return
        self.count[src[0]] = self.count.get(src[0], 0) + len(b)
        for _ in range(1 + (self.r.random() < self.dup)):
            if self.r.random() < self.loss: continue
            self.k += 1; heapq.heappush(self.q, (self.now + self.delay + self.r.random() * self.jitter, self.k, src, dst, bytes(b)))
    def deliver(self, src, dst, b):
        if dst == MASTER: 
            if self.master_up: self.srv.packet(b, src, self.now / 1000)
            return
        if dst == STUN:
            if b[:2] == b"\0\1": self.wire(STUN, src, b"\1\1\0\x0c" + b[4:20] + b"\0\x20\0\x08\0\1" + struct.pack(">HI", src[1] ^ 0x2112, ipn(src[0]) ^ 0x2112a442))
            return
        if dst[0] in self.nat:
            t = self.nat[dst[0]]; e = t["in"].get(dst[1])
            if not e or (t["kind"] != "open" and src not in e[1] and not (t["kind"] == "address" and any(src[0] == x[0] for x in e[1]))): return
            dst = e[0]
        n = self.node.get(dst)
        if n and n.c: L.t_in(C.c_void_p(n.c), C.c_uint64(int(self.now)), ipn(src[0]), C.c_uint16(src[1]), b, len(b))
    def run(self, ms):
        end = self.now + ms
        while self.now < end:
            t = self.now + 20
            while self.q and self.q[0][0] <= t: x = heapq.heappop(self.q); self.now = max(self.now, x[0]); self.deliver(x[2], x[3], x[4])
            self.now = t
            for n in list(self.node.values()):
                if n.c: L.t_tick(C.c_void_p(n.c), C.c_uint64(int(self.now)))
class Node:
    def __init__(self, net, ip, port):
        self.net, self.ip, self.port, self.nat = net, ip, port, None
        self.send = SEND(lambda u, i, p, b, n: net.out(self, ips(i), p, bytes(b[:n]))); self.c = L.t_new(self.send, net.rnd, 1); self("tick", C.c_uint64(int(net.now)))
    def lan(self): return self.nat or self.ip.rsplit(".", 1)[0]
    def __call__(self, f, *a): return getattr(L, "t_" + f)(C.c_void_p(self.c), *a)
    def host(self, name="Game", pw="", diff=1, level=1, max=4, listed=1): self("host", name.encode(), pw.encode(), diff, level, max, listed)
    def join(self, ip, port, pw=""): self("join", ipn(ip), port, pw.encode())
    def hero(self, n, cls=0, lv=1, ready=1): self("hero", n.encode(), cls, lv, ready)
    def __getattr__(self, k):
        w = {"mode": 0, "err": 1, "my": 2, "n": 3, "started": 4, "bad": 5, "old": 6, "limited": 7, "ping": 8, "via": 9, "pubport": 11}
        if k in w: return self("get", w[k])
        raise AttributeError(k)
    def sessions(self):
        o = []; nm = C.create_string_buffer(40); v = (C.c_int * 9)()
        for i in range(32):
            if self("sess", i, nm, v): o.append((i, nm.value.decode(), list(v)))
        return o
    def heard(self):
        b = C.create_string_buffer(200); o = []
        while (f := self("heard", b)) >= 0: o.append((f, b.value.decode()))
        return o
    def gs(self, to, b): self("gs", to, b, len(b))
    def gr(self):
        f = C.c_int(); b = (C.c_uint8 * 2000)(); o = []
        while (n := self("gr", C.byref(f), b, 2000)) >= 0: o.append((f.value, bytes(b[:n])))
        return o
    def roster(self):
        o = []; nm = C.create_string_buffer(40); v = (C.c_int * 3)()
        for i in range(self.n): self("roster", i, nm, v); o.append((nm.value.decode(), *v))
        return o
IDLE, HOST, JOINING, JOINED = range(4)
def lobby4(net, pw="", **k):
    h = net.add("192.168.1.10"); h.hero("Hostess", 2, 12); h.host("Test", pw, 2, 12, **k); c = []
    for i in range(3): x = net.add("192.168.1.%d" % (20 + i)); x.hero("P%d" % (i + 2), i, i + 1); x.join("192.168.1.10", 36100, pw); c.append(x); net.run(1500); x.hero("P%d" % (i + 2), i, i + 1)
    net.run(1500); return h, c

def t_four_players_and_game_packets():
    for loss in (0, .05, .2):
        net = Net(3, loss=loss, dup=loss / 2, jitter=30); h, c = lobby4(net, "secret"); net.run(4000)
        assert [x.mode for x in c] == [JOINED] * 3, (loss, [x.err for x in c]); assert sorted(x.my for x in c) == [1, 2, 3] and h.n == 4
        assert all(x.roster()[0][:3] == ("Hostess", 2, 12) for x in c)
        assert h("start"); net.run(3000); assert all(x.started for x in c); al = {0: h}; al.update({x.my: x for x in c}); [x.gr() for x in al.values()]
        got = {}; big = bytes(range(256)) * 5
        for r in range(100):
            for a in al:
                for b in al:
                    if a != b: al[a].gs(b, bytes([a, b, r]) + big)
            net.run(40 if r < 99 else 400)
            for b in al:
                for f, m in al[b].gr(): assert m[0] == f and m[1] == b and m[3:] == big; got[(f, b, m[2])] = got.get((f, b, m[2]), 0) + 1
        assert max(got.values()) == 1, "a doubled packet came through"; assert len(got) > 1200 * (1 - loss) ** 2 * .93, (loss, len(got)); assert loss or len(got) == 1200
def t_passwords():
    net = Net(4); h = net.add("192.168.1.10"); h.hero("H"); h.host("Locked", "right"); x = net.add("192.168.1.20"); x.hero("X")
    for p in ("", "wrong", "Right", "right "): x.join("192.168.1.10", 36100, p); net.run(2000); assert x.mode == IDLE and x.err == 2, (p, x.mode, x.err)
    net.run(60000); x.join("192.168.1.10", 36100, "right"); net.run(1500); assert x.mode == JOINED
    h2 = net.add("192.168.1.11"); h2.host("Open", ""); y = net.add("192.168.1.21"); y.join("192.168.1.11", 36100, "whatever"); net.run(1500); assert y.mode == IDLE and y.err == 2     # (the menus never ask for one there)
def t_guessing_is_rationed():
    net = Net(5); h = net.add("192.168.1.10"); h.hero("H"); h.host("Locked", "right"); w = b = 0
    xs = [net.add("192.168.1.%d" % i) for i in range(20, 60)]
    for r in range(150):
        for x in xs: x.join("192.168.1.10", 36100, "guess%d" % r)
        net.run(400)
        for x in xs: w += x.err == 2; b += x.err == 6
    assert w <= 20 + 60 / 3 + 5, w; assert b > 500; print("    40 consoles, 60 s: %d guesses let through, %d turned away" % (w, b))
def t_forged_changed_repeated():
    net = Net(6); h, c = lobby4(net); assert h("start"); net.run(1500); seen = []; r = random.Random(1)
    def tap(s, d, b): seen.append((s, d, b)); return b
    net.tap = tap
    for i in range(50): c[0].gs(0, b"hello%d" % i); net.run(20)
    net.tap = None; net.run(200); h.gr(); n0 = h.n; ev = "192.168.1.66"
    for s, d, b in seen: net.wire(s, d, b); net.wire((ev, 5), d, b)
    net.run(500); assert h.gr() == [] and h.old > 50
    for k in range(4000):
        s, d, b = r.choice(seen); m = bytearray(b)
        for _ in range(r.randrange(1, 4)): m[r.randrange(5, len(m))] ^= 1 << r.randrange(8)
        net.wire(s if k % 2 else (ev, 5), d, bytes(m)[: r.randrange(1, len(m) + 1)] if k % 3 == 0 else bytes(m))
        if k % 50 == 0: net.run(20)
    net.run(500); assert h.gr() == []; assert h.mode == HOST and all(x.mode == JOINED for x in c); c[0].gs(0, b"still here"); net.run(100); assert h.gr() == [(c[0].my, b"still here")]
def t_random_garbage():
    net = Net(7); h, c = lobby4(net, "pw"); c[2]("leave"); net.run(300); c[2]("browse", 1); r = random.Random(2); al = [h] + c
    for k in range(60000):
        n = r.choice((r.randrange(0, 40), r.choice((22, 25, 38, 58, 71, 89, 96)), r.randrange(0, 1700))); b = b"CNR1" + bytes([r.randrange(0, 34)]) + r.randbytes(n) if r.random() < .95 else r.randbytes(n)
        x = r.choice(al); src = r.choice((("6.6.6.6", 1), MASTER, STUN, ("192.168.1.10", 36100)))
        if src == STUN: b = b"\1\1" + r.randbytes(n)
        L.t_in(C.c_void_p(x.c), C.c_uint64(int(net.now)), ipn(src[0]), C.c_uint16(src[1]), b, len(b)); net.srv.packet(b, ("6.6.6.%d" % r.randrange(1, 200), 7), net.now / 1000)
        if k % 200 == 0: net.run(20)
    assert h.mode == HOST and c[0].mode == JOINED and c[1].mode == JOINED
def t_player_sends_garbage():
    """somebody who joined properly and sends rubbish inside the encryption"""
    net = Net(8); h, c = lobby4(net); assert h("start"); net.run(1500); r = random.Random(3)
    for k in range(3000): c[0].gs(r.randrange(-3, 9), r.randbytes(r.randrange(0, 1500))); c[0]("vs", k & 65535, r.randbytes(600), r.randrange(-1, 700)); c[0]("say", r.randbytes(130).replace(b"\0", b"x")); k % 20 or net.run(20)
    net.run(3000); assert all(set(t) <= set(map(chr, range(32, 127))) and len(t) <= 120 for x in (h, c[1], c[2]) for f, t in x.heard()); assert all(x.mode == JOINED for x in c)
def t_full_started_leaving():
    net = Net(9); h, c = lobby4(net, max=3); assert c[2].mode == IDLE and c[2].err == 3
    c[0]("leave"); net.run(300); assert h.n == 2 and c[1].my == 1; c[2].join("192.168.1.10", 36100); net.run(1000); assert c[2].my == 2
    h("kick", 1); net.run(300); assert c[1].mode == IDLE and c[1].err == 9 and c[2].my == 1
    c[2].hero("Z", ready=0); net.run(1500); assert not h("start"); c[2].hero("Z", ready=1); net.run(1500); assert h("start"); net.run(1500)
    c[0].join("192.168.1.10", 36100); net.run(1500); assert c[0].err == 4, c[0].err
    h("leave"); net.run(300); assert c[2].mode == IDLE and c[2].err == 8
def t_silence():
    net = Net(10); h, c = lobby4(net); net.node.pop((c[0].ip, 36100)); net.run(9500); assert h.n == 3; net.node.pop((h.ip, 36100)); net.run(9500); assert c[1].mode == IDLE and c[1].err == 7
def t_chat():
    net = Net(11, loss=.3, dup=.2, jitter=60); h, c = lobby4(net); net.run(4000); assert all(x.mode == JOINED for x in c)
    for i in range(6): c[0]("say", b"line %d" % i); h("say", b"host %d" % i); net.run(700)
    net.run(15000)
    for x in (h, *c): g = x.heard(); assert [t for f, t in g if f == c[0].my] == ["line %d" % i for i in range(6)] and [t for f, t in g if f == 0] == ["host %d" % i for i in range(6)], g
def t_same_network_list():
    net = Net(12); net.master_up = False; h = net.add("192.168.1.10"); h.hero("H", 1, 17); h.host("Friday night", "pw", 3, 17); g = net.add("192.168.1.11", port=36101); g.host("Second", "", 1, 2)
    x = net.add("192.168.1.20"); x("browse", 1); net.run(2500); s = {n: v for _, n, v in x.sessions()}; assert s["Friday night"][:5] == [3, 17, 1, 4, 1] and s["Second"][4] == 0, s; assert 35 <= s["Friday night"][5] <= 90, s
    assert all(v[8] for v in s.values()); h("leave"); net.run(12000); assert [n for _, n, _ in x.sessions()] == ["Second"]
def nat_pair(kh, kc, want_via):
    net = Net(13); h = net.add("192.168.1.10", "50.0.0.1", kh); h.hero("H", 1, 9); h.host("Net game", "pw", 2, 9); net.run(3000); x = net.add("192.168.7.20", "60.0.0.1", kc); x.hero("X"); x("browse", 1); net.run(15000)
    s = x.sessions(); assert len(s) == 1 and s[0][2][6], (kh, kc, s); v = s[0][2]; assert v[7] == want_via, (kh, kc, v); assert x("join_s", s[0][0], b"pw"); net.run(3000); assert x.mode == JOINED, (kh, kc, x.err); assert x.via == want_via
    x.hero("X"); net.run(1500); assert h("start"); net.run(2000); x.gs(0, b"a" * 1300); h.gs(1, b"b" * 1300); net.run(200); assert h.gr()[-1:] == [(1, b"a" * 1300)] and x.gr()[-1:] == [(0, b"b" * 1300)]
    net.run(100000); x.gs(0, b"late"); net.run(200); assert h.gr()[-1:] == [(1, b"late")], "cut off after 100 s"; return v[5]
def t_internet_through_routers():
    for kh, kc, via in (("open", "port", 0), ("address", "port", 0), ("port", "port", 0), ("port", "address", 0), ("symmetric", "address", 0), ("symmetric", "port", 1), ("symmetric", "symmetric", 1)): print("    host behind %-9s player behind %-9s: %s, ping %d" % (kh, kc, "through the list server" if via else "straight", nat_pair(kh, kc, via)))
def t_address_typed_in():
    net = Net(14); net.master_up = False; h = net.add("192.168.1.10", "50.0.0.1", "open"); h.host("G", "pw"); net.run(3000); assert ips(h("get", 10) & 0xffffffff) == "50.0.0.1"; x = net.add("192.168.7.20", "60.0.0.1", "port"); x.join("50.0.0.1", h.pubport, "pw"); net.run(2000); assert x.mode == JOINED
    y = net.add("192.168.8.20", "61.0.0.1", "port"); y.join("50.0.0.99", 36100, ""); net.run(11000); assert y.mode == IDLE and y.err == 1
def t_no_flooding():
    """nobody gets more bytes than were sent in his name"""
    net = Net(15); h, c = lobby4(net, "pw"); r = random.Random(4); v = ("7.7.7.7", 99); got = [0]; sent = [0]
    def tap(s, d, b): got[0] += len(b) * (d == v); return b
    net.tap = tap
    for k in range(5000):
        t = r.choice((1, 3, 5, 7, 20, 23, 25, 28, 29)); b = b"CNR1" + bytes([t]) + r.randbytes(r.choice((58, 59, 66, 74, 91, 20, 507))); sent[0] += len(b); net.deliver(v, r.choice(((h.ip, 36100), MASTER)), b)
        if k % 20 == 0: net.run(20)
    assert got[0] <= sent[0] * .6, (got, sent); print("    %d bytes in a false name, %d bytes to that address" % (sent[0], got[0]))
if __name__ == "__main__":
    al = {k[2:]: f for k, f in list(globals().items()) if k.startswith("t_")}; bad = 0
    for k in sys.argv[1:] or al:
        try: al[k](); print("ok  ", k.replace("_", " "), flush=True)
        except AssertionError as e:
            import traceback; traceback.print_exc(); print("BAD ", k, flush=True); bad += 1
    sys.exit(bad)
