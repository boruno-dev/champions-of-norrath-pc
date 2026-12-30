/* Sampling profiler for Windows: CON_PROF=<seconds to wait> samples every thread's instruction
   pointer about once a millisecond and writes prof.txt (address, count) at exit.
   Resolve with: python -I tools/profsym.py */
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <pthread.h>

#define HSIZE (1 << 20)
static uint64_t keys[HSIZE]; static uint32_t counts[HSIZE];
static unsigned long total, outside; static uint64_t img_base;

static void add(uint64_t a) {
    uint32_t h = (uint32_t)((a * 0x9E3779B97F4A7C15ull) >> 44) & (HSIZE - 1);
    while (keys[h] && keys[h] != a) h = (h + 1) & (HSIZE - 1);
    keys[h] = a; counts[h]++;
}

static void dump(void) {
    FILE *f = fopen("prof.txt", "w");
    if (!f) return;
    fprintf(f, "# total %lu outside-image %lu base %llx\n", total, outside, (unsigned long long)img_base);
    for (int i = 0; i < HSIZE; i++) if (keys[i]) fprintf(f, "%llx %u\n", (unsigned long long)keys[i], counts[i]);
    fclose(f);
}

static void *prof_thread(void *arg) {
    int wait = (int)(intptr_t)arg;
    Sleep(wait * 1000);
    HMODULE base = GetModuleHandle(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((uint8_t *)base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    img_base = (uint64_t)base;
    uint64_t lo = (uint64_t)base, hi = lo + nt->OptionalHeader.SizeOfImage;
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE th[256]; int nth = 0; DWORD last_scan = 0;
    timeBeginPeriod(1);
    atexit(dump);
    for (;;) {
        DWORD now = GetTickCount();
        if (!nth || now - last_scan > 1000) {
            for (int i = 0; i < nth; i++) CloseHandle(th[i]);
            nth = 0; last_scan = now;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te; te.dwSize = sizeof te;
            if (Thread32First(snap, &te)) do {
                if (te.th32OwnerProcessID == pid && te.th32ThreadID != me && nth < 256) {
                    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
                    if (h) th[nth++] = h;
                }
            } while (Thread32Next(snap, &te));
            CloseHandle(snap);
        }
        for (int i = 0; i < nth; i++) {
            if (SuspendThread(th[i]) == (DWORD)-1) continue;
            CONTEXT ctx; ctx.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(th[i], &ctx)) {
                uint64_t ip = ctx.Rip;
                if (ip >= lo && ip < hi) { add(ip); total++; } else outside++;
            }
            ResumeThread(th[i]);
        }
        Sleep(1);
    }
    return NULL;
}

void prof_start(void) {
    const char *e = getenv("CON_PROF");
    if (!e) return;
    pthread_t t; pthread_create(&t, 0, prof_thread, (void *)(intptr_t)atoi(e));
}
#else
void prof_start(void) {}
#endif
