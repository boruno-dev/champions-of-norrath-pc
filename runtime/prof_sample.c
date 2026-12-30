/* CON_SAMPLE=<delay s> (PC only): samples the GS worker thread's PC every ms and writes them to samples.bin at exit
   (offsets from the image base; map with tools/samples.py). Debug tool. */
#ifdef _WIN32
#include <windows.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
static HANDLE s_th; static uint32_t s_pc[1 << 22]; static volatile LONG s_n;
static void s_dump(void);
static DWORD WINAPI s_main(LPVOID p) {
    (void)p; uintptr_t base = (uintptr_t)GetModuleHandle(NULL);
    timeBeginPeriod(1);
    Sleep(1000 * atoi(getenv("CON_SAMPLE")));    /* seconds to wait before recording */
    for (;;) {
        Sleep(1);
        if (SuspendThread(s_th) == (DWORD)-1) continue;
        CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(s_th, &c) && s_n < (1 << 22)) s_pc[s_n++] = (uint32_t)(c.Rip - base);
        ResumeThread(s_th);
        if (!(s_n & 4095)) s_dump();             /* the process may be killed: keep the file current */
    }
    return 0;
}
static void s_dump(void) { FILE *f = fopen("samples.bin", "wb"); if (f) { fwrite(s_pc, 4, s_n, f); fclose(f); } }
void prof_sample_thread(pthread_t th) {
    if (!getenv("CON_SAMPLE")) return;
    DuplicateHandle(GetCurrentProcess(), pthread_gethandle(th), GetCurrentProcess(), &s_th, 0, FALSE, DUPLICATE_SAME_ACCESS);
    atexit(s_dump);
    CreateThread(NULL, 0, s_main, NULL, 0, NULL);
}
#endif
#ifdef _WIN32
void prof_sample_ee(void) { prof_sample_thread(pthread_self()); }   /* CON_SAMPLE_EE: the main EE thread instead */
#endif
