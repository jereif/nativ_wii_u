/* Every file call to the system on one thread of its own, off core 2 (2026-12-03). A console freeze captured over the
 * network log: core 2 stopped scheduling with Aroma's "ContentRedirection IO Thread 2" running on it while a file read of
 * the game was in flight (the graphics worker, pinned there, merely preempted); core 0 stopped 1.6 s later, as the log was
 * written to the card. Why the module hangs is not known; here no two file calls are ever in flight at once, and none is
 * issued from core 2. The C library's files (wut's devoptab) reach the card through coreinit's FSA calls: the link wraps
 * them (build.sh, -Wl,--wrap) and each is handed to the "nativ files" thread, the caller waiting. NATIV_FS_THREAD=0
 * (launch.txt / override.txt): the calls made directly, as before; NATIV_CORE_FS: its core (default 1) */
#include <coreinit/thread.h>
#include <coreinit/event.h>
#include <coreinit/messagequeue.h>
#include <coreinit/time.h>
#include <coreinit/core.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>

/* the wrapped calls take at most 8 arguments, all 32-bit (pointers, handles, enums): in r3..r10, forwarded as they are */
typedef int (*FsFn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
typedef struct { FsFn fn, direct; const char *name; uint32_t a[8]; int result; OSEvent done; } FsJob;

static OSThread fs_thread;
static uint8_t fs_stack[64 << 10] __attribute__((aligned(16)));
static OSMessageQueue fs_queue;
static OSMessage fs_slots[64];
static volatile int fs_on, fs_direct;
/* (the log over the network) the calls made so far, the one in progress and since when */
static volatile uint32_t fs_calls, fs_since;
static const char *volatile fs_name = "-";
static uint32_t now_ms(void) { return (uint32_t)(OSGetSystemTime() / OSMillisecondsToTicks(1)); }
uint32_t fsio_calls(void) { return fs_calls; }
const char *fsio_op(void) { return fs_name; }
uint32_t fsio_busy_ms(void) { const uint32_t t = fs_since; const int32_t d = t ? (int32_t)(now_ms() - t) : 0; return d > 0 ? (uint32_t)d : 0; }   /* (t has bit 0 set: it can be 1 ms ahead) */

static int fs_run(FsJob *j, FsFn fn) { return fn(j->a[0], j->a[1], j->a[2], j->a[3], j->a[4], j->a[5], j->a[6], j->a[7]); }
static int fs_main(int argc, void *argv) {
	(void)argc; (void)argv;
	fprintf(stderr, "wiiu: file calls on their own thread, core %u\n", (unsigned)OSGetCoreId());
	for (;;) {
		OSMessage m;
		OSReceiveMessage(&fs_queue, &m, OS_MESSAGE_FLAGS_BLOCKING);
		FsJob *j = (FsJob *)m.message;
		fs_name = j->name; fs_since = now_ms() | 1u;
		j->result = fs_run(j, fs_direct && j->direct ? j->direct : j->fn);
		fs_since = 0; fs_name = "-"; fs_calls++;
		OSSignalEvent(&j->done);   /* (the job is the caller's: not touched after this) */
	}
	return 0;
}
static int fs_call(FsJob *j) {
	if (!fs_on || OSGetCurrentThread() == &fs_thread) return fs_run(j, j->fn);   /* (the system's function: the direct requests share one buffer) */
	OSInitEvent(&j->done, FALSE, OS_EVENT_MODE_AUTO);
	OSMessage m; memset(&m, 0, sizeof m); m.message = j;
	OSSendMessage(&fs_queue, &m, OS_MESSAGE_FLAGS_BLOCKING);
	OSWaitEvent(&j->done);
	return j->result;
}

/* each wrapped call: the system's function, and ours that sends the request directly (fsa_direct_wiiu.c) for those the
 * module patches; the other three it leaves alone (ChangeMode: patched, but rare, kept as it was) */
#define FS_WRAP(call, direct_fn) \
	extern int __real_##call(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t); \
	int __wrap_##call(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g, uint32_t h) { \
		FsJob j; j.fn = __real_##call; j.direct = (FsFn)(direct_fn); j.name = #call; \
		j.a[0] = a; j.a[1] = b; j.a[2] = c; j.a[3] = d; j.a[4] = e; j.a[5] = f; j.a[6] = g; j.a[7] = h; \
		return fs_call(&j); \
	}
extern void fsad_ChangeDir(void);
FS_WRAP(FSAChangeDir, fsad_ChangeDir)
extern void fsad_CloseDir(void);
FS_WRAP(FSACloseDir, fsad_CloseDir)
extern void fsad_CloseFile(void);
FS_WRAP(FSACloseFile, fsad_CloseFile)
extern void fsad_FlushFile(void);
FS_WRAP(FSAFlushFile, fsad_FlushFile)
extern void fsad_GetStat(void);
FS_WRAP(FSAGetStat, fsad_GetStat)
extern void fsad_GetStatFile(void);
FS_WRAP(FSAGetStatFile, fsad_GetStatFile)
extern void fsad_MakeDir(void);
FS_WRAP(FSAMakeDir, fsad_MakeDir)
extern void fsad_OpenDir(void);
FS_WRAP(FSAOpenDir, fsad_OpenDir)
extern void fsad_OpenFileEx(void);
FS_WRAP(FSAOpenFileEx, fsad_OpenFileEx)
extern void fsad_ReadDir(void);
FS_WRAP(FSAReadDir, fsad_ReadDir)
extern void fsad_ReadFile(void);
FS_WRAP(FSAReadFile, fsad_ReadFile)
extern void fsad_Remove(void);
FS_WRAP(FSARemove, fsad_Remove)
extern void fsad_Rename(void);
FS_WRAP(FSARename, fsad_Rename)
extern void fsad_RewindDir(void);
FS_WRAP(FSARewindDir, fsad_RewindDir)
extern void fsad_SetPosFile(void);
FS_WRAP(FSASetPosFile, fsad_SetPosFile)
extern void fsad_TruncateFile(void);
FS_WRAP(FSATruncateFile, fsad_TruncateFile)
extern void fsad_WriteFile(void);
FS_WRAP(FSAWriteFile, fsad_WriteFile)
FS_WRAP(FSAChangeMode, 0)
FS_WRAP(FSAGetDeviceInfo, 0)
FS_WRAP(FSAGetFreeSpaceSize, 0)

/* ---- before the game: the direct requests tried on the card, through the C library as everything uses them (a file written,
 * read back from a position, measured, renamed, removed; a directory listed). Anything wrong: the system's functions are used
 * instead, and the log says which step */
static int fs_selftest(void) {
	static const char *const dir = "fs:/vol/external01/nativ/fs_test.dir";
	const char *a = "fs:/vol/external01/nativ/fs_test.dir/a.bin", *b = "fs:/vol/external01/nativ/fs_test.dir/b.bin";
	enum { N = 300000, AT = 123457 };
	uint8_t *w = (uint8_t *)malloc(N), *r = (uint8_t *)malloc(N);
	FILE *f = 0; DIR *d = 0; struct stat st; const char *step = "memory"; int ok = 0, found = 0;
	if (!w || !r) goto out;
	for (int i = 0; i < N; i++) w[i] = (uint8_t)(i * 31 + (i >> 9));
	remove(a); remove(b);
	step = "mkdir"; if (mkdir(dir, 0777) && errno != EEXIST) goto out;
	step = "create"; if (!(f = fopen(a, "wb"))) goto out;
	step = "write"; if (fwrite(w, 1, N, f) != N || fflush(f)) goto out;
	step = "close"; { const int e = fclose(f); f = 0; if (e) goto out; }
	step = "stat"; if (stat(a, &st) || st.st_size != N) goto out;
	step = "open"; if (!(f = fopen(a, "rb"))) goto out;
	step = "read"; if (fread(r, 1, N, f) != N || memcmp(r, w, N) || fread(r, 1, 1, f) != 0) goto out;
	step = "seek"; if (fseek(f, AT, SEEK_SET) || fread(r + 1, 1, 70001, f) != 70001 || memcmp(r + 1, w + AT, 70001)) goto out;
	step = "fstat"; if (fstat(fileno(f), &st) || st.st_size != N) goto out;
	fclose(f); f = 0;
	step = "rename"; if (rename(a, b) || !stat(a, &st) || errno != ENOENT) goto out;
	step = "list"; if (!(d = opendir(dir))) goto out;
	for (struct dirent *e; (e = readdir(d));) if (!strcmp(e->d_name, "b.bin")) found = 1;
	if (!found) goto out;
	step = "remove"; if (remove(b) || !stat(b, &st)) goto out;
	step = "missing file"; if ((f = fopen(a, "rb")) || errno != ENOENT) goto out;
	ok = 1;
out:
	if (!ok) fprintf(stderr, "wiiu: direct file requests failed their test at '%s' (errno %d)\n", step, errno);
	if (f) fclose(f);
	if (d) closedir(d);
	free(w); free(r);
	return ok;
}

void fsio_start(void) {   /* (after launch.txt and override.txt) */
	const char *e = getenv("NATIV_FS_THREAD");
	if (!e || strcmp(e, "1")) {   /* (off by default, 2026-12-03: it didn't stop the freeze, and every file call paid a thread switch) */ fprintf(stderr, "wiiu: file calls made directly (NATIV_FS_THREAD=0)\n"); return; }
	extern uint32_t wiiu_core_mask(const char *env, uint32_t def);
	OSInitMessageQueue(&fs_queue, fs_slots, 64);
	if (!OSCreateThread(&fs_thread, fs_main, 0, 0, fs_stack + sizeof fs_stack, sizeof fs_stack, 12, (OSThreadAttributes)(wiiu_core_mask("NATIV_CORE_FS", 2u) & 7u))) {
		fprintf(stderr, "wiiu: no thread for the file calls: made directly\n"); return;
	}
	OSSetThreadName(&fs_thread, "nativ files");
	OSResumeThread(&fs_thread);
	fs_on = 1;
	const char *d = getenv("NATIV_FS_DIRECT");
	if (!d || strcmp(d, "1")) { fprintf(stderr, "wiiu: file requests through the system's functions (NATIV_FS_DIRECT=1: sent directly)\n"); return; }   /* (off by default, 2026-12-03: the console run with it on slowed to 2-7 fps in gameplay) */
	fs_direct = 1;
	if (!fs_selftest()) fs_direct = 0;
	fprintf(stderr, fs_direct ? "wiiu: file requests sent to /dev/fsa directly (test passed)\n" : "wiiu: file requests through the system's functions\n");
}
