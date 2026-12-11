/* relaunch_test.c (2026-12-11): can one installed title hold two programs and switch between them? Built twice: WHICH=1 is
 * the title's main program (cos.xml's argstr), WHICH=2 the other one in code/. The first asks the system to start the title
 * again with argv[0] = "b.rpx" (SYSRelaunchTitle); if the second one comes up, a menu program can start either God of War
 * of the collection from one channel. It also tries to open another installed title's files (The Walking Dead's) by path,
 * the other way to share the collection's 8 GB. Each run appends what it saw to the card's nativ/relaunch_test.txt */
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <sysapp/launch.h>
#include <vpad/input.h>
#include <whb/log.h>
#include <whb/log_console.h>
#include <whb/proc.h>
#include <stdio.h>
#include <string.h>

#ifndef WHICH
#define WHICH 1
#endif

static void note(const char *line) {
	WHBLogPrint(line);
	FILE *f = fopen("fs:/vol/external01/nativ/relaunch_test.txt", "a");
	if (f) { fprintf(f, "%s\n", line); fclose(f); }
}

int main(int argc, char **argv) {
	WHBProcInit();
	WHBLogConsoleInit();
	char s[256];
	snprintf(s, sizeof s, "program %d started, argc %d, argv[0] %s", WHICH, argc, argc > 0 && argv[0] ? argv[0] : "(none)");
	note(s);
	for (int i = 1; i < argc && i < 4; i++) { snprintf(s, sizeof s, "  argv[%d] %s", i, argv[i] ? argv[i] : "(null)"); note(s); }
	static const char *const probes[] = {
		"fs:/vol/storage_usb01/usr/title/00050000/10545744/content/launch.txt",
		"fs:/vol/storage_mlc01/usr/title/00050000/10545744/content/launch.txt",
		"fs:/vol/content/launch.txt",
	};
	for (int i = 0; i < 3; i++) {
		FILE *f = fopen(probes[i], "r");
		snprintf(s, sizeof s, "open %s: %s", probes[i], f ? "YES" : "no"); note(s);
		if (f) fclose(f);
	}
	if (WHICH == 1) note("press A: start b.rpx (relaunch); HOME: quit");
	else note("this is the SECOND program (b.rpx). HOME: quit");
	int asked = 0;
	while (WHBProcIsRunning()) {
		VPADStatus v; VPADReadError e;
		if (VPADRead(VPAD_CHAN_0, &v, 1, &e) == 1 && e == VPAD_READ_SUCCESS && (v.trigger & VPAD_BUTTON_A) && WHICH == 1 && !asked) {
			asked = 1;
			note("relaunching with argv[0] = b.rpx");
			static char a0[] = "b.rpx";
			char *av[] = { a0, 0 };
			SYSRelaunchTitle(1, av);
		}
		WHBLogConsoleDraw();
		OSSleepTicks(OSMillisecondsToTicks(16));
	}
	WHBLogConsoleFree();
	WHBProcShutdown();
	return 0;
}
