"""pretend routers for runtime/net/upnp.c (nothing leaves this PC)"""
import os, random, re, socket, subprocess, sys, tempfile, threading
R = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."); X = os.path.join(tempfile.gettempdir(), "upnp_test_%d.exe" % os.getpid())
subprocess.check_call(["gcc", "-O1", "-g", "-Wall", "-Wextra", "-o", X, R + "/tests/upnp_test.c", R + "/runtime/net/upnp.c", *(["-lws2_32", "-static"] if os.name == "nt" else []), "-fsanitize=undefined", "-fsanitize-undefined-trap-on-error"])
def router(ppp=False, absolute=False, used=(), permanent=False, ip="50.1.2.3", junk=None, evil=False, deny=False):
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(("127.0.0.1", 0)); t = socket.socket(); t.bind(("127.0.0.1", 0)); t.listen(9); log = []; port = t.getsockname()[1]
    svc = "urn:schemas-upnp-org:service:WAN%sConnection:1" % ("PPP" if ppp else "IP")
    def ssdp():
        while True:
            try: b, a = u.recvfrom(2000)
            except OSError: return
            u.sendto(junk() if junk else b"HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\nLocation: http://%s:%d/d.xml\r\nST: x\r\n\r\n" % (b"10.9.9.9" if evil else b"127.0.0.1", port), a)
    def web():
        while True:
            try: c, _ = t.accept()
            except OSError: return
            try:
                b = b""
                while b"\r\n\r\n" not in b: b += c.recv(4096)
                m = re.search(rb"Content-Length: (\d+)", b)
                while m and len(b.split(b"\r\n\r\n", 1)[1]) < int(m.group(1)): b += c.recv(4096)
                s = b.decode("latin1"); st = "200 OK"
                if junk: c.sendall(junk())
                elif s.startswith("GET"): o = "<root><service><serviceType>urn:x:Layer3</serviceType><controlURL>/no</controlURL></service><service>\n <serviceType>%s</serviceType><controlURL>%s</controlURL></service></root>" % (svc, "http://127.0.0.1:%d/ctl/x" % port if absolute else "ctl/x")
                else:
                    assert "SOAPAction: \"" + svc in s and s.startswith("POST /ctl/x"), s; o = ""; e = 0
                    if "AddPortMapping" in s: x = int(re.search("<NewExternalPort>(\\d+)", s).group(1)); l = int(re.search("<NewLeaseDuration>(\\d+)", s).group(1)); assert "<NewInternalClient>192.168.1.10<" in s; e = 606 if deny else 718 if x in used else 725 if permanent and l else 0; log.append(("add", x, l, e))
                    elif "DeletePort" in s: log.append(("del", int(re.search("<NewExternalPort>(\\d+)", s).group(1))))
                    else: o = "<NewExternalIPAddress>%s</NewExternalIPAddress>" % ip
                    if e: st = "500 Internal Server Error"; o = "<errorCode>%d</errorCode>" % e
                if not junk: c.sendall(("HTTP/1.1 %s\r\nContent-Length: %d\r\n\r\n%s" % (st, len(o), o)).encode())
            except OSError: pass
            c.close()
    for f in (ssdp, web): threading.Thread(target=f, daemon=True).start()
    p = subprocess.run([X, str(u.getsockname()[1])], capture_output=True, text=True, timeout=60); u.close(); t.close(); return p.returncode, p.stdout.strip(), log
def ck(n, r, out, log=None): ok = r[0] == 0 and re.search(out, r[1]) and (log is None or r[2] == log); print("ok  " if ok else "BAD ", n, "" if ok else r, flush=True); return not ok
bad = ck("plain router", router(), "open 36100 ip 32010203", [("add", 36100, 3600, 0), ("del", 36100)]); bad += ck("PPP, absolute address", router(ppp=True, absolute=True), "open 36100")
bad += ck("port already used", router(used=(36100, 36101)), "open 36102"); bad += ck("only permanent openings", router(permanent=True), "open 36100", [("add", 36100, 3600, 725), ("add", 36100, 0, 0), ("del", 36100)])
bad += ck("router behind another router", router(ip="100.70.1.1"), "ip 00000000"); bad += ck("refuses", router(deny=True), "open -1"); bad += ck("points somewhere else", router(evil=True), "find -1")
r = random.Random(1); W = [b"HTTP/1.1 200 OK\r\n", b"Location: http://127.0.0.1:1/", b"LOCATION:", b"<service>", b"</service>", b"<serviceType>", b"urn:schemas-upnp-org:service:WANIPConnection:1", b"<controlURL>", b"http://999.1.1.1", b"%s%n", b"A" * 700, b"\r\n\r\n", b"Content-Length: -5\r\n", b"\0"]
rs = []; ts = [threading.Thread(target=lambda s: rs.append(router(junk=lambda q=random.Random(s): b"HTTP/1.1 200 OK\r\n" * (q.random() < .7) + b"".join(q.choice(W) for _ in range(q.randrange(12))) + q.randbytes(q.randrange(300)))), args=(i,)) for i in range(40)]
[t.start() for t in ts]; [t.join() for t in ts]; b = [x for x in rs if x[0] != 0]; print("ok  " if not b and len(rs) == 40 else "BAD ", "40 routers that answer rubbish", b[:2]); sys.exit(bad + bool(b))
