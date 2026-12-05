/* Force-included into every runtime source on the Wii U (as win32_compat.h is on Windows): what devkitPPC's newlib
 * lacks or spells differently, so the POSIX call sites stay as they are. platform_wiiu.c defines these. */
#ifndef WIIU_COMPAT_H
#define WIIU_COMPAT_H
#include <time.h>
time_t timegm(struct tm *tm);   /* (newlib has no timegm: io.c's dates) */
#endif
