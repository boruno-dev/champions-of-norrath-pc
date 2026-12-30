#pragma once
#include <stdint.h>
#ifdef __vita__
#define FH_S 4
#define FH_K 3.0f
#else
#define FH_S 8
#define FH_K 5.0f
#endif
#define FH_N 4                 /* versions kept */
uint32_t font_hi(const uint32_t *px, const uint32_t *pal, int w, int h); /* is this the letters' texture (pal: px is one byte a texel)? Its version, or 0 */
uint32_t *font_make(const uint32_t *px, const uint32_t *pal);            /* its first 144 rows, FH_S times as fine; free() it */
