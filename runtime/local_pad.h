/* Windows local play. Slot zero also accepts keyboard and mouse. */
#ifndef LOCAL_PAD_H
#define LOCAL_PAD_H
#include <stdint.h>
typedef struct {
    uint16_t buttons; /* active high */
    uint8_t sticks[4];
    int connected;
} LocalPad;
extern LocalPad local_pad[4];
void local_rumble(int slot, int small, int big);
int local_coop(void);
#endif
