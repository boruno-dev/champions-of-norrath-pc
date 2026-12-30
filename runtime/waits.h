/* A wait that is going on: when it began (us | 1; 0: none), by thread: game, GS worker, DMA, render. The idle counters grow when a wait
   ends; with these the per-frame busy times ([frames], [gap]) give each frame its own part of a wait that spans two. */
#pragma once
#include <stdint.h>
extern volatile uint32_t wait_t0[4];
#define WAIT_IN(t, ns) (wait_t0[t] = (uint32_t)((ns) / 1000) | 1u)
#define WAIT_OUT(t) (wait_t0[t] = 0)
