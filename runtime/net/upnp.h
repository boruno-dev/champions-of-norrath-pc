#ifndef UPNP_H
#define UPNP_H
#include <stdint.h>
typedef struct { uint32_t ip; int port; char path[260], svc[96]; } UpnpGw;
int upnp_find(UpnpGw *g);
int upnp_open(const UpnpGw *g, uint32_t me, int port, int ext, int lease);
void upnp_close(const UpnpGw *g, int ext);
uint32_t upnp_address(const UpnpGw *g);
#endif
