// Windows has no Metal. This lets visuals.metal fail cleanly with NoStage instead of trapping on
// Objective-C runtime calls: no device is found, so Stage.open stops before asking for a pool.
#include <stdint.h>
#include <windows.h>

void *MTLCreateSystemDefaultDevice(void) { return NULL; }

// visuals calls this to rest between pictures; a short sleep is enough.
int usleep(unsigned int microseconds) {
    DWORD ms = (DWORD)((microseconds + 999u) / 1000u);
    if (ms) Sleep(ms);
    return 0;
}
