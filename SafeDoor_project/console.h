#ifndef SAFEDOOR_CONSOLE_H
#define SAFEDOOR_CONSOLE_H
/* Console output levels.
 *   ./safedoor                     -> only what the user needs (상태 변화, 감지, 알림, 오류)
 *   SAFEDOOR_VERBOSE=1 ./safedoor  -> also developer messages (process PIDs, threads, calibration ...)
 */
#include <stdio.h>
#include <stdlib.h>

static inline int console_verbose(void)
{
    static int value = -1;
    if (value < 0) {
        const char *v = getenv("SAFEDOOR_VERBOSE");
        value = (v && *v && *v != '0') ? 1 : 0;
    }
    return value;
}

#define VLOG(...) do { if (console_verbose()) { printf(__VA_ARGS__); fflush(stdout); } } while (0)

#endif
