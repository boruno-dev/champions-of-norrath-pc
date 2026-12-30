/* Native replacements for library functions that depend on the PS2 BIOS kernel (see tools/hle.txt). */
#include <stdio.h>
#include "ee.h"

/* libkernel: finds the BIOS syscall table by scanning kernel memory, to patch old BIOS bugs.
 * There is no BIOS kernel here, so there is nothing to find or patch. */
void hle_InitSystemCallTableAddress(R5900 *c) { (void)c; }
