#pragma once
#include <stdint.h>
#ifdef __vita__
#define FH_N 4
#define FH_S 4
#define FH_K 3.0f
#else
#define FH_N 8
#define FH_S 8
#define FH_K 5.0f
#endif
uint32_t font_hi(const uint32_t *px, const uint32_t *pal, int w, int h); /* is this the letters' texture (pal: px is one byte a texel)? Its version, or 0 */
#ifdef __vita__
uint32_t *font_make(const uint32_t *px, const uint32_t *pal);            /* its first 144 rows, FH_S times as fine; free() it */
#else
uint32_t font_version(const uint32_t *px, const uint32_t *pal, int stride);
uint32_t *font_make(const uint32_t *px, const uint32_t *pal, int height, int stride);
#endif
