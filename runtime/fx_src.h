/* texture data on its way to PATH3 on the GS worker, read in place (24 Dec): its pieces one after the other. p: each one's data, at: its first
   quadword in the whole (at[n]: the end), st: what its contents are known by (a kept copy's version, else its pages' last write) */
#define FXS_N 256
typedef struct { uint32_t n; const uint32_t *p[FXS_N]; uint32_t at[FXS_N + 1], st[FXS_N]; } FxSrc;
