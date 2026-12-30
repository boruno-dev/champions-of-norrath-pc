/* runtime/net/upnp.c against a pretend router (tests/upnp_test.py) on this PC */
#include "../runtime/net/upnp.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <winsock2.h>
#define NET_START() do { WSADATA w; WSAStartup(0x202, &w); } while (0)
#else
#define NET_START() ((void)0)
#endif
extern uint32_t upnp_ssdp_ip; extern int upnp_ssdp_port;
int main(int n, char **v) { (void)n; NET_START(); upnp_ssdp_ip = 0x7f000001; upnp_ssdp_port = atoi(v[1]); UpnpGw g; int f = upnp_find(&g); printf("find %d", f); if (!f) { printf(" %s %s", g.path, g.svc); int e = upnp_open(&g, 0xc0a8010a, 36100, 36100, 3600); printf(" open %d ip %08x", e, upnp_address(&g)); if (e > 0) upnp_close(&g, e); } printf("\n"); return 0; }
