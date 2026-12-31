/* Online play on the Vita: the socket and its thread, addresses, settings, keyboard, voice (netvita.c) for the menus and the game's calls (hle_net.c) */
#ifndef NET_PLAT_H
#define NET_PLAT_H
#include "conet.h"
extern Cn *np;                                             /* use between np_lock and np_unlock */
void np_lock(void); void np_unlock(void);
int  np_open(void);                                        /* 0, or: 1 no network, 2 no socket */
void np_close(void);
typedef struct { char server[96], stun[96], name[CN_NAME]; int port, upnp, voice; } NpSet;     /* ux0:data/conr/online.txt */
extern NpSet np_set; void np_save(void);
extern uint32_t np_ip; extern int np_port;                 /* the own address on the same network */
extern volatile int np_inet;                               /* wanted: an open port in the router (hosting for the internet) */
extern volatile int np_up; extern uint32_t np_upip; extern int np_upport;      /* 0 asking, 1 open, -1 the router does not do it */
extern volatile int np_srv;                                /* the list server: 0 none set, 1 looking its name up, 2 known, -1 not found */
int  np_addr(const char *t, uint32_t *ip, uint16_t *port); /* "1.2.3.4:5" */
/* the Vita's keyboard */
int  ime_open(const char *title, const char *text, int max, int number);
int  ime_poll(char *o, int size);                          /* 0 open, 1 done, -1 given up */
extern volatile int ime_on;
/* voice */
enum { V_HOLD, V_ALWAYS, V_OFF };
void voice_run(int on); extern volatile int voice_key; extern volatile unsigned voice_heard[CN_MAXP];     /* voice_key: held to talk; voice_heard: ms when somebody last spoke */
extern volatile int voice_sending;
unsigned np_ms(void);
#endif
