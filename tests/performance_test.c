#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#define PERF_TEST
#include "../runtime/performance.inc"

int main(void) {
    PerfHistory p = {0};
    uint64_t t = 1;
    perf_sample(&p, t, 0, 0);
    assert(!perf_rates(&p).ms);
    for (int i = 0; i < 99; ++i) perf_sample(&p, t += 10000000, 0, 0);
    assert(perf_rates(&p).ms == 10 && !perf_low(&p));
    perf_sample(&p, t += 50000000, 0, 0);
    assert(perf_recent(&p, 0) == 50 && perf_recent(&p, 1) == 10);
    assert(perf_low(&p) == 20);
    for (int i = 0; i < PERF_N; ++i) perf_sample(&p, t += 12500000, 0, 0);
    assert(p.count == PERF_N && perf_low(&p) == 80 && perf_rates(&p).ms == 12.5);
    perf_sample(&p, t += 3000000000ull, 0, 0);
    assert(!p.count && !perf_low(&p));
    perf_sample(&p, t += 10000000, 0, 0);
    assert(p.count == 1 && perf_rates(&p).ms == 10);
    perf_sample(&p, t, 0, 0);
    assert(!p.count);
    /* 100 presentations, 50 engine frames and 25 simulation calls.
       Exercise wraparound and a second with no simulation activity. */
    perf_sample(&p, t += 3000000000ull, UINT32_MAX, 0);
    for (unsigned i = 1; i <= 100; ++i)
        perf_sample(&p, t += 10000000, UINT32_MAX + i / 4, i / 2);
    PerfRates rate = perf_rates(&p);
    assert(rate.ms == 10 && rate.frames == 50 && rate.steps == 25);
    for (unsigned i = 1; i <= 100; ++i)
        perf_sample(&p, t += 10000000, 24, 50 + i);
    rate = perf_rates(&p);
    assert(rate.frames == 100 && rate.steps == 0);
    return 0;
}
