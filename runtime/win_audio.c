/* PC audio output for the SPU2 mixer: waveOut, 48 kHz stereo 16-bit, a few short buffers. */
#ifdef _WIN32                                    /* Linux and macOS: sdl_main.c */
#include <windows.h>
#include <mmsystem.h>
#include <stdint.h>
#include <string.h>

#define NB 6
#define FR 512
static HWAVEOUT wo;
static WAVEHDR hdr[NB];
static int16_t bufs[NB][FR * 2];
static HANDLE ev;
static int cur;

int plat_audio_open(int rate) {
    WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, (DWORD)rate, (DWORD)rate * 4, 4, 16, 0};
    ev = CreateEvent(0, FALSE, FALSE, 0);
    if (waveOutOpen(&wo, WAVE_MAPPER, &f, (DWORD_PTR)ev, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) return 0;
    for (int i = 0; i < NB; i++) {
        hdr[i].lpData = (LPSTR)bufs[i]; hdr[i].dwBufferLength = FR * 4;
        waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]);
        hdr[i].dwFlags |= WHDR_DONE;
    }
    return 1;
}

void plat_audio_write(const int16_t *s, int frames) {
    while (frames > 0) {
        WAVEHDR *h = &hdr[cur];
        while (!(h->dwFlags & WHDR_DONE)) WaitForSingleObject(ev, 50);
        int n = frames > FR ? FR : frames;
        memcpy(bufs[cur], s, n * 4);
        h->dwBufferLength = n * 4;
        h->dwFlags &= ~WHDR_DONE;
        waveOutWrite(wo, h, sizeof *h);
        cur = (cur + 1) % NB;
        s += n * 2; frames -= n;
    }
}
#endif
