/* platform.h on the Wii U (coreinit, through wut), and what an RPX lacks that the runtime and rt.h need:
 *  - thread-local storage: none in an RPX (elf2rpl refuses TPREL relocations). rt.h's thread variables (the exclusive
 *    monitor, TPIDRURO) live in a block per thread in OS_THREAD_SPECIFIC_0 (recomp_thread_vars); the runtime's own
 *    (rt_tls.h) in a table of slots per thread in OS_THREAD_SPECIFIC_1 (rt_tls_get). Slots 14-15 are wut's.
 *  - 64-bit compare-and-swap: none on the 750 (and no libatomic): rt.h's ldrexd/strexd under one lock
 *  - timegm (newlib), and stderr: written to OSReport, so the runtime's log lands in Cemu's log.txt (logflag bit 17)
 *    and on the console's debug output.
 * Memory is the default heap's (MEMAllocFromDefaultHeapEx), already zeroed by the caller's memset where it matters;
 * there is no page protection for a homebrew title, so plat_protect fails and guestwatch.c falls back as it does
 * when protection fails. */
#include "platform.h"
#include "rt.h"
#include <coreinit/memdefaultheap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <coreinit/debug.h>
#include <coreinit/mutex.h>
#include <sys/iosupport.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void *plat_reserve(size_t bytes) {
	if (bytes > 0xfffff000u) return 0;   /* (a 32-bit host: main.c asks for its window, not the PC's 4 GiB) */
	void *p = MEMAllocFromDefaultHeapEx((uint32_t)bytes, 0x1000);
	if (p) memset(p, 0, bytes);
	return p;
}
void plat_thread_name(char *buf, size_t n) {
	if (!n) return;
	const char *s = OSGetThreadName(OSGetCurrentThread());
	snprintf(buf, n, "%s", s ? s : "");
}
int plat_protect(void *p, size_t bytes, int writable) { (void)p; (void)bytes; (void)writable; return -1; }
size_t plat_page_size(void) { return 4096; }
void plat_add_fault_hook(PlatFaultHook hook) { (void)hook; }
static PlatCrashFn crash_fn;
void plat_set_crash_handler(PlatCrashFn fn) { crash_fn = fn; }   /* (coreinit's exception callbacks: later) */
void plat_backtrace(FILE *f) { (void)f; }

int plat_cpu_count(void) { return 3; }   /* Espresso: three cores, all the guest's (kernel.c spreads its threads over them) */
double plat_cpu_seconds(void) { return (double)OSTicksToMicroseconds(OSGetSystemTime()) / 1e6; }   /* (no per-process CPU time: wall time) */
uint64_t plat_now_us(void) {
	static int64_t t0;
	static uint32_t mul;
	if (!__atomic_load_n(&mul, __ATOMIC_ACQUIRE)) {
		const uint64_t hz = (uint64_t)OSTimerClockSpeed;
		const uint32_t m = hz ? (uint32_t)(((1ull << 32) * 1000000ull + hz / 2u) / hz) : 69099518u;
		t0 = OSGetSystemTime();
		__atomic_store_n(&mul, m, __ATOMIC_RELEASE);
	}
	const int64_t cur = OSGetSystemTime();
	const uint64_t dt = cur > t0 ? (uint64_t)(cur - t0) : 0ull;
	const uint64_t m = (uint64_t)mul;
	return (((dt >> 16) * m) + (((dt & 0xffffu) * m) >> 16)) >> 16;
}
uint64_t plat_timedwait_slack_us(void) { return 0; }
void plat_sleep_ns(uint64_t ns) { OSSleepTicks(OSNanosecondsToTicks(ns)); }
void plat_random(void *buf, size_t n) {
	static uint64_t s; if (!s) s = (uint64_t)OSGetTime() | 1;
	for (size_t i = 0; i < n; i++) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; ((uint8_t *)buf)[i] = (uint8_t)(s >> 24); }
}

/* ---- rt.h's thread variables */
RecompThreadVars *recomp_thread_vars(void) {
	RecompThreadVars *v = (RecompThreadVars *)OSGetThreadSpecific(OS_THREAD_SPECIFIC_0);
	if (__builtin_expect(!v, 0)) { v = (RecompThreadVars *)calloc(1, sizeof *v); OSSetThreadSpecific(OS_THREAD_SPECIFIC_0, v); }
	return v;
}

/* ---- the runtime's thread-local variables (rt_tls.h): a key per variable, handed out on first use */
#define RT_TLS_MAX 64
static int rt_tls_next;
void *rt_tls_get(int *key, unsigned size, const void *init) {
	int k = __atomic_load_n(key, __ATOMIC_ACQUIRE);
	if (__builtin_expect(k < 0, 0)) {
		static OSMutex m; static int m_init;
		if (!__atomic_load_n(&m_init, __ATOMIC_ACQUIRE)) { OSInitMutex(&m); __atomic_store_n(&m_init, 1, __ATOMIC_RELEASE); }   /* (the first use is on the main thread, before any other) */
		OSLockMutex(&m);
		if ((k = *key) < 0) { k = rt_tls_next++; if (k >= RT_TLS_MAX) { OSReport("rt_tls: more than %d thread-local variables\n", RT_TLS_MAX); abort(); } __atomic_store_n(key, k, __ATOMIC_RELEASE); }
		OSUnlockMutex(&m);
	}
	void **tab = (void **)OSGetThreadSpecific(OS_THREAD_SPECIFIC_1);
	if (__builtin_expect(!tab, 0)) { tab = (void **)calloc(RT_TLS_MAX, sizeof *tab); OSSetThreadSpecific(OS_THREAD_SPECIFIC_1, tab); }
	if (__builtin_expect(!tab[k], 0)) { tab[k] = malloc(size); memcpy(tab[k], init, size); }
	return tab[k];
}

/* ---- rt.h's 64-bit exclusives: under one lock (rare in the games' code) */
static OSMutex a64_lock; static int a64_init;
static void a64_take(void) {
	if (!__atomic_load_n(&a64_init, __ATOMIC_ACQUIRE)) { static int claiming; if (!__atomic_exchange_n(&claiming, 1, __ATOMIC_ACQ_REL)) { OSInitMutex(&a64_lock); __atomic_store_n(&a64_init, 1, __ATOMIC_RELEASE); } else while (!__atomic_load_n(&a64_init, __ATOMIC_ACQUIRE)) OSYieldThread(); }
	OSLockMutex(&a64_lock);
}
uint64_t recomp_atomic64_load(uint64_t *p) { a64_take(); uint64_t v = *p; OSUnlockMutex(&a64_lock); return v; }
int recomp_atomic64_cas(uint64_t *p, uint64_t expect, uint64_t v) {
	a64_take(); const int ok = *p == expect; if (ok) *p = v; OSUnlockMutex(&a64_lock); return ok;
}

/* ---- newlib's gaps */
time_t timegm(struct tm *tm) {   /* days from the civil date (Howard Hinnant's algorithm), UTC */
	int y = tm->tm_year + 1900, m = tm->tm_mon + 1; y -= m <= 2;
	const int era = (y >= 0 ? y : y - 399) / 400; const unsigned yoe = (unsigned)(y - era * 400);
	const unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)tm->tm_mday - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	const long long days = (long long)era * 146097 + (long long)doe - 719468;
	return (time_t)(days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec);
}

/* ---- stderr (and stdout) to OSReport, a line at a time -- and to a file on the SD card, which a console without a debugger
 * can show: NATIV_LOG (launch.txt; default fs:/vol/external01/nativ/log.txt, written anew each run; 0: none). The file's lines
 * gather in a buffer, written when it fills and at plat_wiiu_log_flush (gfx_gx2.c: every couple of seconds; stubs.c: when HOME
 * takes the console away, and at the end). A flush closes the file and opens it again to append: the SD card's directory has the
 * file's size only once it is closed -- flushed but never closed, the log of a console turned off by hand read empty */
static char log_path[256];
static OSMutex log_m; static int log_m_init;
/* (2026-12-01) the card is written outside log_m, by one flusher at a time (log_fm, tried: a second one skips): a printf never waits
 * for the SD card. Two freezes left the log cut off with no STALL report: a write to the card that never returned, with log_m held,
 * stopped every thread that prints -- the game's file opens among them. A full buffer drops lines (counted) instead of writing */
static OSMutex log_fm; static char log_out[256 << 10]; static volatile uint32_t log_dropped, log_write_since;
static FILE *log_f; static char log_buf[256 << 10]; static size_t log_n; static int log_state;   /* log_state: 0 not decided yet, 1 on, -1 off */
static char log_pre[16 << 10]; static size_t log_pre_n;   /* (what came before launch.txt said where the file goes) */
static void log_commit(void);
static void log_put(const char *s, size_t n) {   /* (log_m held) */
	if (log_state < 0) return;
	if (log_state == 0) { if (log_pre_n + n <= sizeof log_pre) { memcpy(log_pre + log_pre_n, s, n); log_pre_n += n; } return; }
	if (log_n + n > sizeof log_buf) { log_dropped++; return; }
	memcpy(log_buf + log_n, s, n); log_n += n;
}
static void log_commit(void) {   /* (log_m held) what was written, onto the card for good */
	if (!log_f) return;
	fclose(log_f);
	log_f = fopen(log_path, "a");
	if (log_f) setvbuf(log_f, NULL, _IOFBF, 32 << 10);
	else log_state = -1;
}
void plat_wiiu_log_flush(void) {
	if (!log_m_init || log_state <= 0) return;
	if (!OSTryLockMutex(&log_fm)) return;   /* (another flush under way -- or stuck on the card) */
	OSLockMutex(&log_m);
	size_t n = log_n; memcpy(log_out, log_buf, n); log_n = 0;
	const uint32_t dropped = log_dropped; log_dropped = 0;
	OSUnlockMutex(&log_m);
	if (log_f && (n || dropped)) {
		log_write_since = (uint32_t)(OSGetSystemTime() / OSMillisecondsToTicks(1)) | 1u;
		if (n) fwrite(log_out, 1, n, log_f);
		if (dropped) fprintf(log_f, "wiiu: (%u log lines dropped: the buffer was full)\n", dropped);
		log_commit();
		log_write_since = 0;
	}
	OSUnlockMutex(&log_fm);
}
/* (the stall watch) how long the flush in progress has been writing to the card, in ms; 0: none */
uint32_t plat_wiiu_log_stuck_ms(void) { const uint32_t t = log_write_since; return t ? (uint32_t)(OSGetSystemTime() / OSMillisecondsToTicks(1)) - t : 0; }
static void log_open(void) {   /* (after launch.txt) */
	const char *e = getenv("NATIV_LOG"); const char *path = e && *e ? e : "fs:/vol/external01/nativ/log.txt";
	OSLockMutex(&log_m);
	if (e && !strcmp(e, "0")) log_state = -1;
	else {
		snprintf(log_path, sizeof log_path, "%s", path);
		log_f = fopen(path, "w");
		log_state = log_f ? 1 : -1;
		if (log_f) { setvbuf(log_f, NULL, _IOFBF, 32 << 10); fwrite(log_pre, 1, log_pre_n, log_f); log_commit(); }   /* (the start on the card at once) */
	}
	log_pre_n = 0;
	OSUnlockMutex(&log_m);
	if (log_state > 0) fprintf(stderr, "wiiu: log in %s\n", path);
}
static ssize_t console_write(struct _reent *r, void *fd, const char *ptr, size_t len) {
	(void)r; (void)fd;
	static char line[512]; static size_t n;
	if (!log_m_init) { OSInitMutex(&log_m); OSInitMutex(&log_fm); log_m_init = 1; }
	OSLockMutex(&log_m);
	for (size_t i = 0; i < len; i++) {
		if (ptr[i] == '\n' || n == sizeof line - 1) {
			line[n] = 0; OSReport("%s\n", line);
			line[n++] = '\n'; log_put(line, n); { extern void udplog_put(const char *, size_t); udplog_put(line, n); }
			n = 0; if (ptr[i] == '\n') continue;
		}
		line[n++] = ptr[i];
	}
	OSUnlockMutex(&log_m);
	return (ssize_t)len;
}
static devoptab_t console_dot = { .name = "stdout", .write_r = console_write };
void plat_wiiu_console_init(void) { devoptab_list[STD_OUT] = &console_dot; devoptab_list[STD_ERR] = &console_dot; setvbuf(stderr, NULL, _IONBF, 0); }

/* ---- the start (main.c, first thing): the process loop, the log, and the command line and environment a PC run gets from
 * vitarecomp, here from the SD card: NATIV_WIIU_LAUNCH (default fs:/vol/external01/nativ/launch.txt), one item a line --
 * KEY=VALUE sets an environment variable (RECOMP_FS, RECOMP_MODULES, the pack's RUN_ENV...), anything else is the next
 * argument (the image, then module_start in hex). '#' starts a comment line. */
#include <whb/proc.h>
#ifndef NATIV_WIIU_LAUNCH
#define NATIV_WIIU_LAUNCH "fs:/vol/external01/nativ/launch.txt"
#endif
/* (2026-12-05) the game this RPX was built for (build.sh's wiiu_title.h, from the pack: nativ-wiiu/tools/wiiu_game.py): its own
 * nativ/<title>/launch.txt and nativ/<title>/override.txt, so one game's settings and test switches never reach another's */
#if defined(__has_include)
#if __has_include("wiiu_title.h")
#include "wiiu_title.h"
#endif
#endif
/* a card's override file: KEY=VALUE lines over what launch.txt set */
static void read_overrides(const char *path) {
	FILE *f = fopen(path, "r"); if (!f) return;
	char line[1024];
	while (fgets(line, sizeof line, f)) {
		size_t l = strlen(line); while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = 0;
		char *eq = strchr(line, '=');
		if (!l || line[0] == '#' || !eq || eq == line) continue;
		*eq = 0; setenv(line, eq + 1, 1); fprintf(stderr, "wiiu: override (%s) %s=%s\n", path, line, eq + 1);
	}
	fclose(f);
}
void plat_wiiu_startup(int *argc, char ***argv) {
	WHBProcInit();
	plat_wiiu_console_init();
#ifdef NATIV_CONSOLE_LOCK
	/* (2026-12-11) a converted game: only on the console whose otp.bin it was made with (console_lock_wiiu.c) */
	{ void plat_wiiu_console_lock(const char *expect); plat_wiiu_console_lock(NATIV_CONSOLE_LOCK); }
#endif
	static char *args[16]; int n = 0;
	args[n++] = "nativ";
	/* (2026-12-02) installed as a title (a WUP, on the console's drive): its launch.txt is in the title's own content folder; run from the
	 * Homebrew Launcher, /vol/content has none and the card's is used */
	FILE *f = fopen("fs:/vol/content/launch.txt", "r");
	if (f) fprintf(stderr, "wiiu: launch.txt from the title's content\n");
#ifdef NATIV_WIIU_TITLE
	if (!f && (f = fopen("fs:/vol/external01/nativ/" NATIV_WIIU_TITLE "/launch.txt", "r"))) fprintf(stderr, "wiiu: launch.txt of %s\n", NATIV_WIIU_TITLE);
#endif
	if (!f) f = fopen(NATIV_WIIU_LAUNCH, "r");
	if (!f) { log_open(); fprintf(stderr, "wiiu: no %s: nothing to run\n", NATIV_WIIU_LAUNCH); *argc = n; *argv = args; return; }
	char line[1024];
	while (fgets(line, sizeof line, f)) {
		size_t l = strlen(line); while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = 0;
		if (!l || line[0] == '#') continue;
		char *eq = strchr(line, '=');
		if (eq && eq != line && !memchr(line, '/', (size_t)(eq - line)) && !memchr(line, ':', (size_t)(eq - line))) {   /* (a name has no path in it) */
			*eq = 0; setenv(line, eq + 1, 1); fprintf(stderr, "wiiu: %s=%s\n", line, eq + 1);
		} else if (n < 15) { args[n++] = strdup(line); fprintf(stderr, "wiiu: argument %s\n", line); }
	}
	fclose(f);
	/* (2026-12-02) the card's nativ/override.txt, KEY=VALUE lines only, applied over the title's launch.txt (inside a WUP, read-only): a test
	 * setting needs no new install of 8 GB */
	/* (2026-12-05) the card-wide one (the console's own: the log's address...), then the game's own (its test switches) */
	read_overrides("fs:/vol/external01/nativ/override.txt");
#ifdef NATIV_WIIU_TITLE
	read_overrides("fs:/vol/external01/nativ/" NATIV_WIIU_TITLE "/override.txt");
#endif
	args[n] = 0; *argc = n; *argv = args;
	{ extern void fsio_start(void); fsio_start(); }
	log_open();
	{ extern void udplog_start(void); udplog_start(); }
	/* (2026-12-02) can this title read the installed base title's content by its own path? An update title (0005000E) sees only its own
	 * /vol/content; if the base's folder can be opened by path, the update carries just the code and reads the 8 GB from there */
	if (getenv("NATIV_PROBE_TITLE")) {
		static const char *const roots[] = { "fs:/vol/storage_usb01", "fs:/vol/storage_mlc01", "fs:/vol/external01" };
		for (int i = 0; i < 3; i++) {
			char pth[256]; snprintf(pth, sizeof pth, "%s/usr/title/00050000/%s/content/launch.txt", roots[i], getenv("NATIV_PROBE_TITLE"));
			FILE *t = fopen(pth, "r"); fprintf(stderr, "wiiu: probe %s: %s\n", pth, t ? "opens" : "does not open"); if (t) fclose(t);
		}
	}
}
/* (2026-12-04) every free byte of the default heap set to zero before the game, as Cemu starts with zeroed memory: the
 * real console's holds what the system menu and Aroma left there, so a host buffer the runtime hands the game without
 * filling it reads as zeros in Cemu and as leftovers here (GoW II's cave wall works in Cemu with the same RPX, not on the
 * console). Each block the heap gives, largest first, zeroed and kept until the heap is empty, then all given back.
 * NATIV_ZERO_HEAP=0: not */
static void zero_free_heap(void) {
	const char *e = getenv("NATIV_ZERO_HEAP"); if (e && *e == '0') return;
	const OSTime t0 = OSGetTime(); void *list = 0; uint64_t total = 0;
	for (uint32_t sz = 0x40000000u; sz >= 256u;) {
		void *p = MEMAllocFromDefaultHeapEx(sz, 64);
		if (!p) { sz >>= 1; continue; }
		memset(p, 0, sz); total += sz;
		*(void **)p = list; list = p;
	}
	while (list) { void *n = *(void **)list; *(void **)list = 0; MEMFreeToDefaultHeap(list); list = n; }
	fprintf(stderr, "wiiu: %llu MB of free memory zeroed in %llu ms (NATIV_ZERO_HEAP=0: not)\n", (unsigned long long)(total >> 20), (unsigned long long)OSTicksToMilliseconds(OSGetTime() - t0));
}
/* the guest window's size: the largest block the default heap gives, less what the host needs beside it (thread stacks,
 * the C library's heap, coreinit's): NATIV_WIIU_HOST_MB, default 192 */
uint32_t plat_wiiu_window_size(void) {
	static int zeroed; if (!zeroed) { zeroed = 1; zero_free_heap(); }
	const uint32_t keep = (getenv("NATIV_WIIU_HOST_MB") ? (uint32_t)atoi(getenv("NATIV_WIIU_HOST_MB")) : 192u) << 20;
	for (uint32_t sz = 0x60000000u; sz >= 0x02000000u; sz -= 0x01000000u) {
		void *p = MEMAllocFromDefaultHeapEx(sz, 0x1000);
		if (p) { MEMFreeToDefaultHeap(p); return sz > keep + 0x02000000u ? sz - keep : 0x02000000u; }
	}
	return 0;
}
