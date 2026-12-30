/* Asks the home router to let one UDP port through to this console (UPnP IGD, what game consoles do), so a session can be joined by its address without
   anybody changing the router by hand. Only while an internet session is open; for an hour at a time, taken back at the end.
   Answers are taken only from a private address, and the router's description only from the address that answered. Blocking: run it on its own thread. */
#include "upnp.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#ifdef __vita__
#include <psp2/net/net.h>
#include <psp2/kernel/processmgr.h>
typedef SceNetSockaddrIn SA;
#define TCP() sceNetSocket("igd", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0)
#define UDP() sceNetSocket("ssdp", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, 0)
#define CLOSE sceNetSocketClose
#define SEND(s, b, n) sceNetSend(s, b, n, 0)
#define RECV(s, b, n) sceNetRecv(s, b, n, 0)
#define SENDTO(s, b, n, a) sceNetSendto(s, b, n, 0, (SceNetSockaddr *)(a), sizeof(SA))
static int RECVFROM(int s, void *b, int n, SA *a) { unsigned l = sizeof *a; return sceNetRecvfrom(s, b, n, 0, (SceNetSockaddr *)a, &l); }
#define CONNECT(s, a) sceNetConnect(s, (SceNetSockaddr *)(a), sizeof(SA))
static void tmo(int s, int ms) { int us = ms * 1000; sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVTIMEO, &us, 4); sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_SNDTIMEO, &us, 4); }
static void sa(SA *a, uint32_t ip, int port) { memset(a, 0, sizeof *a); a->sin_len = sizeof *a; a->sin_family = SCE_NET_AF_INET; a->sin_port = sceNetHtons(port); a->sin_addr.s_addr = sceNetHtonl(ip); }
#define SA_IP(a) sceNetNtohl((a)->sin_addr.s_addr)
static uint32_t ms(void) { return (uint32_t)(sceKernelGetProcessTimeWide() / 1000); }
#elif defined _WIN32
#include <winsock2.h>
#include <windows.h>
typedef struct sockaddr_in SA;
#define TCP() (int)socket(AF_INET, SOCK_STREAM, 0)
#define UDP() (int)socket(AF_INET, SOCK_DGRAM, 0)
#define CLOSE closesocket
#define SEND(s, b, n) send(s, (const char *)(b), n, 0)
#define RECV(s, b, n) recv(s, (char *)(b), n, 0)
#define SENDTO(s, b, n, a) sendto(s, (const char *)(b), n, 0, (struct sockaddr *)(a), sizeof(SA))
static int RECVFROM(int s, void *b, int n, SA *a) { int l = sizeof *a; return recvfrom(s, b, n, 0, (struct sockaddr *)a, &l); }
#define CONNECT(s, a) connect(s, (struct sockaddr *)(a), sizeof(SA))
static void tmo(int s, int m) { DWORD v = m; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&v, 4); setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&v, 4); }
static void sa(SA *a, uint32_t ip, int port) { memset(a, 0, sizeof *a); a->sin_family = AF_INET; a->sin_port = htons((u_short)port); a->sin_addr.s_addr = htonl(ip); }
#define SA_IP(a) ntohl((a)->sin_addr.s_addr)
static uint32_t ms(void) { return GetTickCount(); }
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <unistd.h>
#include <time.h>
typedef struct sockaddr_in SA;
#define TCP() socket(AF_INET, SOCK_STREAM, 0)
#define UDP() socket(AF_INET, SOCK_DGRAM, 0)
#define CLOSE close
#define SEND(s, b, n) send(s, b, n, 0)                         /* (SIGPIPE is ignored: sdl_main.c) */
#define RECV(s, b, n) recv(s, b, n, 0)
#define SENDTO(s, b, n, a) sendto(s, b, n, 0, (struct sockaddr *)(a), sizeof(SA))
static int RECVFROM(int s, void *b, int n, SA *a) { socklen_t l = sizeof *a; return (int)recvfrom(s, b, n, 0, (struct sockaddr *)a, &l); }
#define CONNECT(s, a) connect(s, (struct sockaddr *)(a), sizeof(SA))
static void tmo(int s, int m) { struct timeval v = {m / 1000, m % 1000 * 1000}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &v, sizeof v); setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &v, sizeof v); }
static void sa(SA *a, uint32_t ip, int port) { memset(a, 0, sizeof *a); a->sin_family = AF_INET; a->sin_port = htons((uint16_t)port); a->sin_addr.s_addr = htonl(ip); }
#define SA_IP(a) ntohl((a)->sin_addr.s_addr)
static uint32_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)((uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000); }
#endif
#define BIG 65536
uint32_t upnp_ssdp_ip = 0xeffffffau; int upnp_ssdp_port = 1900;    /* (tests: another place) */
static int private_ip(uint32_t a) { return a >> 24 == 10 || a >> 20 == 0xac1 || a >> 16 == 0xc0a8 || a >> 16 == 0xa9fe || a >> 24 == 127; }
/* http://a.b.c.d:port/path */
static int url(const char *u, uint32_t *ip, int *port, char *path, int max) {
    unsigned a, b, c, d; int n = 0; if (sscanf(u, "http://%3u.%3u.%3u.%3u%n", &a, &b, &c, &d, &n) != 4 || !n || a > 255 || b > 255 || c > 255 || d > 255) return -1;
    *ip = a << 24 | b << 16 | c << 8 | d; *port = 80; u += n; if (*u == ':') { *port = atoi(u + 1); u++; while (*u >= '0' && *u <= '9') u++; }
    if (*port < 1 || *port > 65535) return -1;
    int k = 0; if (*u != '/') path[k++] = '/'; for (; *u > 32 && *u < 127 && k < max - 1; u++) path[k++] = *u; path[k] = 0; return 0;
}
static int http(const UpnpGw *g, const char *path, const char *soap, const char *body, char *o, int max) {     /* the status, the answer in o */
    char h[1024]; int bl = body ? (int)strlen(body) : 0, n;
    if (body) n = snprintf(h, sizeof h, "POST %s HTTP/1.1\r\nHost: %u.%u.%u.%u:%d\r\nConnection: close\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nContent-Length: %d\r\nSOAPAction: \"%s#%s\"\r\n\r\n", path, g->ip >> 24, g->ip >> 16 & 255, g->ip >> 8 & 255, g->ip & 255, g->port, bl, g->svc, soap);
    else n = snprintf(h, sizeof h, "GET %s HTTP/1.1\r\nHost: %u.%u.%u.%u:%d\r\nConnection: close\r\n\r\n", path, g->ip >> 24, g->ip >> 16 & 255, g->ip >> 8 & 255, g->ip & 255, g->port);
    if (n < 0 || n >= (int)sizeof h) return -1;
    int s = TCP(); if (s < 0) return -1;
    SA a; sa(&a, g->ip, g->port); tmo(s, 3000); int k = 0, st = -1; uint32_t t0 = ms();
    if (CONNECT(s, &a) >= 0 && SEND(s, h, n) == n && (!bl || SEND(s, body, bl) == bl)) {
        while (k < max - 1 && ms() - t0 < 6000) { int r = RECV(s, o + k, max - 1 - k); if (r <= 0) break; k += r; o[k] = 0; char *e = strstr(o, "\r\n\r\n"), *l = strstr(o, "ontent-"); if (e && l && l < e && !strncmp(l + 7, "ength:", 6) && k >= (int)(e + 4 - o) + atoi(l + 13)) break; } }
    CLOSE(s); o[k] = 0; if (sscanf(o, "HTTP/1.%*d %d", &st) != 1) return -1;
    return st;
}
static int tag(const char *x, const char *end, const char *name, char *o, int max) {
    char t[48]; snprintf(t, sizeof t, "<%s>", name); const char *p = strstr(x, t); if (!p || (end && p >= end)) return -1;
    p += strlen(t); while (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t') p++;
    int k = 0; for (; *p > 32 && *p < 127 && *p != '<' && k < max - 1; p++) o[k++] = *p;
    o[k] = 0; return k ? 0 : -1;
}
static int describe(UpnpGw *g, const char *loc, uint32_t from, char *buf) {
    char path[256]; uint32_t ip; int port; if (url(loc, &ip, &port, path, sizeof path) || ip != from) return -1;
    g->ip = ip; g->port = port; if (http(g, path, NULL, NULL, buf, BIG) != 200) return -1;
    static const char *const want[2] = {"urn:schemas-upnp-org:service:WANIPConnection:", "urn:schemas-upnp-org:service:WANPPPConnection:"};
    for (int w = 0; w < 2; w++) for (const char *p = buf; (p = strstr(p, "<service>")); p += 9) {
        const char *e = strstr(p, "</service>"); char u[256]; if (!e || tag(p, e, "serviceType", g->svc, sizeof g->svc) || strncmp(g->svc, want[w], strlen(want[w])) || strpbrk(g->svc, "\"&'") || tag(p, e, "controlURL", u, sizeof u)) continue;
        if (!strncmp(u, "http://", 7)) { if (url(u, &ip, &port, g->path, sizeof g->path) || ip != from) continue; g->port = port; }
        else snprintf(g->path, sizeof g->path, "%s%s", u[0] == '/' ? "" : "/", u);
        return 0; }
    return -1;
}
int upnp_find(UpnpGw *g) {
    char *buf = malloc(BIG), m[256], r[1500]; int s = UDP(), ok = -1; if (!buf || s < 0) { free(buf); if (s >= 0) CLOSE(s); return -1; }
    static const char *const st[3] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1", "urn:schemas-upnp-org:service:WANIPConnection:1", "urn:schemas-upnp-org:device:InternetGatewayDevice:2"};
    SA a; sa(&a, upnp_ssdp_ip, upnp_ssdp_port); tmo(s, 500); uint32_t t0 = ms(); int sent = 0, tried = 0; uint32_t seen[6]; int ns = 0;
    while (ok && ms() - t0 < 3500 && tried < 6) {
        if (sent == 0 || (sent == 1 && ms() - t0 > 1000)) { sent++; for (int i = 0; i < 3; i++) { int n = snprintf(m, sizeof m, "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\nST: %s\r\n\r\n", st[i]); SENDTO(s, m, n, &a); } }
        SA f; int n = RECVFROM(s, r, sizeof r - 1, &f); if (n <= 0) continue;
        r[n] = 0; uint32_t ip = SA_IP(&f); if (!private_ip(ip) || !strstr(r, "200 OK")) continue;
        char *l = r; for (; *l; l++) if ((l == r || l[-1] == '\n') && (*l | 32) == 'l' && (l[1] | 32) == 'o' && (l[2] | 32) == 'c' && l[8] == ':') break;
        if (!*l) continue;
        int dup = 0; for (int i = 0; i < ns; i++) dup |= seen[i] == ip; if (dup) continue;
        for (l += 9; *l == ' '; l++) {} tried++; if (!describe(g, l, ip, buf)) ok = 0; else if (ns < 6) seen[ns++] = ip; }
    CLOSE(s); free(buf); return ok;
}
static int soap(const UpnpGw *g, const char *what, char *o, const char *args, ...) {
    char in[768], b[1536]; va_list v; va_start(v, args); vsnprintf(in, sizeof in, args, v); va_end(v);
    snprintf(b, sizeof b, "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"%s\">%s</u:%s></s:Body></s:Envelope>\r\n", what, g->svc, in, what);
    int st = http(g, g->path, what, b, o, 8192); char e[16]; if (st != 200 && st > 0 && !tag(o, NULL, "errorCode", e, sizeof e)) return atoi(e); return st;
}
int upnp_open(const UpnpGw *g, uint32_t me, int port, int ext, int lease) {      /* the outer port, or -1 */
    char *o = malloc(8192); if (!o) return -1; int r = -1;
    for (int i = 0; i < 8 && r < 0; i++) {
        int st = soap(g, "AddPortMapping", o, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>UDP</NewProtocol><NewInternalPort>%d</NewInternalPort><NewInternalClient>%u.%u.%u.%u</NewInternalClient><NewEnabled>1</NewEnabled><NewPortMappingDescription>Champions of Norrath</NewPortMappingDescription><NewLeaseDuration>%d</NewLeaseDuration>", ext, port, me >> 24, me >> 16 & 255, me >> 8 & 255, me & 255, lease);
        if (st == 200) r = ext; else if (st == 725 && lease) lease = 0; else if (st == 718) ext++; else break; }
    free(o); return r;
}
void upnp_close(const UpnpGw *g, int ext) { char *o = malloc(8192); if (o) soap(g, "DeletePortMapping", o, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>UDP</NewProtocol>", ext); free(o); }
uint32_t upnp_address(const UpnpGw *g) {                    /* the router's own address on the internet; 0: unknown, or itself behind another router */
    char *o = malloc(8192), t[32]; unsigned a, b, c, d; uint32_t r = 0; if (!o) return 0;
    if (soap(g, "GetExternalIPAddress", o, "%s", "") == 200 && !tag(o, NULL, "NewExternalIPAddress", t, sizeof t) && sscanf(t, "%3u.%3u.%3u.%3u", &a, &b, &c, &d) == 4 && a < 224 && b < 256 && c < 256 && d < 256) r = a << 24 | b << 16 | c << 8 | d;
    free(o); return private_ip(r) || r >> 22 == 0x191 ? 0 : r;      /* 100.64/10: the provider's own router in between */
}
