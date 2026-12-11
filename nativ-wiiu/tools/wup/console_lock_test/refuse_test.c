/* refuse_test.c (2026-12-11): the game's own console lock (runtime/platform/wiiu/console_lock_wiiu.c, built in as is) run
 * with a made-up fingerprint: it should show the "made for another console" message and quit on HOME, never the line below */
#include <whb/log.h>
#include <whb/log_console.h>
#include <whb/proc.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
void plat_wiiu_console_lock(const char *expect);
int main(void) {
	WHBProcInit();
	plat_wiiu_console_lock("00000000000000000000000000000000000000000000000000000000000000ff");
	WHBLogConsoleInit();
	WHBLogPrint("The lock let a made-up fingerprint through: it is NOT working.");
	while (WHBProcIsRunning()) { WHBLogConsoleDraw(); OSSleepTicks(OSMillisecondsToTicks(16)); }
	WHBLogConsoleFree(); WHBProcShutdown(); return 0;
}
