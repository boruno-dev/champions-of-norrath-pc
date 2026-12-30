/* conet.c as a library for tests/net_test.py */
#include "../runtime/net/conet.h"
#include <stdlib.h>
#ifdef _WIN32
#define X __declspec(dllexport)
#else
#define X
#endif
X Cn *t_new(void (*send)(void *, uint32_t, uint16_t, const uint8_t *, int), void (*rnd)(uint8_t *, size_t), int id) { Cn *c = malloc(sizeof *c); cn_init(c, (void *)(intptr_t)id, send, rnd); return c; }
X void t_free(Cn *c) { free(c); }
X void t_in(Cn *c, uint64_t now, uint32_t ip, uint16_t port, const uint8_t *b, int n) { uint8_t *m = malloc(n ? n : 1); for (int i = 0; i < n; i++) m[i] = b[i]; cn_input(c, now, ip, port, m, n); free(m); }
X void t_tick(Cn *c, uint64_t now) { cn_tick(c, now); }
X void t_host(Cn *c, const char *n, const char *p, int d, int l, int m, int li) { cn_host(c, n, p, d, l, m, li); }
X void t_join(Cn *c, uint32_t ip, int port, const char *pw) { CnAddr a = {ip, port, 0, 0}; cn_join(c, &a, NULL, pw); }
X int t_join_s(Cn *c, int i, const char *pw) { if (!c->s[i].used || !c->s[i].have) return 0; CnSess s = c->s[i]; cn_join(c, &s.a, s.i.sid, pw); return 1; }
X int t_sess(Cn *c, int i, char *name, int *v) { CnSess *s = &c->s[i]; if (!s->used) return 0; for (int k = 0; k < CN_NAME; k++) name[k] = s->i.name[k]; v[0] = s->i.diff; v[1] = s->i.level; v[2] = s->i.players; v[3] = s->i.max; v[4] = s->i.locked; v[5] = s->ping; v[6] = s->have; v[7] = s->a.via; v[8] = s->lan; return 1; }
X int t_get(Cn *c, int w) { switch (w) { case 0: return c->mode; case 1: return c->err; case 2: return c->my; case 3: return c->n; case 4: return c->started; case 5: return c->st_bad; case 6: return c->st_old; case 7: return c->st_limited; case 8: return c->c[0].ping; case 9: return c->c[0].a.via; case 10: return (int)c->pubip; case 11: return c->pubport; case 12: return c->st_gdrop; case 13: return (c->mok != 0); } return -1; }
X void t_hero(Cn *c, const char *n, int cls, int lv, int rdy) { int i = 0; for (; n[i] && i < CN_HERO - 1; i++) c->hero.name[i] = n[i]; c->hero.name[i] = 0; c->hero.cls = cls; c->hero.level = lv; c->hero.ready = rdy; }
X void t_roster(Cn *c, int i, char *n, int *v) { for (int k = 0; k < CN_HERO; k++) n[k] = c->roster[i].name[k]; v[0] = c->roster[i].cls; v[1] = c->roster[i].level; v[2] = c->roster[i].ready; }
X void t_browse(Cn *c, int on) { cn_browse(c, on); }
X int t_start(Cn *c) { return cn_start(c); }
X void t_leave(Cn *c) { cn_leave(c); }
X void t_kick(Cn *c, int i) { cn_kick(c, i); }
X void t_say(Cn *c, const char *s) { cn_say(c, s); }
X int t_heard(Cn *c, char *o) { CnChat q; if (!cn_heard(c, &q)) return -1; for (int i = 0; i <= CN_TEXT; i++) o[i] = q.text[i]; return q.from; }
X void t_gs(Cn *c, int to, const uint8_t *b, int n) { cn_game_send(c, to, b, n); }
X int t_gr(Cn *c, int *f, uint8_t *b, int m) { return cn_game_recv(c, f, b, m); }
X void t_vs(Cn *c, int seq, const uint8_t *b, int n) { cn_voice(c, seq, b, n); }
X int t_vr(Cn *c, int *f, uint16_t *s, uint8_t *b, int m) { return cn_voice_recv(c, f, s, b, m); }
X void t_servers(Cn *c, uint32_t mip, int mport, uint32_t sip, int sport) { c->mip = mip; c->mport = mport; c->sip = sip; c->sport = sport; }
X int t_size(void) { return sizeof(Cn); }
X void t_connid(Cn *c, int i, uint32_t *id, uint64_t *tx) { *id = c->c[i].id; *tx = c->c[i].tx; }
