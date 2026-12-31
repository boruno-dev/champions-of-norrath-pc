/* See plat.h. The Vita and Windows: the same code over a few names for the system's calls */
#ifndef CON_NONET
#include "plat.h"
#include "upnp.h"
#ifdef __vita__
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/rng.h>
#include <psp2/ime_dialog.h>
#include <psp2/common_dialog.h>
#elif defined _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <mstcpip.h>
#include <bcrypt.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#ifdef __APPLE__
#include <sys/random.h>
#endif
#endif
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef __vita__
#define F_SET "ux0:data/conr/online.txt"
typedef SceNetSockaddrIn SA;
#define CLOCK_MS() (sceKernelGetProcessTimeWide() / 1000)
#define SLEEP_US sceKernelDelayThread
#define RANDOM(b, k) (sceKernelGetRandomNumber(b, k) >= 0)
#define SOCK_CLOSE sceNetSocketClose
#define SA_IP(a) sceNetNtohl((a).sin_addr.s_addr)
#define SA_PORT(a) sceNetNtohs((a).sin_port)
static void addr(SA *a, uint32_t ip, uint16_t port) { memset(a, 0, sizeof *a); a->sin_len = sizeof *a; a->sin_family = SCE_NET_AF_INET; a->sin_port = sceNetHtons(port); a->sin_addr.s_addr = sceNetHtonl(ip); }
static int sock_new(void) { int s = sceNetSocket("con", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, 0), one = 1; if (s >= 0) { sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &one, sizeof one); sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_BROADCAST, &one, sizeof one); } return s; }
static int sock_bind(int s, SA *a) { return sceNetBind(s, (SceNetSockaddr *)a, sizeof *a) >= 0; }
static void sock_send(int s, SA *a, const uint8_t *b, int n) { sceNetSendto(s, b, n, 0, (SceNetSockaddr *)a, sizeof *a); }
static int sock_recv(int s, SA *a, uint8_t *b, int max) { unsigned l = sizeof *a; int r = sceNetRecvfrom(s, b, max, SCE_NET_MSG_DONTWAIT, (SceNetSockaddr *)a, &l); return r >= 0 ? r : r == (int)SCE_NET_ERROR_EAGAIN ? -1 : -2; }      /* -1 nothing there, -2 the socket is broken */
static int name_ip(const char *h, uint32_t *ip) { int r = sceNetResolverCreate("con", NULL, 0); if (r < 0) return -1; SceNetInAddr a; int e = sceNetResolverStartNtoa(r, h, &a, 2000000, 3, 0); sceNetResolverDestroy(r); if (e < 0) return -1; *ip = sceNetNtohl(a.s_addr); return 0; }
static int own_ip(uint32_t *ip, uint32_t *mk) {               /* 0: connected */
    int s = 0; uint16_t q; sceNetCtlInetGetState(&s); SceNetCtlInfo i;
    memset(&i, 0, sizeof i); if (sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &i) >= 0) np_addr(i.ip_address, ip, &q);
    memset(&i, 0, sizeof i); if (sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_NETMASK, &i) >= 0) np_addr(i.netmask, mk, &q);
    return s == SCE_NETCTL_STATE_CONNECTED && *ip ? 0 : -1;
}
static void net_start(void) { static uint8_t mem[256 * 1024] __attribute__((aligned(64))); SceNetInitParam p = {mem, sizeof mem, 0};
    int m = sceSysmoduleLoadModule(SCE_SYSMODULE_NET), a = sceNetInit(&p), b = sceNetCtlInit(); fprintf(stderr, "[net] module %x init %x ctl %x\n", m, a, b); }
#elif defined _WIN32
#define F_SET "online.txt"
typedef struct sockaddr_in SA;
#define CLOCK_MS() GetTickCount64()
#define SLEEP_US(us) Sleep((us) / 1000)
#define RANDOM(b, k) (BCryptGenRandom(NULL, b, k, BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0)
#define SOCK_CLOSE closesocket
#define SA_IP(a) ntohl((a).sin_addr.s_addr)
#define SA_PORT(a) ntohs((a).sin_port)
static void addr(SA *a, uint32_t ip, uint16_t port) { memset(a, 0, sizeof *a); a->sin_family = AF_INET; a->sin_port = htons(port); a->sin_addr.s_addr = htonl(ip); }
static int sock_new(void) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0); if (s == INVALID_SOCKET) return -1; u_long nb = 1; BOOL one = TRUE, no = FALSE; DWORD k;
    ioctlsocket(s, FIONBIO, &nb); setsockopt(s, SOL_SOCKET, SO_BROADCAST, (char *)&one, sizeof one); setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&one, sizeof one);
    WSAIoctl(s, SIO_UDP_CONNRESET, &no, sizeof no, NULL, 0, &k, NULL, NULL);      /* "nobody listens there" about one player is no fault of the socket */
    return (int)s;
}
static int sock_bind(int s, SA *a) { const char *e = getenv("CON_NETBIND"); uint32_t ip; uint16_t q; if (e && !np_addr(e, &ip, &q)) a->sin_addr.s_addr = htonl(ip);      /* CON_NETBIND=127.0.0.1: tests on one machine, no firewall question */
    return !bind(s, (struct sockaddr *)a, sizeof *a); }
static void sock_send(int s, SA *a, const uint8_t *b, int n) { sendto(s, (const char *)b, n, 0, (struct sockaddr *)a, sizeof *a); }
static int sock_recv(int s, SA *a, uint8_t *b, int max) { int l = sizeof *a, r = recvfrom(s, (char *)b, max, 0, (struct sockaddr *)a, &l), e; if (r >= 0) return r; e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAECONNRESET || e == WSAEMSGSIZE || e == WSAENETRESET ? -1 : -2; }
static int name_ip(const char *h, uint32_t *ip) { struct addrinfo w = {0}, *r = NULL; w.ai_family = AF_INET; w.ai_socktype = SOCK_DGRAM; if (getaddrinfo(h, NULL, &w, &r) || !r) return -1; *ip = ntohl(((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr); freeaddrinfo(r); return 0; }
static int own_ip(uint32_t *ip, uint32_t *mk) {               /* the network the way to the internet goes over; without one the first that is up */
    ULONG n = 64 * 1024; IP_ADAPTER_ADDRESSES *l = malloc(n), *a; int best = 0; if (!l) return -1;
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, l, &n)) { free(l); return -1; }
    ULONG metric = ~0u; for (a = l; a; a = a->Next) if (a->OperStatus == IfOperStatusUp && a->IfType != IF_TYPE_SOFTWARE_LOOPBACK && a->FirstUnicastAddress) { int g = a->FirstGatewayAddress ? 2 : 1;
        if (g < best || (g == best && a->Ipv4Metric >= metric)) continue; best = g; metric = a->Ipv4Metric;
        *ip = ntohl(((struct sockaddr_in *)a->FirstUnicastAddress->Address.lpSockaddr)->sin_addr.s_addr); int p = a->FirstUnicastAddress->OnLinkPrefixLength; *mk = p <= 0 || p > 32 ? 0xffffff00u : ~0u << (32 - p); }
    free(l); return best ? 0 : -1;
}
static void net_start(void) { WSADATA w; fprintf(stderr, "[net] winsock %d\n", WSAStartup(MAKEWORD(2, 2), &w)); }
#else
#define F_SET "online.txt"
typedef struct sockaddr_in SA;
static uint64_t CLOCK_MS(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
#define SLEEP_US(us) usleep(us)
#define RANDOM(b, k) (getentropy(b, k) == 0)
#define SOCK_CLOSE close
#define SA_IP(a) ntohl((a).sin_addr.s_addr)
#define SA_PORT(a) ntohs((a).sin_port)
static void addr(SA *a, uint32_t ip, uint16_t port) { memset(a, 0, sizeof *a); a->sin_family = AF_INET; a->sin_port = htons(port); a->sin_addr.s_addr = htonl(ip); }
static int sock_new(void) { int s = socket(AF_INET, SOCK_DGRAM, 0), one = 1; if (s < 0) return -1; fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); fcntl(s, F_SETFD, FD_CLOEXEC); setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof one); return s; }
static int sock_bind(int s, SA *a) { const char *e = getenv("CON_NETBIND"); uint32_t ip; uint16_t q; if (e && !np_addr(e, &ip, &q)) a->sin_addr.s_addr = htonl(ip); return !bind(s, (struct sockaddr *)a, sizeof *a); }
static void sock_send(int s, SA *a, const uint8_t *b, int n) { sendto(s, b, n, 0, (struct sockaddr *)a, sizeof *a); }
static int sock_recv(int s, SA *a, uint8_t *b, int max) { socklen_t l = sizeof *a; int r = (int)recvfrom(s, b, max, 0, (struct sockaddr *)a, &l); return r >= 0 ? r : errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNREFUSED ? -1 : -2; }
static int name_ip(const char *h, uint32_t *ip) { struct addrinfo w = {0}, *r = NULL; w.ai_family = AF_INET; w.ai_socktype = SOCK_DGRAM; if (getaddrinfo(h, NULL, &w, &r) || !r) return -1; *ip = ntohl(((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr); freeaddrinfo(r); return 0; }
static int own_ip(uint32_t *ip, uint32_t *mk) {               /* the network the way to the internet goes over (connect only asks the system for it: nothing is sent); without one the first that is up */
    uint32_t want = 0; int best = 0, s = socket(AF_INET, SOCK_DGRAM, 0); SA a; socklen_t l = sizeof a; struct ifaddrs *all = NULL;
    if (s >= 0) { addr(&a, 0x01010101u, 53); if (!connect(s, (struct sockaddr *)&a, sizeof a) && !getsockname(s, (struct sockaddr *)&a, &l)) want = SA_IP(a); close(s); }
    if (getifaddrs(&all)) return -1;
    for (struct ifaddrs *i = all; i; i = i->ifa_next) { if (!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        uint32_t x = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr); int g = x == want ? 2 : 1; if (g <= best) continue; best = g; *ip = x; *mk = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr); }
    freeifaddrs(all); return best ? 0 : -1;
}
static void net_start(void) {}
#endif
Cn *np; NpSet np_set; uint32_t np_ip; int np_port; volatile int np_inet, np_up, np_srv; uint32_t np_upip; int np_upport;
static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER; static int sk = -1; static volatile int run; static pthread_t th, wk; static uint32_t mask_bc;
void np_lock(void) { pthread_mutex_lock(&mx); }
void np_unlock(void) { pthread_mutex_unlock(&mx); }
static uint64_t now(void) { return CLOCK_MS() + 1; }
unsigned np_ms(void) { return (unsigned)now(); }
/* the machine's own random numbers; without them nothing online is started */
static int rnd_bad;
static void rnd(uint8_t *b, size_t n) { while (n) { unsigned k = n > 64 ? 64 : n; if (!RANDOM(b, k)) { rnd_bad = 1; memset(b, 0, k); } b += k; n -= k; } }
static void send_(void *u, uint32_t ip, uint16_t port, const uint8_t *b, int n) { (void)u; SA a; addr(&a, ip, port); if (sk >= 0) sock_send(sk, &a, b, n); }

/* ---- settings */
static void line(const char *l, const char *k, char *o, int max) { size_t n = strlen(k); if (strncmp(l, k, n) || l[n] != '=') return; l += n + 1; int i = 0; for (; *l >= 32 && i < max - 1; l++) o[i++] = *l; while (i && o[i - 1] == ' ') i--; o[i] = 0; }
static void load(void) {
    static int done; if (done) return;
    done = 1; memset(&np_set, 0, sizeof np_set); strcpy(np_set.stun, "stun.cloudflare.com:3478"); np_set.port = CN_PORT; np_set.upnp = 1;
    FILE *f = fopen(F_SET, "r"); char l[256], t[16]; if (!f) { np_save(); return; }
    while (fgets(l, sizeof l, f)) { line(l, "server", np_set.server, sizeof np_set.server); line(l, "stun", np_set.stun, sizeof np_set.stun); line(l, "name", np_set.name, sizeof np_set.name);
        t[0] = 0; line(l, "port", t, sizeof t); if (t[0]) np_set.port = atoi(t); t[0] = 0; line(l, "upnp", t, sizeof t); if (t[0]) np_set.upnp = atoi(t); t[0] = 0; line(l, "voice", t, sizeof t); if (t[0]) np_set.voice = (unsigned)atoi(t) % 3; }
    fclose(f); if (np_set.port < 1024 || np_set.port > 65000) np_set.port = CN_PORT;
}
void np_save(void) {
    FILE *f = fopen(F_SET, "w"); if (!f) return;
    fprintf(f, "# Online play. server: the list server (server/conr_server.py), name or address:port. Empty: no internet list; same network and joining by address still work.\n"
               "# stun: tells the console its own internet address. upnp=1: ask the router to open the port while an internet session is open. voice: 0 hold to talk, 1 always, 2 off.\n"
               "server=%s\nstun=%s\nport=%d\nupnp=%d\nvoice=%d\nname=%s\n", np_set.server, np_set.stun, np_set.port, np_set.upnp, np_set.voice, np_set.name);
    fclose(f);
}
int np_addr(const char *t, uint32_t *ip, uint16_t *port) {
    unsigned a, b, c, d, p = CN_PORT; int n = 0; while (*t == ' ') t++;
    if (sscanf(t, "%3u.%3u.%3u.%3u%n", &a, &b, &c, &d, &n) != 4 || a > 255 || b > 255 || c > 255 || d > 255 || !a) return -1;
    if (t[n] == ':' && (sscanf(t + n + 1, "%5u", &p) != 1 || !p || p > 65535)) return -1;
    *ip = a << 24 | b << 16 | c << 8 | d; *port = p; return 0;
}
/* ---- names and the router: slow things, on a thread of their own */
static int lookup(const char *t, uint32_t *ip, uint16_t *port, int defport) {
    if (!np_addr(t, ip, port)) { if (!strchr(t, ':')) *port = defport; return 0; }
    char h[96]; snprintf(h, sizeof h, "%s", t); char *c = strchr(h, ':'); *port = defport; if (c) { *c = 0; int p = atoi(c + 1); if (p < 1 || p > 65535) return -1; *port = p; }
    return name_ip(h, ip);
}
static volatile int gen;
static void *worker(void *x) {
    int my = (int)(intptr_t)x; UpnpGw g; int have = 0, open = 0; uint64_t t = 0, tl = 0; int sd = 0, st = 0; uint32_t ip; uint16_t port;
    while (run && gen == my) {
        if (!sd && np_set.server[0] && (!tl || now() - tl > 15000)) { tl = now(); int e = lookup(np_set.server, &ip, &port, 36110); np_srv = e ? -1 : 2; fprintf(stderr, "[net] list server: %s\n", e ? "name not found" : "known"); if (!e) { np_lock(); np->mip = ip; np->mport = port; np_unlock(); sd = 1; } }
        if (np_inet && !st && np_set.stun[0]) { st = 1; if (!lookup(np_set.stun, &ip, &port, 3478)) { np_lock(); np->sip = ip; np->sport = port; np_unlock(); } }
        if (np_inet && np_up >= 0 && (!open || now() - t > 1500000)) {
            if (!np_set.upnp || getenv("CON_NOUPNP")) np_up = -1;
            else { if (!have) have = !upnp_find(&g); int e = have ? upnp_open(&g, np_ip, np_port, open ? open : np_port, 3600) : -1; t = now();
                if (e > 0) { open = e; np_upport = e; np_upip = upnp_address(&g); np_up = np_upip ? 1 : -1; } else np_up = -1;
                fprintf(stderr, "[net] router: %s, port %d, %s\n", have ? "found" : "no answer to UPnP", e, np_up > 0 ? "open to the internet" : "not reachable from outside"); } }
        if (!np_inet && np_up) { if (open) upnp_close(&g, open); open = 0; np_up = 0; np_upip = 0; }
        SLEEP_US(100000);
    }
    if (open) upnp_close(&g, open);
    if (gen == my) { np_up = 0; np_upip = 0; }
    return NULL;
}
/* ---- the socket */
static int sock_open(void) {
    for (int i = 0; i < 4; i++) { int s = sock_new(); if (s < 0) return -1;
        SA a; addr(&a, 0, np_set.port + i); if (sock_bind(s, &a)) { sk = s; np_port = np_set.port + i; return 0; }
        SOCK_CLOSE(s); }
    return -1;
}
static void *looper(void *x) {
    (void)x; static uint8_t b[2048]; uint64_t t = 0; int bad = 0;
    while (run) {
        int k = 0; np_lock();
        for (; k < 64; k++) { SA a; int r = sock_recv(sk, &a, b, sizeof b); if (r < 0) { if (r < -1) bad++; break; }
            bad = 0; cn_input(np, now(), SA_IP(a), SA_PORT(a), b, r); }
        if (now() - t >= 20) { t = now(); cn_tick(np, t); }
        if (bad > 500) { fprintf(stderr, "[net] the socket went away (standby?), a new one\n"); SOCK_CLOSE(sk); sk = -1; bad = 0; sock_open(); }
        np_unlock();
        if (k < 64) SLEEP_US(4000);
    }
    return NULL;
}
static int thread(pthread_t *t, void *(*f)(void *), int stack, int arg) { pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, stack); int r = pthread_create(t, &a, f, (void *)(intptr_t)arg); pthread_attr_destroy(&a); return r; }
int np_open(void) {
    if (run) return 0;
    static int st; if (!st) { net_start(); st = 1; }
    load(); const char *bc = getenv("CON_NETBC"); uint32_t ip = 0, mk = 0xffffff00u; uint16_t q; int e = own_ip(&ip, &mk);
    fprintf(stderr, "[net] network %s, address %s\n", e ? "off" : "on", ip ? "known" : "none"); if (e && !bc) return 1;
    np_ip = ip; mask_bc = ip | ~mk; if (bc) np_addr(bc, &mask_bc, &q);
    if (!np) np = calloc(1, sizeof *np);
    if (!np || sock_open()) return 2;
    cn_init(np, NULL, send_, rnd); if (rnd_bad) { SOCK_CLOSE(sk); sk = -1; return 2; }
    np->bcast = mask_bc; np->myport = np_port; np->now = now(); np_inet = 0; np_up = 0; np_srv = np_set.server[0] ? 1 : 0; run = 1;
    if (thread(&th, looper, 96 * 1024, 0)) { run = 0; SOCK_CLOSE(sk); sk = -1; return 2; }
    if (thread(&wk, worker, 64 * 1024, ++gen)) wk = 0;
    fprintf(stderr, "[net] online, port %d\n", np_port); return 0;
}
void np_close(void) {
    if (!run) return;
    voice_run(0); np_lock(); cn_leave(np); np_unlock(); np_inet = 0; run = 0; pthread_join(th, NULL); if (wk) pthread_detach(wk); wk = 0;     /* the router may answer slowly: nobody waits for it */
    SOCK_CLOSE(sk); sk = -1; fprintf(stderr, "[net] offline\n");
}
#ifdef __vita__
/* ---- the keyboard (Windows: win_input.c). CON_IMETEST=<text>|<text>...: tests, the answers in turn */
volatile int ime_on; static SceWChar16 ime_t[64], ime_i[256], ime_o[256]; static const char *ime_test;
static void wide(SceWChar16 *o, const char *s, int max) { int i = 0; for (; s && s[i] && i < max - 1; i++) o[i] = (unsigned char)s[i]; o[i] = 0; }
int ime_open(const char *title, const char *text, int max, int number) {
    static int first = 1; if (first) { first = 0; ime_test = getenv("CON_IMETEST"); }
    if (ime_test && *ime_test) { ime_on = 2; return 0; }
    if (ime_on) return -1;
    SceImeDialogParam p; sceImeDialogParamInit(&p); wide(ime_t, title, 64); wide(ime_i, text, 256); memset(ime_o, 0, sizeof ime_o);
    p.supportedLanguages = 0; p.type = number ? SCE_IME_TYPE_EXTENDED_NUMBER : SCE_IME_TYPE_DEFAULT; p.title = ime_t; p.maxTextLength = max; p.initialText = ime_i; p.inputTextBuffer = ime_o;
    int r = sceImeDialogInit(&p); fprintf(stderr, "[net] keyboard: %x\n", r); if (r < 0) return -1;
    ime_on = 1; return 0;
}
int ime_poll(char *o, int size) {
    if (ime_on == 2) { int i = 0; while (*ime_test && *ime_test != '|') { if (i < size - 1) o[i++] = *ime_test; ime_test++; } o[i] = 0; if (*ime_test) ime_test++; ime_on = 0; return 1; }
    if (!ime_on) return -1;
    if (sceImeDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED) return 0;
    SceImeDialogResult r; memset(&r, 0, sizeof r); sceImeDialogGetResult(&r); sceImeDialogTerm(); ime_on = 0; if (r.button != SCE_IME_DIALOG_BUTTON_ENTER) return -1;
    int i = 0; for (; ime_o[i] && i < size - 1; i++) o[i] = ime_o[i] < 127 ? (char)ime_o[i] : '?';
    o[i] = 0; return 1;
}
#endif
#endif
