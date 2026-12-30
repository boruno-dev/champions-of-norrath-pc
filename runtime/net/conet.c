/* See conet.h. Packets: "CNR1", a type, then:
     QUERY / INFO            who is there (the answer is never longer than the question, so nobody can use a console to flood somebody else)
     HELLO / COOKIE          the host keeps nothing about an address until it has answered from there
     AUTH1 / AUTH2 / AUTH3   CPace: both prove that they know the password, and get keys. Somebody who listens or plays man in the middle learns nothing to
                             try passwords on; each guess costs one connection, and those are rationed
     DATA                    ChaCha20-Poly1305 with a counter: forged, changed and repeated packets are dropped before anything looks at them
   The list server sees names, difficulties, levels and addresses; what it relays is DATA it cannot read. */
#include "conet.h"
#include "monocypher.h"
#include <string.h>
enum { QUERY = 1, INFO, HELLO, COOKIE, AUTH1, AUTH2, AUTH3, REFUSE, DATA, PUNCH, M_REG = 20, M_COOKIE, M_REGOK, M_LIST, M_LISTR, M_PUNCH, M_PUNCHREQ, M_BYE, M_RELAYC, M_RELAYH, M_RELAYD };
enum { I_PING = 1, I_PONG, I_LOBBY, I_HERO, I_GAME, I_LEAVE, I_CHAT, I_CHATACK, I_VOICE };
#define HDR 5
#define INFOLEN 58
static void w16(uint8_t *b, uint32_t v) { b[0] = v; b[1] = v >> 8; }
static void w32(uint8_t *b, uint32_t v) { w16(b, v); w16(b + 2, v >> 16); }
static void w64(uint8_t *b, uint64_t v) { w32(b, (uint32_t)v); w32(b + 4, (uint32_t)(v >> 32)); }
static uint32_t r16(const uint8_t *b) { return b[0] | b[1] << 8; }
static uint32_t r32(const uint8_t *b) { return r16(b) | r16(b + 2) << 16; }
static uint64_t r64(const uint8_t *b) { return r32(b) | (uint64_t)r32(b + 4) << 32; }
static int head(uint8_t *b, int t) { memcpy(b, "CNR1", 4); b[4] = t; return HDR; }
/* text from outside: ends, no control characters, no broken UTF-8 (what is not plain ASCII becomes '?': the game's font has nothing else; { | } ~ are its button pictures) */
static void clean(char *d, const uint8_t *s, int max) {
    int k = 0; for (int i = 0; i < max && s[i]; i++) { if ((s[i] & 0xc0) == 0x80) continue; d[k++] = s[i] < 32 || s[i] == 127 ? ' ' : s[i] < '{' ? (char)s[i] : '?'; }
    d[k] = 0;
}
static void put(char *d, const char *s, int size) { int i = 0; for (; s && s[i] && i < size - 1; i++) d[i] = s[i]; for (; i < size; i++) d[i] = 0; }

/* ---- out: straight, or through the relay */
static void out(Cn *c, const CnAddr *a, const uint8_t *b, int n) {
    if (!a->via) { if (a->ip && a->port) c->send(c->u, a->ip, a->port, b, n); return; }
    uint8_t w[1600]; int k; if (!c->mhave || !c->mip || n > (int)sizeof w - 64) return;
    if (c->mode == CN_HOST) { k = head(w, M_RELAYH); memcpy(w + k, c->mcookie, 16); w32(w + k + 16, a->rid); k += 20; }
    else { k = head(w, M_RELAYC); memcpy(w + k, c->mcookie, 16); memcpy(w + k + 16, c->jsid, 16); k += 32; }
    memcpy(w + k, b, n); c->send(c->u, c->mip, c->mport, w, k + n);
}
static void sealed(Cn *c, CnConn *k, const uint8_t *m, int n) {
    uint8_t b[1600], nonce[24] = {0}; if (n < 1 || n > 1500) return;
    head(b, DATA); w32(b + 5, k->id); w64(b + 9, ++k->tx); w64(nonce, k->tx);
    crypto_aead_lock(b + 17, b + 17 + n, k->ktx, nonce, b, 17, m, n); out(c, &k->a, b, 17 + n + 16);
}
static int opened(CnConn *k, const uint8_t *b, int n, uint8_t *m) {       /* length of the message, or -1 */
    uint8_t nonce[24] = {0}; uint64_t s = r64(b + 9); n -= 33; if (n < 1 || n > 1500) return -1;
    if (!s || (s <= k->rx && (k->rx - s >= 64 || k->win >> (k->rx - s) & 1))) return -2;
    w64(nonce, s); if (crypto_aead_unlock(m, b + 17 + n, k->krx, nonce, b, 17, b + 17, n)) return -1;
    if (s > k->rx) { uint64_t d = s - k->rx; k->win = d >= 64 ? 0 : k->win << d; k->win |= 1; k->rx = s; } else k->win |= 1ull << (k->rx - s);
    return n;
}
/* ---- keys */
static void point(uint8_t g[32], const char *pw, const uint8_t *sid, const uint8_t *crand) {
    crypto_blake2b_ctx h; uint8_t t[32], l = (uint8_t)strlen(pw); crypto_blake2b_init(&h, 32); crypto_blake2b_update(&h, (const uint8_t *)"CNR1 generator", 14);
    crypto_blake2b_update(&h, &l, 1); crypto_blake2b_update(&h, (const uint8_t *)pw, l); crypto_blake2b_update(&h, sid, 16); crypto_blake2b_update(&h, crand, 16);
    crypto_blake2b_final(&h, t); crypto_elligator_map(g, t); crypto_wipe(t, 32);
}
static int keys(const uint8_t x[32], const uint8_t their[32], const uint8_t *sid, const uint8_t *crand, const uint8_t *hrand, const uint8_t *ya, const uint8_t *yb, uint8_t k[4][32]) {
    uint8_t s[32], o[64], z = 0; crypto_x25519(s, x, their); for (int i = 0; i < 32; i++) z |= s[i]; if (!z) return -1;      /* a point of small order */
    crypto_blake2b_ctx h; uint8_t v[4]; w32(v, CN_BUILD); crypto_blake2b_init(&h, 64); crypto_blake2b_update(&h, (const uint8_t *)"CNR1 session", 12);
    crypto_blake2b_update(&h, sid, 16); crypto_blake2b_update(&h, crand, 16); crypto_blake2b_update(&h, hrand, 16); crypto_blake2b_update(&h, v, 4);
    crypto_blake2b_update(&h, ya, 32); crypto_blake2b_update(&h, yb, 32); crypto_blake2b_update(&h, s, 32); crypto_blake2b_final(&h, o);
    for (uint8_t i = 0; i < 4; i++) crypto_blake2b_keyed(k[i], 32, o, 64, &i, 1);     /* 0: to the host, 1: from the host, 2: the host's proof, 3: the client's proof */
    crypto_wipe(s, 32); crypto_wipe(o, 64); return 0;
}
static void cookie(Cn *c, uint8_t o[16], uint32_t ip, uint16_t port, uint32_t rid, const uint8_t *crand, uint32_t age) {
    uint8_t m[30]; w32(m, ip); w16(m + 4, port); w32(m + 6, rid); memcpy(m + 10, crand, 16); w32(m + 26, (uint32_t)(c->now / 20000) - age); crypto_blake2b_keyed(o, 16, c->secret, 32, m, 30);
}
/* tries are rationed: for each address, and for all together (a session with a password: one more every 3 s after the first 20) */
static int allowed(Cn *c, uint32_t ip) {
    int e = 0; for (int i = 0; i < 16; i++) { if (c->lim[i].ip == ip) { e = i; goto f; } if (c->lim[i].t < c->lim[e].t) e = i; }
    c->lim[e].ip = ip; c->lim[e].tok = 6;  c->lim[e].t = c->now;
f:  c->lim[e].tok += (c->now - c->lim[e].t) / 10000.f; if (c->lim[e].tok > 6) c->lim[e].tok = 6; c->lim[e].t = c->now;
    c->gtok += (c->now - c->gt) / (c->pw[0] ? 3000.f : 500.f); if (c->gtok > 20) c->gtok = 20; c->gt = c->now;
    if (c->lim[e].tok < 1 || c->gtok < 1) { c->st_limited++; return 0; }
    c->lim[e].tok -= 1; c->gtok -= 1; return 1;
}
static void refund(Cn *c, uint32_t ip) { for (int i = 0; i < 16; i++) if (c->lim[i].ip == ip) c->lim[i].tok += 1; c->gtok += 1; }
/* ---- INFO */
static int info_w(uint8_t *b, const CnInfo *i) {
    memcpy(b, i->sid, 16); w32(b + 16, i->build); memcpy(b + 20, i->name, CN_NAME); b[52] = i->diff; b[53] = i->level; b[54] = i->players; b[55] = i->max; b[56] = i->locked; b[57] = i->started; return INFOLEN;
}
static void info_r(CnInfo *i, const uint8_t *b) {
    char t[CN_NAME + 1]; memcpy(i->sid, b, 16); i->build = r32(b + 16); clean(t, b + 20, CN_NAME - 1); put(i->name, t, CN_NAME);
    i->diff = b[52]; i->level = b[53] > 99 ? 99 : b[53]; i->players = b[54] > 4 ? 4 : b[54]; i->max = b[55] > 4 ? 4 : b[55]; i->locked = !!b[56]; i->started = !!b[57];
}
static int players(Cn *c) { int n = 1; for (int i = 0; i < CN_MAXP - 1; i++) n += c->c[i].on; return n; }
static void info_me(Cn *c) { c->me.players = players(c); c->me.started = c->started; c->me.locked = c->pw[0] != 0; c->me.build = CN_BUILD; }

/* ---- lobby messages */
static void hero_w(uint8_t *b, const CnHero *h) { memset(b, 0, 25); put((char *)b, h->name, CN_HERO); b[20] = h->cls; b[21] = h->level; b[22] = h->ready; w16(b + 23, h->ping < 0 ? 0 : h->ping); }
static void hero_r(CnHero *h, const uint8_t *b) { char t[CN_HERO + 1]; clean(t, b, CN_HERO - 1); put(h->name, t, CN_HERO); h->cls = b[20]; h->level = b[21]; h->ready = !!b[22]; h->ping = r16(b + 23); }
static void lobby(Cn *c, int only) {                       /* the host's picture of the session, to one player or all */
    uint8_t m[4 + CN_NAME + 4 * 25];
    if (!c->started) {                                     /* from the start on the seats stay as they are, whoever leaves */
    c->my = 0; c->n = 1; c->roster[0] = c->hero; c->roster[0].ready = 1; c->roster[0].ping = 0;
    for (int i = 0; i < CN_MAXP - 1; i++) if (c->c[i].on) { c->roster[c->n] = c->c[i].h; c->roster[c->n++].ping = c->c[i].ping; }
    for (int i = c->n; i < CN_MAXP; i++) memset(&c->roster[i], 0, sizeof(CnHero));
    }
    for (int i = 0; i < CN_MAXP - 1; i++) { if (!c->c[i].on || (only >= 0 && i != only)) continue;
        m[0] = I_LOBBY; m[1] = i + 1; m[2] = c->n; m[3] = c->started; memcpy(m + 4, c->me.name, CN_NAME); for (int k = 0; k < 4; k++) hero_w(m + 4 + CN_NAME + 25 * k, &c->roster[k]);
        sealed(c, &c->c[i], m, sizeof m); }
}
static void hero_send(Cn *c) { uint8_t m[26]; m[0] = I_HERO; hero_w(m + 1, &c->hero); sealed(c, &c->c[0], m, sizeof m); }
static void pack(Cn *c) {                                  /* before the start: no holes between the players */
    if (c->started) return;
    int k = 0; for (int i = 0; i < CN_MAXP - 1; i++) if (c->c[i].on) { if (i != k) { c->c[k] = c->c[i]; memset(&c->c[i], 0, sizeof(CnConn)); } k++; }
}
static void chat_q(CnConn *k, int from, const char *t) { if (k->cq_n == 8) return; CnChat *q = &k->cq[k->cq_n++]; q->from = from; put(q->text, t, sizeof q->text); if (k->cq_n == 1) { k->cq_seq++; k->cq_t = 0; } }
static void chat_here(Cn *c, int from, const char *t) { CnChat *q = &c->chat[c->chw % 16]; q->from = from; put(q->text, t, sizeof q->text); c->chw++; if (c->chw - c->chr > 16) c->chr = c->chw - 16; }
static void chat_send(Cn *c, CnConn *k) {
    if (!k->cq_n || c->now - k->cq_t < 250) return;
    uint8_t m[4 + CN_TEXT]; int n = (int)strlen(k->cq[0].text); m[0] = I_CHAT; m[1] = k->cq[0].from; w16(m + 2, k->cq_seq); memcpy(m + 4, k->cq[0].text, n); sealed(c, k, m, 4 + n); k->cq_t = c->now;
}
static void drop(Cn *c, int i, int why) {
    uint8_t m[2] = {I_LEAVE, why}; if (why) { sealed(c, &c->c[i], m, 2); sealed(c, &c->c[i], m, 2); }
    crypto_wipe(&c->c[i], sizeof(CnConn)); pack(c); if (c->mode == CN_HOST) lobby(c, -1);
}
static void end(Cn *c, int err) { crypto_wipe(c->c, sizeof c->c); crypto_wipe(c->p, sizeof c->p); c->mode = CN_IDLE; c->err = err; c->n = 0; }
static void game_q(Cn *c, int src, const uint8_t *b, int n) {
    if (n < 1 || n > CN_GAMEMAX) return;
    if (c->gqw - c->gqr >= 96) { c->gqr++; c->st_gdrop++; }
    int i = c->gqw % 96; c->gq[i].src = src; c->gq[i].n = n; memcpy(c->gq[i].b, b, n); c->gqw++;
}
static void voice_q(Cn *c, int src, int seq, const uint8_t *b, int n) {
    if (n < 1 || n > CN_VOICE) return;
    if (c->vqw - c->vqr >= 32) c->vqr++;
    int i = c->vqw % 32; c->vq[i].src = src; c->vq[i].seq = seq; c->vq[i].n = n; memcpy(c->vq[i].b, b, n); c->vqw++;
}
static void message(Cn *c, int i, uint8_t *m, int n) {     /* from c->c[i], genuine */
    CnConn *k = &c->c[i]; int host = c->mode == CN_HOST, from = i + 1; char t[CN_TEXT + 1]; k->last = c->now;
    switch (m[0]) {
    case I_PING: if (n == 5) { m[0] = I_PONG; sealed(c, k, m, 5); } break;
    case I_PONG: if (n == 5) { uint32_t d = (uint32_t)c->now - r32(m + 1); if (d < 10000) k->ping = k->ping < 0 ? (int)d : (k->ping * 3 + (int)d + 2) / 4; } break;
    case I_HERO: if (host && n == 26) { CnHero h; hero_r(&h, m + 1); int ch = memcmp(&k->h.name, h.name, CN_HERO) || k->h.ready != h.ready; k->h = h; if (ch) lobby(c, -1); } break;
    case I_LOBBY: if (!host && n == 4 + CN_NAME + 100 && m[1] >= 1 && m[1] < CN_MAXP && m[2] >= 2 && m[2] <= CN_MAXP && m[1] < m[2]) {
            if (c->started) break;                         /* the seats are fixed from the start on */
            c->my = m[1]; c->n = m[2]; for (int j = 0; j < 4; j++) hero_r(&c->roster[j], m + 4 + CN_NAME + 25 * j); clean(c->sname, m + 4, CN_NAME - 1); c->started = m[3] != 0; if (c->mode == CN_JOINING) c->mode = CN_JOINED; }
        break;
    case I_GAME: if (n < 3 || n > CN_GAMEMAX + 2 || !c->started) break;
        if (!host) { if (m[1] < c->n && m[1] != c->my) game_q(c, m[1], m + 2, n - 2); }
        else if (m[1] == 0) game_q(c, from, m + 2, n - 2);
        else if (m[1] < CN_MAXP && m[1] != from && c->c[m[1] - 1].on) { int to = m[1] - 1; m[1] = from; sealed(c, &c->c[to], m, n); }
        break;
    case I_VOICE: if (n < 5 || n > CN_VOICE + 4) break;
        if (host) { m[1] = from; voice_q(c, from, r16(m + 2), m + 4, n - 4); for (int j = 0; j < CN_MAXP - 1; j++) if (j != i && c->c[j].on) sealed(c, &c->c[j], m, n); }
        else if (m[1] < CN_MAXP && m[1] != c->my) voice_q(c, m[1], r16(m + 2), m + 4, n - 4);
        break;
    case I_CHAT: if (n < 5 || n > CN_TEXT + 4) break; {
            uint16_t s = r16(m + 2); uint8_t a[3] = {I_CHATACK, m[2], m[3]};
            if (s == (uint16_t)(k->crx + 1)) { m[n] = 0; clean(t, m + 4, CN_TEXT); k->crx = s; int f = host ? from : m[1] % CN_MAXP; chat_here(c, f, t); if (host) for (int j = 0; j < CN_MAXP - 1; j++) if (j != i && c->c[j].on) chat_q(&c->c[j], f, t); }
            else if ((uint16_t)(k->crx - s) > 1000) break;
            sealed(c, k, a, 3); } break;
    case I_CHATACK: if (n == 3 && k->cq_n && r16(m + 1) == k->cq_seq) { k->cq_n--; memmove(k->cq, k->cq + 1, sizeof(CnChat) * k->cq_n); if (k->cq_n) { k->cq_seq++; k->cq_t = 0; } } break;
    case I_LEAVE: if (n != 2) break; if (host) drop(c, i, 0); else end(c, m[1] == CN_EKICKED ? CN_EKICKED : CN_ECLOSED); break;
    }
}
/* ---- in */
static CnSess *sess(Cn *c, const uint8_t *sid, int make) {
    CnSess *o = NULL; for (int i = 0; i < 32; i++) { if (c->s[i].used && !memcmp(c->s[i].i.sid, sid, 16)) return &c->s[i]; if (!o && !c->s[i].used) o = &c->s[i]; }
    if (!make || !o) return NULL;
    memset(o, 0, sizeof *o); o->used = 1; o->ping = -1; o->seen = c->now; return o;
}
static void refuse(Cn *c, const CnAddr *a, const uint8_t *crand, int why) { uint8_t b[HDR + 17]; int k = head(b, REFUSE); memcpy(b + k, crand, 16); b[k + 16] = why; out(c, a, b, sizeof b); }
static void auth3(Cn *c) { uint8_t b[HDR + 20]; head(b, AUTH3); w32(b + 5, c->c[0].id); memcpy(b + 9, c->c[0].ta, 16); out(c, &c->c[0].a, b, sizeof b); }
static void auth1(Cn *c) { uint8_t b[HDR + 91]; memset(b, 0, sizeof b); head(b, AUTH1); memcpy(b + 5, c->jcrand, 16); memcpy(b + 21, c->jcookie, 16); memcpy(b + 37, c->jya, 32); memcpy(b + 69, c->jsid, 16); w32(b + 85, CN_BUILD); out(c, &c->ja, b, sizeof b); }
static void query(Cn *c, const CnAddr *a, uint64_t nonce) { uint8_t q[HDR + 8 + INFOLEN] = {0}; head(q, QUERY); w64(q + 5, nonce); out(c, a, q, sizeof q); }
static int same(const CnAddr *a, const CnAddr *b) { return a->via == b->via && (a->via ? a->rid == b->rid : a->ip == b->ip && a->port == b->port); }

static void packet(Cn *c, const CnAddr *a, const uint8_t *b, int n, int bc_ok) {
    int t = b[4], host = c->mode == CN_HOST; uint32_t lip = a->via ? a->rid ^ 0xe0000000u : a->ip;     /* rationing goes by the relay's number for a relayed console */
    (void)bc_ok;
    if (t == QUERY && n >= HDR + 8 + INFOLEN && host && !c->started) { uint8_t o[HDR + 8 + INFOLEN]; int k = head(o, INFO); memcpy(o + k, b + 5, 8); info_me(c); info_w(o + k + 8, &c->me); out(c, a, o, sizeof o); return; }
    if (t == INFO && n == HDR + 8 + INFOLEN && c->browse) {
        uint64_t nn = r64(b + 5); CnInfo i; info_r(&i, b + 13); if (i.build != CN_BUILD || i.started) return;
        CnSess *s = sess(c, i.sid, 0); uint64_t at;
        if (nn == c->bnonce && c->bnonce) { at = c->bt; if (!s) s = sess(c, i.sid, 1); if (!s) return; s->lan = 1; } else { if (!s || nn != s->nonce || !nn) return; at = s->sent; }
        int d = (int)(c->now - at); if (s->have && !s->a.via && a->via) return;                          /* the straight way stays */
        s->ping = s->ping < 0 || s->a.via != a->via ? d : (s->ping * 2 + d + 1) / 3; s->i = i; s->a = *a; s->have = 1; s->asked = 0; s->seen = c->now; return; }
    if (t == PUNCH && n >= HDR + 8 + INFOLEN && c->browse && !a->via) {      /* a host's knock may come from another port than the list says (its router): ask there */
        for (int i = 0; i < 32; i++) { CnSess *s = &c->s[i]; if (s->used && s->mip == a->ip && s->mport != a->port && (!s->have || s->a.via)) { s->mport = a->port; if (s->nonce) query(c, a, s->nonce); return; } }
        return; }
    if (t == HELLO && n >= HDR + 59 && host) { uint8_t o[HDR + 53]; int k = head(o, COOKIE); memcpy(o + k, b + 5, 16); cookie(c, o + k + 16, a->ip, a->port, a->rid, b + 5, 0); memcpy(o + k + 32, c->me.sid, 16); w32(o + k + 48, CN_BUILD); o[k + 52] = c->pw[0] != 0; out(c, a, o, sizeof o); return; }
    if (t == AUTH1 && n == HDR + 91 && host) {
        uint8_t ck[16], ck2[16]; cookie(c, ck, a->ip, a->port, a->rid, b + 5, 0); cookie(c, ck2, a->ip, a->port, a->rid, b + 5, 1);
        if ((crypto_verify16(ck, b + 21) && crypto_verify16(ck2, b + 21)) || memcmp(b + 69, c->me.sid, 16)) { c->st_bad++; return; }
        if (r32(b + 85) != CN_BUILD) { refuse(c, a, b + 5, CN_EBUILD); return; }
        CnConn *p = NULL; for (int i = 0; i < 4; i++) { if (c->p[i].on && !memcmp(c->p[i].crand, b + 5, 16)) { out(c, a, c->p[i].a2, c->p[i].a2n); return; } if (!c->p[i].on) p = &c->p[i]; }
        for (int i = 0; i < CN_MAXP - 1; i++) if (c->c[i].on && !memcmp(c->c[i].crand, b + 5, 16)) return;
        if (c->started) { refuse(c, a, b + 5, CN_ESTARTED); return; }
        if (players(c) >= c->me.max) { refuse(c, a, b + 5, CN_EFULL); return; }
        if (!p || !allowed(c, lip)) { refuse(c, a, b + 5, CN_EBUSY); return; }
        uint8_t g[32], x[32], yb[32], hr[16], k[4][32]; memset(p, 0, sizeof *p);
        c->rnd(x, 32); c->rnd(hr, 16); point(g, c->pw, c->me.sid, b + 5); crypto_x25519(yb, x, g);
        if (keys(x, b + 37, c->me.sid, b + 5, hr, b + 37, yb, k)) { c->st_bad++; return; }
        p->on = 1; p->a = *a; p->born = c->now; memcpy(p->crand, b + 5, 16); do { c->rnd((uint8_t *)&p->id, 4); } while (!p->id);
        memcpy(p->krx, k[0], 32); memcpy(p->ktx, k[1], 32); memcpy(p->ta, k[3], 16);
        int q = head(p->a2, AUTH2); memcpy(p->a2 + q, b + 5, 16); memcpy(p->a2 + q + 16, hr, 16); w32(p->a2 + q + 32, p->id); memcpy(p->a2 + q + 36, yb, 32); memcpy(p->a2 + q + 68, k[2], 16); p->a2n = q + 84;
        out(c, a, p->a2, p->a2n); crypto_wipe(x, 32); crypto_wipe(k, sizeof k); crypto_wipe(g, 32); return; }
    if (t == AUTH3 && n == HDR + 20 && host) {
        for (int i = 0; i < 4; i++) if (c->p[i].on && c->p[i].id == r32(b + 5)) {
            if (crypto_verify16(c->p[i].ta, b + 9)) { c->st_bad++; crypto_wipe(&c->p[i], sizeof(CnConn)); return; }
            if (c->started || players(c) >= c->me.max) { refuse(c, a, c->p[i].crand, c->started ? CN_ESTARTED : CN_EFULL); crypto_wipe(&c->p[i], sizeof(CnConn)); return; }
            int j = 0; while (c->c[j].on) j++; c->c[j] = c->p[i]; crypto_wipe(&c->p[i], sizeof(CnConn)); c->c[j].last = c->now; c->c[j].ping = -1; c->c[j].a = *a; refund(c, lip); lobby(c, -1); return; }
        return; }
    if (t == COOKIE && n == HDR + 53 && c->mode == CN_JOINING && c->jst == 0 && same(a, &c->ja) && !memcmp(b + 5, c->jcrand, 16)) {
        if (r32(b + 53) != CN_BUILD) { end(c, CN_EBUILD); return; }
        uint8_t z = 0; for (int i = 0; i < 16; i++) z |= c->jsid[i]; if (z && memcmp(c->jsid, b + 37, 16)) return;     /* not the session of the list */
        memcpy(c->jcookie, b + 21, 16); memcpy(c->jsid, b + 37, 16); uint8_t g[32]; point(g, c->pw, c->jsid, c->jcrand); c->rnd(c->jx, 32); crypto_x25519(c->jya, c->jx, g); c->jst = 1; c->jt = c->now; auth1(c); return; }
    if (t == REFUSE && n == HDR + 17 && c->mode == CN_JOINING && c->jst == 1 && same(a, &c->ja) && !memcmp(b + 5, c->jcrand, 16)) { end(c, b[21] >= CN_EPASSWORD && b[21] <= CN_EBUSY ? b[21] : CN_EBUSY); return; }
    if (t == AUTH2 && n == HDR + 84 && c->mode == CN_JOINING && same(a, &c->ja) && !memcmp(b + 5, c->jcrand, 16)) {
        if (c->jst == 2) { auth3(c); return; } if (c->jst != 1) return;
        uint8_t k[4][32]; if (keys(c->jx, b + 41, c->jsid, c->jcrand, b + 21, c->jya, b + 41, k)) return;
        if (crypto_verify16(k[2], b + 73)) { crypto_wipe(k, sizeof k); end(c, CN_EPASSWORD); return; }
        CnConn *q = &c->c[0]; memset(q, 0, sizeof *q); q->on = 1; q->a = *a; q->id = r32(b + 37); memcpy(q->ktx, k[0], 32); memcpy(q->krx, k[1], 32); memcpy(q->ta, k[3], 16); q->last = c->now; q->ping = -1;
        crypto_wipe(k, sizeof k); crypto_wipe(c->jx, 32); c->jst = 2; c->jt = c->now; auth3(c); hero_send(c); return; }
    if (t == DATA && n >= 34) {
        uint32_t id = r32(b + 5); uint8_t m[1504];
        for (int i = 0; i < (host ? CN_MAXP - 1 : c->mode >= CN_JOINING); i++) if (c->c[i].on && c->c[i].id == id) {
            uint64_t was = c->c[i].rx; int l = opened(&c->c[i], b, n, m); if (l == -2) { c->st_old++; return; } if (l < 0) { c->st_bad++; return; }
            if (c->c[i].rx > was && !same(a, &c->c[i].a)) c->c[i].a = *a;          /* its router gave it another port: follow the newest genuine packet */
            message(c, i, m, l); return; }
        return; }
}
static void master(Cn *c, const uint8_t *b, int n) {
    int t = b[4];
    if (t == M_COOKIE && n == HDR + 17) { memcpy(c->mcookie, b + 6, 16); if (!c->mhave) { c->mt = 0; c->lt = 0; } c->mhave = 1; }
    else if (t == M_REGOK && n == HDR + 6) { c->mok = c->now; c->pubip = r32(b + 5); c->pubport = r16(b + 9); }
    else if (t == M_LISTR && n >= HDR + 7 && c->browse && r32(b + 5) == c->mnonce) {
        int k = b[11]; if (n != HDR + 7 + k * (6 + INFOLEN)) return;
        c->mok = c->now;
        for (int j = 0; j < k; j++) { const uint8_t *e = b + 12 + j * (6 + INFOLEN); CnInfo i; info_r(&i, e + 6); if (i.build != CN_BUILD || i.started) continue; CnSess *s = sess(c, i.sid, 1); if (!s) break; if (!s->have) { s->i = i; s->seen = c->now; } if (s->mip != r32(e) || s->lport != r16(e + 4)) { s->mip = r32(e); s->mport = s->lport = r16(e + 4); } } }
    else if (t == M_PUNCHREQ && n == HDR + 6 && c->mode == CN_HOST) { uint8_t o[HDR + 8 + INFOLEN] = {0}; head(o, PUNCH); uint32_t ip = r32(b + 5); if (ip && r16(b + 9)) for (int i = 0; i < 2; i++) c->send(c->u, ip, r16(b + 9), o, sizeof o); }
    else if (t == M_RELAYD && n >= HDR + 4 + HDR && n <= 1550 && !memcmp(b + 9, "CNR1", 4) && b[13] < M_REG) { CnAddr a = {0, 0, 1, r32(b + 5)}; packet(c, &a, b + 9, n - 9, 0); }
}
void cn_input(Cn *c, uint64_t now, uint32_t ip, uint16_t port, const uint8_t *b, int n) {
    c->now = now; if (n < HDR || n > 1600) return;
    if (c->sip && ip == c->sip && port == c->sport && n >= 20 && b[0] == 1 && b[1] == 1 && !memcmp(b + 8, c->stx, 12)) {      /* STUN: how the internet sees this console */
        for (int p = 20; p + 4 <= n;) { int t = b[p] << 8 | b[p + 1], l = b[p + 2] << 8 | b[p + 3]; if (p + 4 + l > n) break;
            if (t == 0x20 && l == 8 && b[p + 5] == 1) { c->pubport = (b[p + 6] << 8 | b[p + 7]) ^ 0x2112; c->pubip = ((uint32_t)b[p + 8] << 24 | b[p + 9] << 16 | b[p + 10] << 8 | b[p + 11]) ^ 0x2112a442u; c->sok = now; }
            p += 4 + ((l + 3) & ~3); }
        return; }
    if (memcmp(b, "CNR1", 4)) return;
    if (b[4] >= M_REG) { if (c->mip && ip == c->mip && port == c->mport) master(c, b, n); return; }
    CnAddr a = {ip, port, 0, 0}; packet(c, &a, b, n, 1);
}
/* ---- every ~20 ms */
void cn_tick(Cn *c, uint64_t now) {
    c->now = now; uint8_t b[512];
    if (c->browse) {
        if (now - c->bt >= 2000 || !c->bt) { c->bt = now; c->rnd((uint8_t *)&c->bnonce, 8); for (int i = 0; i < 4; i++) { CnAddr a = {c->bcast ? c->bcast : 0xffffffffu, (uint16_t)(CN_PORT + i), 0, 0}; query(c, &a, c->bnonce); } }
        if (c->mip && (now - c->lt >= 5000 || !c->lt)) { c->lt = now ? now : 1; c->rnd((uint8_t *)&c->mnonce, 4); memset(b, 0, sizeof b); int k = head(b, M_LIST); memcpy(b + k, c->mcookie, 16); w32(b + k + 16, c->mnonce); w32(b + k + 20, CN_BUILD); c->send(c->u, c->mip, c->mport, b, sizeof b); }
        for (int i = 0; i < 32; i++) { CnSess *s = &c->s[i]; if (!s->used) continue;
            if (now - s->seen > (s->have ? 9000 : 12000)) { memset(s, 0, sizeof *s); continue; }
            if (now - s->askt < 1500 && s->askt) continue;
            s->askt = now ? now : 1; c->rnd((uint8_t *)&s->nonce, 8); s->sent = now; memcpy(c->jsid, s->i.sid, 16);          /* (the relay goes by the session's number) */
            if (s->have) { query(c, &s->a, s->nonce); if (s->a.via && s->mip) { CnAddr a = {s->mip, s->mport, 0, 0}; query(c, &a, s->nonce); } }
            else if (s->mip) { CnAddr a = {s->mip, s->mport, 0, 0}; int k = head(b, M_PUNCH); memcpy(b + k, c->mcookie, 16); memcpy(b + k + 16, s->i.sid, 16); c->send(c->u, c->mip, c->mport, b, k + 32);
                query(c, &a, s->nonce); if (s->asked >= 2) { a.via = 1; query(c, &a, s->nonce); } if (s->asked < 200) s->asked++; } }
    }
    if (c->mode == CN_HOST) {
        for (int i = 0; i < 4; i++) if (c->p[i].on && now - c->p[i].born > 5000) crypto_wipe(&c->p[i], sizeof(CnConn));
        for (int i = CN_MAXP - 2; i >= 0; i--) { CnConn *k = &c->c[i]; if (!k->on) continue;
            if (now - k->last > (c->started ? 15000 : 8000)) { drop(c, i, c->started ? 0 : CN_ELOST); continue; }
            if (now - k->lastping >= 1000) { k->lastping = now; b[0] = I_PING; w32(b + 1, (uint32_t)now); sealed(c, k, b, 5); if (!c->started || now - c->jt0 < 20000) lobby(c, i); }      /* the first 20 s of a game too: the start must arrive */
            chat_send(c, k); }
        if (c->listed && c->mip && !c->started && (now - c->mt >= (c->mok && now - c->mok < 30000 ? 10000 : 3000) || !c->mt)) { c->mt = now ? now : 1; memset(b, 0, 128); int k = head(b, M_REG); memcpy(b + k, c->mcookie, 16); info_me(c); info_w(b + k + 16, &c->me); c->send(c->u, c->mip, c->mport, b, k + 16 + INFOLEN); }
        else if (c->listed && c->mip && c->started && now - c->mt >= 15000) { int relayed = 0; for (int i = 0; i < CN_MAXP - 1; i++) relayed |= c->c[i].on && c->c[i].a.via; c->mt = now; if (relayed) { int k = head(b, M_REG); memcpy(b + k, c->mcookie, 16); info_me(c); info_w(b + k + 16, &c->me); c->send(c->u, c->mip, c->mport, b, k + 16 + INFOLEN); } }
        if (c->sip && !c->started && c->listed && (now - c->st >= (c->sok ? 10000 : 3000) || !c->st)) { c->st = now ? now : 1; c->rnd(c->stx, 12); uint8_t q[20] = {0, 1, 0, 0, 0x21, 0x12, 0xa4, 0x42}; memcpy(q + 8, c->stx, 12); c->send(c->u, c->sip, c->sport, q, 20); }
    } else if (c->mode == CN_JOINING) {
        if (now - c->jt0 > (c->jst == 0 ? 10000 : 15000)) { end(c, CN_ENOANSWER); return; }
        if (now - c->jt >= 400) { c->jt = now;
            if (c->jst == 0) { uint8_t q[HDR + 59] = {0}; head(q, HELLO); memcpy(q + 5, c->jcrand, 16); out(c, &c->ja, q, sizeof q); } else if (c->jst == 1) auth1(c); else { auth3(c); hero_send(c); } }
    } else if (c->mode == CN_JOINED) { CnConn *k = &c->c[0];
        if (now - k->last > (c->started ? 15000 : 8000)) { end(c, CN_ELOST); return; }
        if (now - k->lastping >= 1000) { k->lastping = now; b[0] = I_PING; w32(b + 1, (uint32_t)now); sealed(c, k, b, 5); hero_send(c); }
        chat_send(c, k); }
}
/* ---- what the game asks for */
void cn_init(Cn *c, void *u, void (*send)(void *, uint32_t, uint16_t, const uint8_t *, int), void (*rnd)(uint8_t *, size_t)) { memset(c, 0, sizeof *c); c->u = u; c->send = send; c->rnd = rnd; rnd(c->secret, 32); }
static void fresh(Cn *c) { crypto_wipe(c->c, sizeof c->c); crypto_wipe(c->p, sizeof c->p); c->gqw = c->gqr = c->vqw = c->vqr = c->chw = c->chr = 0; c->started = 0; c->err = 0; c->my = 0; c->n = 0; c->hero.ready = 0; }
void cn_host(Cn *c, const char *name, const char *pw, int diff, int level, int max, int listed) {
    fresh(c); c->browse = 0; memset(&c->me, 0, sizeof c->me); c->rnd(c->me.sid, 16); put(c->me.name, name, CN_NAME); put(c->sname, name, CN_NAME); put(c->pw, pw, sizeof c->pw);
    c->me.diff = diff; c->me.level = level; c->me.max = max < 2 ? 2 : max > CN_MAXP ? CN_MAXP : max; c->listed = listed; c->mode = CN_HOST; c->gtok = 20; c->gt = c->now; memset(c->lim, 0, sizeof c->lim); c->mt = c->st = c->mok = c->sok = 0; c->pubip = 0; lobby(c, -1);
}
void cn_join(Cn *c, const CnAddr *a, const uint8_t *sid, const char *pw) {
    fresh(c); c->browse = 0; put(c->pw, pw, sizeof c->pw); c->ja = *a; if (sid) memcpy(c->jsid, sid, 16); else memset(c->jsid, 0, 16);
    c->rnd(c->jcrand, 16); c->jst = 0; c->jt0 = c->now; c->jt = 0; c->mode = CN_JOINING;
}
void cn_leave(Cn *c) {
    uint8_t m[2] = {I_LEAVE, CN_ECLOSED};
    if (c->mode == CN_HOST) { for (int i = 0; i < CN_MAXP - 1; i++) if (c->c[i].on) for (int k = 0; k < 3; k++) sealed(c, &c->c[i], m, 2);
        if (c->listed && c->mip) { uint8_t b[HDR + 32]; int k = head(b, M_BYE); memcpy(b + k, c->mcookie, 16); memcpy(b + k + 16, c->me.sid, 16); c->send(c->u, c->mip, c->mport, b, sizeof b); } }
    else if (c->mode != CN_IDLE && c->c[0].on) for (int k = 0; k < 3; k++) sealed(c, &c->c[0], m, 2);
    end(c, 0); c->started = 0; crypto_wipe(c->pw, sizeof c->pw);
}
int cn_start(Cn *c) {
    if (c->mode != CN_HOST || c->started || players(c) < 2) return 0;
    for (int i = 0; i < CN_MAXP - 1; i++) if (c->c[i].on && !c->c[i].h.ready) return 0;
    pack(c); lobby(c, -1); c->started = 1; c->jt0 = c->now; lobby(c, -1);
    if (c->listed && c->mip) { uint8_t b[HDR + 16 + INFOLEN]; int k = head(b, M_REG); memcpy(b + k, c->mcookie, 16); info_me(c); info_w(b + k + 16, &c->me); c->send(c->u, c->mip, c->mport, b, sizeof b); }   /* off the list */
    return 1;
}
void cn_kick(Cn *c, int idx) { if (c->mode == CN_HOST && idx >= 1 && idx < CN_MAXP && c->c[idx - 1].on) drop(c, idx - 1, CN_EKICKED); }
void cn_browse(Cn *c, int on) { if (on && !c->browse) { memset(c->s, 0, sizeof c->s); c->bt = c->lt = 0; } c->browse = on; }
void cn_game_send(Cn *c, int to, const uint8_t *b, int n) {
    uint8_t m[CN_GAMEMAX + 2]; if (n < 1 || n > CN_GAMEMAX || to < 0 || to >= CN_MAXP || to == c->my || !c->started) return;
    m[0] = I_GAME; memcpy(m + 2, b, n);
    if (c->mode == CN_HOST) { if (c->c[to - 1].on) { m[1] = 0; sealed(c, &c->c[to - 1], m, n + 2); } } else if (c->mode == CN_JOINED) { m[1] = to; sealed(c, &c->c[0], m, n + 2); }
}
int cn_game_recv(Cn *c, int *from, uint8_t *b, int max) {
    while (c->gqr != c->gqw) { int i = c->gqr++ % 96; if (c->gq[i].n > max) continue; memcpy(b, c->gq[i].b, c->gq[i].n); *from = c->gq[i].src; return c->gq[i].n; }
    return -1;
}
void cn_say(Cn *c, const char *text) {
    char t[CN_TEXT + 1]; uint8_t in[CN_TEXT + 1] = {0}; for (int i = 0; i < CN_TEXT && text[i]; i++) in[i] = text[i]; clean(t, in, CN_TEXT); if (!t[0]) return;
    if (c->mode == CN_HOST) { for (int i = 0; i < CN_MAXP - 1; i++) if (c->c[i].on) chat_q(&c->c[i], 0, t); } else if (c->mode == CN_JOINED) chat_q(&c->c[0], c->my, t); else return;
    chat_here(c, c->my, t);
}
int cn_heard(Cn *c, CnChat *o) { if (c->chr == c->chw) return 0; *o = c->chat[c->chr++ % 16]; return 1; }
void cn_voice(Cn *c, uint16_t seq, const uint8_t *b, int n) {
    uint8_t m[CN_VOICE + 4]; if (n < 1 || n > CN_VOICE) return;
    m[0] = I_VOICE; m[1] = c->my; w16(m + 2, seq); memcpy(m + 4, b, n);
    if (c->mode == CN_HOST) { for (int i = 0; i < CN_MAXP - 1; i++) if (c->c[i].on) sealed(c, &c->c[i], m, n + 4); } else if (c->mode == CN_JOINED) sealed(c, &c->c[0], m, n + 4);
}
int cn_voice_recv(Cn *c, int *from, uint16_t *seq, uint8_t *b, int max) {
    while (c->vqr != c->vqw) { int i = c->vqr++ % 32; if (c->vq[i].n > max) continue; memcpy(b, c->vq[i].b, c->vq[i].n); *from = c->vq[i].src; *seq = c->vq[i].seq; return c->vq[i].n; }
    return -1;
}
