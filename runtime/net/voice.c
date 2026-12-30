/* Voice between the players of a session: the Vita's microphone at 16 kHz. The microphone is only opened when it may be needed (key held, or "always on") */
#ifndef CON_NONET
#include "plat.h"
#include "adpcm.h"
#ifdef __vita__
#include <psp2/audioin.h>
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#define DELAY sceKernelDelayThread
#define MIC_OPEN() sceAudioInOpenPort(SCE_AUDIO_IN_PORT_TYPE_VOICE, 256, 16000, SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO)
#define MIC_CLOSE sceAudioInReleasePort
#define MIC_READ sceAudioInInput
#define SPK_OPEN() sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_VOICE, 256, 16000, SCE_AUDIO_OUT_MODE_MONO)
#define SPK_CLOSE sceAudioOutReleasePort
#define SPK_WRITE sceAudioOutOutput
#elif defined _WIN32
#include <windows.h>
#include <mmsystem.h>
#define DELAY(us) Sleep((us) / 1000)
/* 256 samples at a time, as the Vita's calls: eight buffers go round */
#define VB 8
static struct { HWAVEIN i; HWAVEOUT o; HANDLE ev; WAVEHDR h[VB]; int16_t b[VB][256]; int at; } W[2];
static const WAVEFORMATEX wf = {WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0};
static void wprep(int k) { memset(W[k].h, 0, sizeof W[k].h); W[k].at = 0; if (!W[k].ev) W[k].ev = CreateEvent(NULL, FALSE, FALSE, NULL); for (int i = 0; i < VB; i++) { W[k].h[i].lpData = (char *)W[k].b[i]; W[k].h[i].dwBufferLength = 512; } }
static int MIC_OPEN(void) { wprep(0); if (waveInOpen(&W[0].i, WAVE_MAPPER, &wf, (DWORD_PTR)W[0].ev, 0, CALLBACK_EVENT)) return -1; for (int i = 0; i < VB; i++) { waveInPrepareHeader(W[0].i, &W[0].h[i], sizeof(WAVEHDR)); waveInAddBuffer(W[0].i, &W[0].h[i], sizeof(WAVEHDR)); } return waveInStart(W[0].i) ? -1 : 0; }
static void MIC_CLOSE(int p) { (void)p; waveInReset(W[0].i); for (int i = 0; i < VB; i++) waveInUnprepareHeader(W[0].i, &W[0].h[i], sizeof(WAVEHDR)); waveInClose(W[0].i); }
static int MIC_READ(int p, int16_t *s) { WAVEHDR *h = &W[0].h[W[0].at]; (void)p; for (int t = 0; !(h->dwFlags & WHDR_DONE); t++) { if (t > 20) return -1; WaitForSingleObject(W[0].ev, 25); }
    memcpy(s, h->lpData, 512); h->dwFlags &= ~WHDR_DONE; W[0].at = (W[0].at + 1) % VB; return waveInAddBuffer(W[0].i, h, sizeof *h) ? -1 : 0; }
static int SPK_OPEN(void) { wprep(1); if (waveOutOpen(&W[1].o, WAVE_MAPPER, &wf, (DWORD_PTR)W[1].ev, 0, CALLBACK_EVENT)) return -1; for (int i = 0; i < VB; i++) { waveOutPrepareHeader(W[1].o, &W[1].h[i], sizeof(WAVEHDR)); W[1].h[i].dwFlags |= WHDR_DONE; } return 0; }
static void SPK_CLOSE(int p) { (void)p; waveOutReset(W[1].o); for (int i = 0; i < VB; i++) waveOutUnprepareHeader(W[1].o, &W[1].h[i], sizeof(WAVEHDR)); waveOutClose(W[1].o); }
static void SPK_WRITE(int p, const int16_t *s) {              /* returns when no more than three are waiting: 48 ms */
    (void)p; WAVEHDR *h = &W[1].h[W[1].at], *q = &W[1].h[(W[1].at + VB - 3) % VB]; for (int t = 0; t < 40 && !(h->dwFlags & q->dwFlags & WHDR_DONE); t++) WaitForSingleObject(W[1].ev, 25);
    memcpy(h->lpData, s, 512); h->dwFlags &= ~WHDR_DONE; waveOutWrite(W[1].o, h, sizeof *h); W[1].at = (W[1].at + 1) % VB; }
#else
#include <SDL.h>
#define DELAY(us) SDL_Delay((us) / 1000)
static SDL_AudioDeviceID vd[2];                               /* microphone, speaker: 256 samples at a time, 16 kHz */
static int vopen(int mic) { SDL_AudioSpec w; SDL_memset(&w, 0, sizeof w); w.freq = 16000; w.format = AUDIO_S16SYS; w.channels = 1; w.samples = 256; vd[!mic] = SDL_OpenAudioDevice(NULL, mic, &w, NULL, 0); if (!vd[!mic]) return -1; SDL_PauseAudioDevice(vd[!mic], 0); return 0; }
static int MIC_OPEN(void) { return vopen(1); }
static int SPK_OPEN(void) { return vopen(0); }
static void MIC_CLOSE(int p) { (void)p; SDL_CloseAudioDevice(vd[0]); }
static void SPK_CLOSE(int p) { (void)p; SDL_CloseAudioDevice(vd[1]); }
static int MIC_READ(int p, int16_t *s) { (void)p; for (int t = 0; SDL_GetQueuedAudioSize(vd[0]) < 512; t++) { if (t > 100) return -1; SDL_Delay(5); } return SDL_DequeueAudio(vd[0], s, 512) == 512 ? 0 : -1; }
static void SPK_WRITE(int p, const int16_t *s) { (void)p; for (int t = 0; t < 200 && SDL_GetQueuedAudioSize(vd[1]) > 2 * 512; t++) SDL_Delay(5); SDL_QueueAudio(vd[1], s, 512); }      /* at most 48 ms wait */
#endif
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
volatile int voice_key, voice_sending; volatile unsigned voice_heard[CN_MAXP]; static volatile int run; static pthread_t t1, t2;
static void *mic(void *x) {
    (void)x; static int16_t s[AD_N]; int port = -1, st[2] = {0, 0}, hang = 0, fails = 0; uint16_t seq = 0; unsigned last = 0; uint8_t o[AD_LEN]; int tone = getenv("CON_VOICETEST") != NULL; double ph = 0;
    while (run) {
        int want = np_set.voice == V_ALWAYS || (np_set.voice == V_HOLD && voice_key); unsigned t = np_ms(); if (want) last = t;
        if (np_set.voice == V_OFF || (!want && t - last > 3000) || fails > 20) { if (port >= 0) { MIC_CLOSE(port); port = -1; } voice_sending = 0; DELAY(20000); if (np_set.voice == V_OFF) fails = 0; continue; }
        if (tone) { for (int k = 0; k < AD_N; k++) { ph += 440.0 / 16000; if (ph > 1) ph -= 1; s[k] = (int16_t)((ph < .5 ? ph : 1 - ph) * 24000 - 6000); } DELAY(32000); }
        else { if (port < 0) { port = MIC_OPEN(); fprintf(stderr, "[voice] microphone: %x\n", port); if (port < 0) { fails = 21; continue; } }
            if (MIC_READ(port, s) < 0 || MIC_READ(port, s + 256) < 0) { fails++; DELAY(10000); continue; } }
        fails = 0; int on = want;
        if (np_set.voice == V_ALWAYS) { int64_t e = 0; for (int k = 0; k < AD_N; k++) e += (int)s[k] * s[k]; int lim = 600; for (int i = 0; i < CN_MAXP; i++) if (t - voice_heard[i] < 300 && voice_heard[i]) lim = 2400;     /* others are talking out of the speaker: no echo */
            if (e / AD_N > (int64_t)lim * lim) hang = 15; else if (hang) hang--;
            on = hang > 0; }
        voice_sending = on; if (!on) { st[0] = st[1] = 0; continue; }
        ad_enc(st, s, o); np_lock(); cn_voice(np, ++seq, o, AD_LEN); np_unlock();
    }
    if (port >= 0) MIC_CLOSE(port);
    voice_sending = 0; return NULL;
}
static void *speaker(void *x) {
    (void)x; static AdBuf a[CN_MAXP]; static int16_t pcm[AD_N], o[256]; int port = -1, mix[256]; unsigned last = 0; uint8_t b[CN_VOICE]; memset(a, 0, sizeof a); unsigned got = 0, played = 0;
    while (run) {
        for (;;) { int f = 0, n; uint16_t q; np_lock(); n = cn_voice_recv(np, &f, &q, b, sizeof b); np_unlock(); if (n < 0) break; if (f < 0 || f >= CN_MAXP || ad_dec(b, n, pcm)) continue; ad_put(&a[f], q, pcm); voice_heard[f] = np_ms(); if (!(got++ % 100)) fprintf(stderr, "[voice] %u packets heard, %u pieces played\n", got, played); }
        memset(mix, 0, sizeof mix); int any = 0; for (int i = 0; i < CN_MAXP; i++) any |= ad_get(&a[i], mix, 256);
        if (any) last = np_ms();
        if (!any && (port < 0 || np_ms() - last > 2000)) { if (port >= 0) { SPK_CLOSE(port); port = -1; } DELAY(10000); continue; }
        if (port < 0) { port = SPK_OPEN(); fprintf(stderr, "[voice] speaker: %x\n", port); if (port < 0) { DELAY(500000); continue; } }
        for (int k = 0; k < 256; k++) { int v = mix[k]; o[k] = v > 32767 ? 32767 : v < -32768 ? -32768 : v; }
        SPK_WRITE(port, o); played += any;
    }
    if (port >= 0) SPK_CLOSE(port);
    return NULL;
}
void voice_run(int on) {
    if (on == run) return;
    if (on) { run = 1; voice_key = 0; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 32 * 1024); if (pthread_create(&t1, &a, mic, NULL)) t1 = 0; if (pthread_create(&t2, &a, speaker, NULL)) t2 = 0; pthread_attr_destroy(&a); }
    else { run = 0; if (t1) pthread_join(t1, NULL); if (t2) pthread_join(t2, NULL); t1 = t2 = 0; }
}
#endif
