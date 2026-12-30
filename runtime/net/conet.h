/* Online play: sessions, passwords, encryption, the way to the other consoles. No sockets and no clock in here: the caller hands over what arrived
   (cn_input), calls cn_tick about every 20 ms and sends what cn->send is given. So the same code runs on the Vita and in tests/net_test.c.
   A star: up to three players connect to the host, the host passes packets on between them. */
#ifndef CONET_H
#define CONET_H
#include <stdint.h>
#include <stddef.h>
#define CN_PORT 36100              /* UDP, the next three when it is taken */
#define CN_BUILD 0x30120003u       /* consoles only play together when this is the same: change it with every build that computes the game differently */
#define CN_MAXP 4
#define CN_GAMEMAX 1400
#define CN_NAME 32
#define CN_HERO 20
#define CN_TEXT 120
#define CN_VOICE 600
typedef struct { uint32_t ip; uint16_t port; uint8_t via; uint32_t rid; } CnAddr;    /* ip: host order. via: through the list server's relay, rid its number for the other end */
typedef struct { uint8_t sid[16]; uint32_t build; char name[CN_NAME]; uint8_t diff, level, players, max, locked, started; } CnInfo;
typedef struct { CnInfo i; CnAddr a; int ping; uint8_t lan, used, asked, have; uint64_t seen, askt, sent; uint64_t nonce; uint32_t mip; uint16_t mport, lport; } CnSess;
typedef struct { char name[CN_HERO]; uint8_t cls, level, ready; int ping; } CnHero;
typedef struct { uint8_t from; char text[CN_TEXT + 1]; } CnChat;
enum { CN_IDLE, CN_HOST, CN_JOINING, CN_JOINED };
enum { CN_OK, CN_ENOANSWER, CN_EPASSWORD, CN_EFULL, CN_ESTARTED, CN_EBUILD, CN_EBUSY, CN_ELOST, CN_ECLOSED, CN_EKICKED };
typedef struct {
    uint8_t on, hs; CnAddr a; uint32_t id; uint8_t ktx[32], krx[32]; uint64_t tx, rx, win, last, lastping; int ping; CnHero h;
    uint8_t cq_n; uint16_t cq_seq, crx; uint64_t cq_t; CnChat cq[8];
    uint8_t crand[16], ta[16], a2[128]; uint8_t a2n; uint64_t born;
} CnConn;
typedef struct Cn {
    void *u; void (*send)(void *u, uint32_t ip, uint16_t port, const uint8_t *b, int n); void (*rnd)(uint8_t *b, size_t n);
    uint64_t now; int mode, err; uint8_t secret[32];
    CnInfo me; char pw[64]; CnHero hero;                   /* hosting; the own hero */
    CnConn c[CN_MAXP - 1], p[4];                           /* host: the players (index = i + 1), those still proving the password. A client uses c[0] */
    int my, n; uint8_t started; CnHero roster[CN_MAXP]; char sname[CN_NAME];
    CnAddr ja; uint8_t jcrand[16], jcookie[16], jya[32], jx[32], jsid[16]; int jst; uint64_t jt0, jt; uint32_t jseen; uint8_t jrelay;
    int browse; uint64_t bt, lt; uint64_t bnonce; CnSess s[32];
    uint32_t mip, sip; uint16_t mport, sport; uint8_t mcookie[16], mhave; uint64_t mt, mok, st, sok; uint32_t mnonce; uint8_t stx[12];   /* the list server; a STUN server */
    uint32_t pubip; uint16_t pubport; int listed;
    uint32_t bcast; uint16_t myport;
    struct { uint32_t ip; float tok; uint64_t t; } lim[16]; float gtok; uint64_t gt;
    struct { uint8_t src; uint16_t n; uint8_t b[CN_GAMEMAX]; } gq[96]; unsigned gqw, gqr;
    CnChat chat[16]; unsigned chw, chr;
    struct { uint8_t src; uint16_t seq, n; uint8_t b[CN_VOICE]; } vq[32]; unsigned vqw, vqr;
    unsigned st_bad, st_old, st_limited, st_gdrop;
} Cn;
void cn_init(Cn *c, void *u, void (*send)(void *, uint32_t, uint16_t, const uint8_t *, int), void (*rnd)(uint8_t *, size_t));
void cn_input(Cn *c, uint64_t now, uint32_t ip, uint16_t port, const uint8_t *b, int n);
void cn_tick(Cn *c, uint64_t now);
void cn_host(Cn *c, const char *name, const char *pw, int diff, int level, int max, int listed);
void cn_join(Cn *c, const CnAddr *a, const uint8_t *sid, const char *pw);       /* sid: the one of the list, or NULL (an address typed in) */
void cn_leave(Cn *c);
int  cn_start(Cn *c);                                      /* host: 1 when everybody is ready and the game starts */
void cn_kick(Cn *c, int idx);
void cn_browse(Cn *c, int on);
void cn_game_send(Cn *c, int to, const uint8_t *b, int n);
int  cn_game_recv(Cn *c, int *from, uint8_t *b, int max);  /* bytes, or -1 */
void cn_say(Cn *c, const char *text);
int  cn_heard(Cn *c, CnChat *o);
void cn_voice(Cn *c, uint16_t seq, const uint8_t *b, int n);
int  cn_voice_recv(Cn *c, int *from, uint16_t *seq, uint8_t *b, int max);
#endif
