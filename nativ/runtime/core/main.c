/*
 * Native host for a recompiled Vita executable (recompiler/recomp.py output): the proof-of-boot
 * runner. Maps the 4 GiB guest arena, loads the module's memory image (recompiler/mkimage.py),
 * gives it a stack and calls module_start natively. Every import goes through hle_call(): the
 * ones in hle.c run, every other one is logged by name with its arguments and returns 0, so a run
 * shows exactly which system calls the game makes, in order, and how far it gets.
 *
 * usage: recomp_host <image.img> <module_start hex> [max import calls]
 * env:   RECOMP_LOG=n   print the first n import calls in full (default 400)
 *        RECOMP_LOG_FROM=n   and every call from the n-th on
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* glibc: dladdr and Dl_info (the NaN and bad-call reports below), before any header */
#endif
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include "seedmode.h"
#include "rt.h"
#include "platform.h"
#include "rt_tls.h"
#include "hle.h"
#include "gfx_coverage.h"
#include "settings.h"
#ifndef __WIIU__
#include <SDL3/SDL_filesystem.h>
#endif
void window_run(void *(*fn)(void *), void *arg);

uint8_t *recomp_mem;
#if defined(__WIIU__)
/* (rt.h RECOMP_WIIU_BOUNDS) the window's size, and where a guest access outside it goes: a sink of 1 MiB, and the log
 * says the address and the host code that made it (addr2line on the build's .elf: the game's function), once a site */
uint32_t recomp_win_size = 0xffffffffu;
#define WIIU_GUARD (16u << 20)
#define WIIU_GUARD_BYTE 0xa5
static uint8_t *guard_lo, *guard_hi;
/* (stubs.c's watch thread, once a second) 2 MiB of the guard zones checked a call, all of them every 16 s: a byte that isn't
 * the pattern any more was written by a guest access outside the window -- said with its guest address, then the zone mended */
void wiiu_guard_check(void) {
	static uint32_t at; static unsigned hits;
	if (!guard_lo) return;
	const uint32_t step = 2u << 20;
	for (int side = 0; side < 2; side++) {
		uint8_t *z = side ? guard_hi : guard_lo;
		const uint32_t *p = (const uint32_t *)(z + at), *e = (const uint32_t *)(z + at + step);
		const uint32_t want = 0x01010101u * WIIU_GUARD_BYTE;
		for (; p < e; p++) if (*p != want) {
			const uint32_t off = (uint32_t)((const uint8_t *)p - z);
			const uint32_t guest = side ? 0x80000000u + recomp_win_size + off : 0x80000000u - WIIU_GUARD + off;
			if (hits++ < 32) fprintf(stderr, "wiiu: GUARD written outside the guest window: guest %#x %s (value %08x)\n", guest, side ? "after the end" : "before the start", *p);
			memset((uint8_t *)p, WIIU_GUARD_BYTE, 4);
		}
	}
	at = (at + step) % WIIU_GUARD;
}
static uint8_t *stray_sink;   /* (from the heap at the window's setup: a 1 MiB array in .bss broke the start) */
static struct { void *at; uint32_t addr, n; } stray_tab[256]; static volatile uint32_t stray_n, stray_total;
__attribute__((noinline)) uint8_t *recomp_stray(uint32_t a) {
	void *at = __builtin_return_address(0);
	const uint32_t total = __atomic_add_fetch(&stray_total, 1, __ATOMIC_RELAXED);
	uint32_t k, n = stray_n;
	for (k = 0; k < n && k < 256; k++) if (stray_tab[k].at == at) { stray_tab[k].n++; break; }
	if (k == n && n < 256) {
		stray_tab[n].at = at; stray_tab[n].addr = a; stray_tab[n].n = 1; stray_n = n + 1;
		fprintf(stderr, "wiiu: STRAY guest access %#x (outside the window) from host %p, %u so far\n", a, at, total);
	}
	if ((total & (total - 1)) == 0 && total >= 1024) fprintf(stderr, "wiiu: STRAY guest accesses: %u so far, %u places\n", total, stray_n);
	return stray_sink + (a & 0xfffffu);
}
#endif
uint32_t tls_template[3];   /* the module's TLS: template address, template size, block size (mkimage.py) */
#if !defined(RECOMP_NO_TLS)
__thread uint32_t recomp_excl_addr, recomp_excl_val;   /* rt.h's exclusive monitor */
__thread int recomp_excl_valid;
__thread uint64_t recomp_excl_val64;   /* ldrexd/strexd */
__thread uint32_t recomp_tpidruro;      /* the guest thread's TLS pointer */
#endif   /* (else the platform's recomp_thread_vars: rt.h) */
static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;   /* the allocator and the call log */
static uint64_t ncalls, budget = 200000, nlog = 400, log_from;

/* RECOMP_NANTAG=1 (a NANTRAP build's, rt.h): NaNs keep the place they were made in their payload, so default NaN is off */
int recomp_nan_tag;
__attribute__((constructor)) static void nan_tag_init(void) { const char *e = getenv("RECOMP_NANTAG"); recomp_nan_tag = e && *e == '1'; }
/* the Vita runs user code in RunFast mode (flush-to-zero, default NaN): the same on each host
 * thread that runs guest code (the FP control register is per thread) */
void recomp_runfast(void) {
	{ static int off = -1; if (off < 0) { const char *e = getenv("RECOMP_NO_RUNFAST"); off = e && *e == '1'; } if (off) return; }   /* (diagnosis: IEEE denormals, as a host without the mode) */
#if defined(__aarch64__)
	uint64_t f; __asm__ volatile("mrs %0, fpcr" : "=r"(f)); f |= (1u << 24) | (1u << 25);
	if (recomp_nan_tag) f &= ~(1ull << 25);
	__asm__ volatile("msr fpcr, %0" :: "r"(f));
#elif defined(__x86_64__)
	uint32_t m; __asm__ volatile("stmxcsr %0" : "=m"(m)); m |= 0x8040; __asm__ volatile("ldmxcsr %0" :: "m"(m));
#elif defined(__WIIU__)
	/* FPSCR[NI]: denormal results flushed to zero (rt.h FZF counts on it). NATIV_FPU_NI=0 (launch.txt): left off -- 2026-12-01, the
	 * console froze as a streamed sound started with it on, being narrowed down */
	/* (2026-12-04) the FPSCR set whole, not left as the system made the thread: round to nearest, no exceptions enabled, NI only
	 * if asked. What each thread came with is logged (the first 32): a rounding mode other than nearest, which Cemu may not model,
	 * would change every float operation a little on the console alone. NATIV_FPSCR_KEEP=1: left as it came */
	{
		union { double d; uint32_t w[2]; } u; __asm__ volatile("mffs %0" : "=f"(u.d));
		static int logged; if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 32) { char nm[32]; plat_thread_name(nm, sizeof nm); fprintf(stderr, "wiiu: thread '%s' started with FPSCR %08x\n", nm, u.w[1]); }
		const char *k = getenv("NATIV_FPSCR_KEEP");
		if (!(k && *k == '1')) { const char *e = getenv("NATIV_FPU_NI"); u.w[0] = 0; u.w[1] = e && *e == '1' ? 0x4u : 0u; __asm__ volatile("mtfsf 0xff, %0" :: "f"(u.d)); }
	}
#endif
}

/* ---- the guest's memory: everything below GUEST_HEAP is the image's; above it, a bump
 * allocator hands out memory blocks, thread stacks and host-made objects */
#ifndef __WIIU__
#define GUEST_HEAP 0x10000000u
#define GUEST_HEAP_END 0x80000000u
static uint32_t heap_top = GUEST_HEAP;
#else
/* The Wii U: no 4 GiB reservation in 32 bits. The guest lives in one block of the console's memory, a window from
 * WIIU_WINDOW_BASE (recomp_mem is set below the block so that G(a) = recomp_mem + a still is the one addition, wrapping
 * round 2^32). The images keep their addresses (0x81000000, the modules from 0x88000000; the imported variables' slots
 * moved under the program with analyze.py --var-base); the heap starts after the last image and runs to the window's end,
 * where the Vita has its own memory blocks too */
#define WIIU_WINDOW_BASE 0x80000000u
static uint32_t guest_heap = 0, guest_heap_end = 0;
#define GUEST_HEAP guest_heap
#define GUEST_HEAP_END guest_heap_end
static uint32_t heap_top;
#endif
/* the guest memory in use: the loaded images' segments and the heap so far (gfx_capture.c snapshots these) */
static uint32_t seg_lo[64], seg_hi[64]; static int nseg;
void main_seg_info(int idx, uint32_t *vaddr, uint32_t *memsz) {
	if (idx >= 0 && idx < nseg) { *vaddr = seg_lo[idx]; *memsz = seg_hi[idx] - seg_lo[idx]; }
	else { *vaddr = 0; *memsz = 0; }
}
int guest_mem_ranges(uint32_t lo[], uint32_t hi[], int max) {
	int n = 0;
	for (int i = 0; i < nseg && n < max - 1; i++) { lo[n] = seg_lo[i]; hi[n] = seg_hi[i]; n++; }
	lo[n] = GUEST_HEAP; hi[n] = heap_top; n++;
	return n;
}
static void heap_exhausted(uint32_t size);   /* (below: the import that asked, and every thread's last) */
uint32_t guest_alloc(uint32_t size, uint32_t align) {
	if (align < 16) align = 16;
	pthread_mutex_lock(&host_lock);
	uint32_t a = (heap_top + align - 1) & ~(align - 1);
	if (a + size > GUEST_HEAP_END || a + size < a) heap_exhausted(size);
	heap_top = a + size;
	pthread_mutex_unlock(&host_lock);
	return a;
}

#define RESOLVE_SLOTS 4096   /* (hle_resolve, below: each import stub resolved once) */
/* calls: the import's calls through this stub (the summary's histogram adds them up by name), counted without host_lock */
typedef struct { uint32_t addr; HleFn fn; uint32_t target; unsigned flags; int known; const char *name; uint64_t calls, us, us_was; } Resolved;   /* us: time in the import (import_profile_report) */
static Resolved resolved[RESOLVE_SLOTS];
/* ---- calls out of recompiled code */
typedef struct { const char *name; uint64_t n; } Count;
static Count counts[1024];
static int ncounts;
static void count(const char *name) {
	for (int i = 0; i < ncounts; i++) if (counts[i].name == name) { counts[i].n++; return; }
	if (ncounts < 1024) counts[ncounts++] = (Count){name, 1};
}
static int by_n(const void *a, const void *b) {
	const Count *x = a, *y = b; return x->n < y->n ? 1 : x->n > y->n ? -1 : 0;
}
/* each host thread's last import (where it is when a run ends) */
typedef struct { pthread_t th; const char *name; uint32_t lr, r0, r1; uint64_t n, at, us, us_was, n_was; int inside; const char *tname; int core; uint32_t on_core[3], on_core_was[3]; } Last;   /* tname: the guest thread's; core: the host core of its last call (Wii U) */   /* inside: in the host's implementation now (a stall: in the call, or in guest code after it) */
static Last lasts[64];
static int nlasts;
RT_THREAD_LOCAL(Last *, my_last, 0)
#define my_last RT_TL(my_last)
static void summary_threads(void) {
	fprintf(stderr, "== threads: last import call\n");
	for (int i = 0; i < nlasts; i++)
		fprintf(stderr, "  thread %d: %llu calls, last #%llu %s(%#x, %#x) from %#x%s\n", i, (unsigned long long)lasts[i].n,
		        (unsigned long long)lasts[i].at, lasts[i].name, lasts[i].r0, lasts[i].r1, lasts[i].lr, lasts[i].inside ? " (still in it)" : " (returned)");
}
#ifdef __WIIU__
/* the Wii U's stall watch (stubs.c's window_run, every few seconds): no import call since the last tick, and the threads'
 * last calls are what's waiting on what -- no debugger to attach on the console or in Cemu */
void wiiu_threads_summary(void) { summary_threads(); }
uint64_t wiiu_import_calls(void) { return __atomic_load_n(&ncalls, __ATOMIC_RELAXED); }
void wiiu_watchdog_tick(void) {
	static uint64_t last; static int said;
	const uint64_t n = __atomic_load_n(&ncalls, __ATOMIC_RELAXED);
	if (n == last && said < 3) { said++; fprintf(stderr, "wiiu: no import call in the last interval (%llu so far)\n", (unsigned long long)n); summary_threads(); }
	if (n != last) said = 0;
	last = n;
}
#endif
/* the guest heap can't give size bytes: which import asked (this thread's, mid-call) and where every thread is -- a request
 * far past any real need (AC Liberation on Windows asked for 0x80800000 as its intro video started) is a value gone wrong */
static void heap_exhausted(uint32_t size) {
	if (my_last && my_last->name) fprintf(stderr, "guest heap exhausted (%#x) in %s(%#x, %#x) from %#x\n", size, my_last->name, my_last->r0, my_last->r1, my_last->lr);
	else fprintf(stderr, "guest heap exhausted (%#x)\n", size);
	summary_threads();
	exit(3);
}
void host_summary(const char *why);   /* window.c: the import-call histogram when the window is closed */

/* ---- gaps.json: what a run reached that the host doesn't do. Each import with no implementation (its calls, the frame
 * it was first called on, the caller, what it returned), and what stopped the run, if something did: a function the
 * analysis missed (taken as one on the next run) or an instruction the recompiler doesn't translate. Rewritten as each
 * new gap appears, so a run that crashes or hangs leaves it current; the call counts are brought up to date at the
 * summary. `vitarecomp gaps <title>` reads it and Report a problem carries it. RECOMP_GAPS=<path> (default gaps.json
 * in the run's folder; 0 writes none). The callers hold host_lock. */
extern uint64_t display_frames(void);
typedef struct { const char *name; uint64_t calls, frame; uint32_t lr, ret; } Gap;
static Gap gaps[512];
static int ngaps;
static char gaps_stop[192];
static void gaps_write(void) {
	static const char *path = (const char *)1;
	if (path == (const char *)1) { path = getenv("RECOMP_GAPS"); if (!path || !*path) path = "gaps.json"; else if (!strcmp(path, "0")) path = 0; }
	if (!path) return;
	FILE *f = fopen(path, "w"); if (!f) return;
	const char *title = getenv("RECOMP_TITLE");
	fprintf(f, "{\n  \"title\": \"%s\",\n  \"frames\": %llu,\n  \"stopped\": \"%s\",\n  \"imports\": [", title ? title : "", (unsigned long long)display_frames(), gaps_stop);
	for (int i = 0; i < ngaps; i++)
		fprintf(f, "%s\n    {\"name\": \"%s\", \"calls\": %llu, \"first_frame\": %llu, \"first_caller\": \"%#x\", \"returns\": \"%#x\"}", i ? "," : "",
		        gaps[i].name, (unsigned long long)gaps[i].calls, (unsigned long long)gaps[i].frame, gaps[i].lr, gaps[i].ret);
	fprintf(f, "%s]\n}\n", ngaps ? "\n  " : "");
	fclose(f);
}
static void gaps_at_exit(void) { gaps_write(); }   /* (a test's exit at its last shot, a window closed: the final counts) */
__attribute__((constructor)) static void gaps_init(void) { atexit(gaps_at_exit); }
static void gaps_line(void) {   /* the summary's one line: how much of the game's system the host left undone */
	char b[512]; int n = snprintf(b, sizeof b, "gaps: %d import%s not implemented", ngaps, ngaps == 1 ? "" : "s");
	Gap *top[3] = {0}; for (int i = 0; i < ngaps; i++) for (int k = 0; k < 3; k++) if (!top[k] || gaps[i].calls > top[k]->calls) { for (int j = 2; j > k; j--) top[j] = top[j - 1]; top[k] = &gaps[i]; break; }
	for (int k = 0; k < 3 && top[k] && n < (int)sizeof b - 80; k++) n += snprintf(b + n, sizeof b - n, "%s%s %llu", k ? ", " : " (most called: ", top[k]->name, (unsigned long long)top[k]->calls);
	if (top[0] && n < (int)sizeof b - 2) n += snprintf(b + n, sizeof b - n, ")");
	if (gaps_stop[0]) snprintf(b + n, sizeof b - n, "; stopped by %s", gaps_stop);
	fprintf(stderr, "%s\n", b);
}
/* the imports' time since the last report, per frame: each thread's (calls and ms in the host's implementations -- waits included:
 * a thread that spends its frame in sceDisplayWaitVblank or a semaphore is not the one holding the game back) and the costliest
 * imports. gfx_gx2.c's profile calls it with its frames (NATIV_PROF) */
void import_profile_report(uint32_t frames) {
	if (!frames) return;
	fprintf(stderr, "  imports by thread (calls, ms a frame):");
	for (int i = 0; i < nlasts; i++) {
		const uint64_t us = lasts[i].us, n = lasts[i].n, dus = us - lasts[i].us_was, dn = n - lasts[i].n_was;
		lasts[i].us_was = us; lasts[i].n_was = n;
		uint32_t oc[3], ot = 0; for (int k = 0; k < 3; k++) { oc[k] = lasts[i].on_core[k] - lasts[i].on_core_was[k]; lasts[i].on_core_was[k] = lasts[i].on_core[k]; ot += oc[k]; }
		if (dn) fprintf(stderr, " t%d[%s cores %u/%u/%u%%] %.0f/%.1f", i, lasts[i].tname ? lasts[i].tname : "?", ot ? oc[0] * 100 / ot : 0, ot ? oc[1] * 100 / ot : 0, ot ? oc[2] * 100 / ot : 0, (double)dn / frames, (double)dus / 1000.0 / frames);
	}
	fprintf(stderr, "\n");
	int top[12]; uint64_t topv[12]; int nt = 0;
	for (int i = 0; i < RESOLVE_SLOTS; i++) {
		if (!resolved[i].name) continue;
		const uint64_t us = __atomic_load_n(&resolved[i].us, __ATOMIC_RELAXED), d = us - resolved[i].us_was; resolved[i].us_was = us;
		if (!d) continue;
		int k;
		if (nt < 12) k = nt++;
		else { if (topv[11] >= d) continue; k = 11; }
		top[k] = i; topv[k] = d;
		while (k > 0 && topv[k - 1] < topv[k]) { int ti = top[k]; top[k] = top[k - 1]; top[k - 1] = ti; uint64_t tv = topv[k]; topv[k] = topv[k - 1]; topv[k - 1] = tv; k--; }
	}
	{ extern void ngs_profile_line(uint32_t frames); ngs_profile_line(frames); }
	fprintf(stderr, "  costliest imports (ms a frame):");
	for (int k = 0; k < nt; k++) fprintf(stderr, " %s %.2f", resolved[top[k]].name, (double)topv[k] / 1000.0 / frames);
	fprintf(stderr, "\n");
}
static void summary(const char *why) {
	static Count all[1024 + RESOLVE_SLOTS]; int nall = ncounts;   /* the histogram: the stubs' counts (resolved[]) by name, and the rest */
	memcpy(all, counts, sizeof *counts * (size_t)ncounts);
	for (int i = 0; i < RESOLVE_SLOTS; i++) {
		const uint64_t n = __atomic_load_n(&resolved[i].calls, __ATOMIC_RELAXED); if (!n || !resolved[i].name) continue;
		int j; for (j = 0; j < nall && all[j].name != resolved[i].name; j++);
		if (j == nall) all[nall++] = (Count){ resolved[i].name, 0 };
		all[j].n += n;
	}
	qsort(all, nall, sizeof *all, by_n);
	fprintf(stderr, "\n== %s after %llu import calls; %d distinct:\n", why, (unsigned long long)ncalls, nall);
	for (int i = 0; i < nall; i++)
		fprintf(stderr, "  %8llu  %s%s\n", (unsigned long long)all[i].n, all[i].name,
		        hle_find(all[i].name) ? "" : "   (stub)");
	summary_threads();
	gaps_line(); gaps_write();
	{ extern void kernel_report_locks(void); kernel_report_locks(); }   /* who holds what the waiting threads want */
	{ extern void gxm_sony_report(void); gxm_sony_report(); }   /* RECOMP_GXM_CHECK's findings */
#ifdef RECOMP_VERIFY
	extern void verify_summary(void), coverage_write(void), watch_summary(void);
	verify_summary();
	coverage_write();
	watch_summary();
#endif
}
void host_summary(const char *why) { summary(why); }

/* each import stub address -> its implementation, resolved once (hle_find searches by name) */
/* ---- modules loaded with the program (recomp.py --module: their tables register here before
 * main runs; their images are RECOMP_MODULES). An import goes to the module exporting it (as on
 * the console), except the plain memory/string functions the host does faster with the same result */
typedef struct { const char *name; GuestFn (*lookup)(uint32_t); const char *(*import_name)(uint32_t); int (*is_arm)(uint32_t); } Module;
static Module modules[16];
static int nmodules;
void recomp_register_module(const char *name, GuestFn (*lookup)(uint32_t), const char *(*import_name)(uint32_t), int (*is_arm)(uint32_t)) {
	if (nmodules < 16) modules[nmodules++] = (Module){name, lookup, import_name, is_arm};
}
GuestFn guest_lookup(uint32_t a) {
	GuestFn f = recomp_lookup(a);
	for (int i = 0; !f && i < nmodules; i++) f = modules[i].lookup(a);
	return f;
}
static const char *import_name_any(uint32_t a) {
	const char *n = recomp_import_name(a);
	for (int i = 0; !n && i < nmodules; i++) n = modules[i].import_name(a);
	return n;
}
static struct { uint32_t addr; char name[60]; } *exports;   /* every loaded module's (images' EXPT records) */
static uint32_t nexports;
static uint32_t export_addr(const char *name) {
	for (uint32_t i = 0; i < nexports; i++) if (!strcmp(exports[i].name, name)) return exports[i].addr;
	return 0;
}
uint32_t module_export_addr(const char *name) { return export_addr(name); }   /* a loaded module's export by name (0: none) */
/* GXM is Sony's own code (MODULES="... libgxm_es4 libgpu_es4"): every GXM call of the game goes to
 * the module. The rendering boundary below still involves the host: its observer (gxm_sony.c) runs
 * first -- reading Sony's context and drawing through the host's renderer -- and then Sony's function
 * runs, keeping the context's own state (scenes, ring buffers, sync) exactly as on the console; what
 * Sony's code then submits to the GPU reaches gpu.c, which completes it. (The host's own GXM state
 * tracking, gxm.c, was retired on 2026-10-06 once every game rendered the same on both.) */
/* RECOMP_LOG_GXM=1: every GXM call the game makes, its first four arguments and its result, whichever
 * side handles it -- diffing a host-routed run against a Sony-routed one finds the first call that differs */
/* RECOMP_LOG_FROM_FRAME=n: the import log (RECOMP_LOG_FROM) and the GXM log start only once frame n
 * has been presented -- a stall in Uncharted's menu, 3000 frames in, needed the calls of its last
 * frames without the millions before */
static int name_in_list(const char *list, const char *name) {   /* name one of list's comma-separated entries */
	const size_t n = strlen(name);
	for (const char *q = list; *q; ) { const char *e = strchr(q, ','); size_t l = e ? (size_t)(e - q) : strlen(q); if (l == n && !strncmp(q, name, n)) return 1; if (!e) break; q = e + 1; }
	return 0;
}
static int log_frame_ok(void) {
	static long from = -2; if (from == -2) from = getenv("RECOMP_LOG_FROM_FRAME") ? atol(getenv("RECOMP_LOG_FROM_FRAME")) : -1;
	if (from < 0) return 1;
	extern uint64_t display_frames(void);
	return display_frames() >= (uint64_t)from;
}
static int log_gxm(void) { static int v = -1; if (v < 0) { const char *e = getenv("RECOMP_LOG_GXM"); v = e && *e == '1'; } return v && log_frame_ok(); }
static int gxm_boundary(const char *n) {
	static const char *const b[] = {"sceGxmDraw", "sceGxmDrawPrecomputed", "sceGxmDrawInstanced", "sceGxmBeginScene", "sceGxmShaderPatcherRegisterProgram",
		"sceGxmBeginSceneEx", "sceGxmEndScene", "sceGxmMidSceneFlush", "sceGxmDisplayQueueAddEntry", "sceGxmDisplayQueueFinish",
		"sceGxmFinish", "sceGxmNotificationWait", "sceGxmWaitEvent", "sceGxmTransferCopy", "sceGxmTransferDownscale",
		"sceGxmTransferFill", "sceGxmTransferFinish", "sceGxmSetRegionClip", "sceGxmSetVisibilityBuffer", "sceGxmSetFrontVisibilityTestEnable",
		"sceGxmSetFrontVisibilityTestIndex", "sceGxmSetFrontVisibilityTestOp", "sceGxmSetFrontDepthBias", 0};
	for (int i = 0; b[i]; i++) if (!strcmp(b[i], n)) return 1;
	return 0;
}
#if defined(RECOMP_FPROF) && !defined(RECOMP_VERIFY)
const char *recomp_import_name_any(uint32_t a) { return import_name_any(a); }   /* (the Wii U's game-code profiler: an import's name) */
#endif
#ifdef RECOMP_VERIFY
/* for the in-place checker (verify.c), which follows a call into a loaded module's code on both
 * sides: the import any image's stub stands for; the address of the module export it reaches (0
 * for an import only the host implements, for the GXM rendering boundary, and for __tls_get_addr,
 * whose answers the host owns); and whether code at an address of any image is ARM (not Thumb) */
const char *recomp_import_name_any(uint32_t a) { return import_name_any(a); }
uint32_t recomp_export_addr(const char *n) { return export_addr(n); }
uint32_t recomp_module_target(uint32_t stub) {
	static struct { uint32_t stub, target; } cache[1024];
	uint32_t h = (stub >> 1) & 1023;
	if (cache[h].stub == stub) return cache[h].target;
	const char *n = import_name_any(stub);
	uint32_t t = !n || gxm_boundary(n) || !strcmp(n, "__tls_get_addr") ? 0 : export_addr(n);
	cache[h].stub = stub; cache[h].target = t;
	return t;
}
int recomp_is_arm_any(uint32_t a) {
	extern int recomp_is_arm(uint32_t a);
	if (recomp_lookup(a)) return recomp_is_arm(a);
	for (int i = 0; i < nmodules; i++) if (modules[i].lookup(a)) return modules[i].is_arm(a);
	return 0;
}
#endif
HleFn gxm_observer(const char *name);   /* gxm_sony.c */
static int host_preferred(const char *n) {
	static const char *const fast[] = {"memcpy", "memmove", "memset", "memcmp", "memchr", "strlen", "strnlen", "strcmp",
		"strncmp", "strcpy", "strncpy", "strcat", "strncat", "strchr", "strrchr", "strstr", "sceClibMemcpy", "sceClibMemset",
		"sceClibMemmove", "sceClibMemcmp", "sceClibStrcmp", "sceClibStrncmp", "sceClibStrnlen",
		/* libc's thread-local lookup walks the kernel's thread TLS layout (which it learns from
		 * sceKernelGetModuleInfoByAddr at start-up); the host owns the threads and their TLS blocks,
		 * so its own __tls_get_addr answers (Killzone keeps its per-thread Thread object there) */
		"__tls_get_addr", 0};
	for (int i = 0; fast[i]; i++) if (!strcmp(fast[i], n)) return 1;
	/* RECOMP_SKIP_MOVIES=1: the host's SceAvPlayer (apputil.c), which refuses every source, over the loaded module's -- the
	 * game's own no-movie path skips its videos (a test that only needs the game, not its cutscene films) */
	static int skip = -1; if (skip < 0) { const char *e = getenv("RECOMP_SKIP_MOVIES"); skip = e && *e == '1'; }
	if (skip && !strncmp(n, "sceAvPlayer", 11)) return 1;
	/* Sony's np_common, recompiled for its matchmaking module (KZ_NP_MODULES), also exports the NP auth calls and the
	 * environment: the host keeps them -- its own sign-in tickets (np.c) and the retail "np" (np_common's own is set by a
	 * shell service that isn't there, "rc" without it) */
	if (!strncmp(n, "sceNpAuth", 9) || !strcmp(n, "sceNpCommonGetNpEnviroment")) return 1;
	/* np_matching2's TLS to this copy's own matching service: plain bytes (ssl_local.c); to a chosen server, Sony's libssl */
	extern int matching_local(void);
	if ((!strncmp(n, "SceSslInternal_", 15) || !strncmp(n, "sceSslInternal", 14)) && matching_local()) return 1;
	return 0;
}

/* what recomp_call_external asks of an import's name, worked out once with its resolution: it compared the name against
 * a list of formatting functions (and setjmp, longjmp) on every call, 1.9% of Uncharted's main thread (2026-11-01) */
enum { RF_FMT = 1, RF_SETJMP = 2, RF_LONGJMP = 4, RF_GXM = 8 };
static unsigned name_flags(const char *n) {
	static const char *const fmts[] = {"sprintf", "snprintf", "vsprintf", "vsnprintf", "sceClibSnprintf", "sceClibVsnprintf", 0};
	unsigned f = 0;
	for (int i = 0; fmts[i]; i++) if (!strcmp(fmts[i], n)) f |= RF_FMT;   /* (the formatting functions: the buffer is the first argument) */
	if (!strcmp(n, "setjmp") || !strcmp(n, "_setjmp")) f |= RF_SETJMP;
	if (!strcmp(n, "longjmp") || !strcmp(n, "_longjmp")) f |= RF_LONGJMP;
	if (!strncmp(n, "sceGxm", 6)) f |= RF_GXM;
	return f;
}
/* an import: the host's implementation, or (*target) a loaded module's export -- which with a host
 * function as well (the GXM boundary's observers) runs after it; *flags: its name's RF_ bits */
static HleFn hle_resolve(uint32_t addr, const char *name, uint32_t *target, unsigned *flags, Resolved **slot) {
	uint32_t h = (addr >> 4) & (RESOLVE_SLOTS - 1);
	*slot = 0;
	for (uint32_t k = 0; k < RESOLVE_SLOTS; k++, h = (h + 1) & (RESOLVE_SLOTS - 1)) {
		if (__atomic_load_n(&resolved[h].known, __ATOMIC_ACQUIRE) && resolved[h].addr == addr) { *target = resolved[h].target; *flags = resolved[h].flags; if (resolved[h].name == name) *slot = &resolved[h]; return resolved[h].fn; }   /* acquire: pairs with the release below, so addr/fn/target are seen filled */
		if (!resolved[h].known) {   /* benign race: two threads may both resolve the same import */
			HleFn fn = hle_find(name);
			uint32_t t = fn && host_preferred(name) ? 0 : export_addr(name);
			if (t) fn = gxm_boundary(name) ? gxm_observer(name) : 0;   /* a module's export: the host adds only the GXM boundary's observers */
			else if (!fn && !strncmp(name, "sceGxm", 6)) {   /* no libgxm loaded: the game's GXM calls have nowhere to go */
				static int said; if (!said) { said = 1; fprintf(stderr, "%s: GXM is Sony's code -- add libgxm_es4 libgpu_es4 to the game's MODULES (packs/<title>/pack.toml)\n", name); }
			}
			resolved[h].addr = addr; resolved[h].fn = fn; resolved[h].target = t; resolved[h].flags = name_flags(name); resolved[h].name = name;
			__atomic_store_n(&resolved[h].known, 1, __ATOMIC_RELEASE);
			*target = t; *flags = resolved[h].flags;
			return fn;
		}
	}
	*target = 0; *flags = name_flags(name);
	return hle_find(name);
}

/* Guest setjmp/longjmp. A recompiled function is a C function and its caller's frame is the host's, so a
 * longjmp has to unwind the host stack too: at each call to a setjmp import, recomp.py emits a host
 * _setjmp in the calling function itself, into the record this keeps for the guest's buffer (with the
 * registers that call had: r4-r11, sp, lr, d8-d15, fpscr -- what a longjmp gives back); a guest longjmp
 * puts them back, r0 = its value (1 for 0), and host-_longjmps into that frame, which carries on after the
 * call. Sony's own longjmp, recompiled, restored the registers and then just returned to its caller: Lua
 * 5.1 raises every script error with longjmp, so any script error ran on with another frame's registers
 * and crashed (Uncharted's rope swing at 60 fps, 2026-10-13). Records are kept per guest buffer address
 * (each thread's buffers are on its own stack): a longjmp to a buffer no setjmp here filled falls back to
 * the old path, with a warning. */
enum { NJMP = 4096 };
static RecompJmp jmps[NJMP];
static pthread_mutex_t jmp_lock = PTHREAD_MUTEX_INITIALIZER;
static RecompJmp *jmp_find(uint32_t g, int make) {   /* (jmp_lock held) */
	uint32_t h = (g >> 3) * 2654435761u & (NJMP - 1);
	for (int k = 0; k < NJMP; k++, h = (h + 1) & (NJMP - 1)) {
		if (jmps[h].guest == g) return &jmps[h];
		if (!jmps[h].guest) { if (!make) return 0; jmps[h].guest = g; return &jmps[h]; }
	}
	if (!make) return 0;
	h = (g >> 3) * 2654435761u & (NJMP - 1); jmps[h].guest = g; return &jmps[h];   /* full: the oldest at its home slot goes */
}
RecompJmp *recomp_setjmp_begin(Cpu *c) {
	pthread_mutex_lock(&jmp_lock);
	RecompJmp *j = jmp_find(c->r[0], 1);
	pthread_mutex_unlock(&jmp_lock);
	memcpy(j->r, c->r, sizeof j->r);
	for (int i = 0; i < 8; i++) j->d[i] = c->vfp.d[8 + i];
	j->fpscr = c->fpscr;
	return j;
}
static void recomp_longjmp(Cpu *c) {   /* (buf, val): returns only if no setjmp here filled that buffer */
	pthread_mutex_lock(&jmp_lock);
	RecompJmp *j = jmp_find(c->r[0], 0);
	pthread_mutex_unlock(&jmp_lock);
	if (!j) { static int warned; if (!warned++) fprintf(stderr, "longjmp to %#x: no setjmp of it seen here -- Sony's longjmp instead (lr %#x)\n", c->r[0], c->r[14]); return; }
	uint32_t val = c->r[1] ? c->r[1] : 1;
	for (int i = 4; i <= 11; i++) c->r[i] = j->r[i];
	c->r[13] = j->r[13]; c->r[14] = j->r[14];
	for (int i = 0; i < 8; i++) c->vfp.d[8 + i] = j->d[i];
	c->fpscr = j->fpscr;
	c->r[0] = val;
	_longjmp(j->host, 1);
}
/* RECOMP_WATCH=hexaddr[,hexaddr...] (up to 4): guest words only the game's own code should change, checked before and after
 * every call the host handles (a GXM observer, a host implementation); a change during one is logged with the import,
 * old and new values and the caller -- the first 200. Another guest thread can change the word meanwhile (a counter the
 * game's threads move by one): the values tell those from a stray host write. How the earlier Killzone freeze was found
 * (an NGS handler writing through a nonexistent stack argument); its job scheduler's busy counter that stayed nonzero
 * (0x81a61de0, a later freeze) is the next suspect. */
static uint32_t watch_at[4]; static int nwatch = -1;
static void watch_snap(uint32_t v[4]) {
	if (nwatch < 0) {
		nwatch = 0; const char *e = getenv("RECOMP_WATCH");
		for (const char *p = e; p && *p && nwatch < 4; ) { char *end; uint32_t a = (uint32_t)strtoul(p, &end, 16); if (end == p) break; watch_at[nwatch++] = a & ~3u; p = *end == ',' ? end + 1 : end; }
		if (nwatch) fprintf(stderr, "    watch: %d guest word(s) checked around every host call\n", nwatch);
	}
	for (int i = 0; i < nwatch; i++) v[i] = RD32(watch_at[i]);
}
static void watch_check(const uint32_t v[4], const char *name, Cpu *c) {
	for (int i = 0; i < nwatch; i++) {
		uint32_t now = RD32(watch_at[i]); if (now == v[i]) continue;
		static int n; if (n++ >= 200) return;
		fprintf(stderr, "    watch: %#x %#x -> %#x during %s (lr %#x, r0 %#x r1 %#x)\n", watch_at[i], v[i], now, name, c->r[14], c->r[0], c->r[1]);
	}
}
/* RECOMP_TRACE_PTR=<guest address of a code pointer>[:label],... -- a debugging aid for code reached only through
 * pointers (a game engine's native-function tables: Borderlands 2's UnrealScript natives, 2026-11-23): before the game
 * starts, each such pointer is pointed at a marker address; a call through it lands in recomp_call_external, which
 * prints the label, the frame and r0-r3 (to RECOMP_TRACE_PTR_LOG, default stderr) and runs the original. Debugging
 * only: a pointer the game itself rewrites later stops being traced. */
#define TRACE_PTR_BASE 0xfffe0000u
#define TRACE_PTR_MAX 32
static struct { uint32_t orig; char label[48]; uint64_t n; } trace_ptr[TRACE_PTR_MAX]; static int ntrace_ptr;
static FILE *trace_ptr_log;
static void trace_ptr_install(void) {
	const char *e = getenv("RECOMP_TRACE_PTR");
	if (!e || !*e) return;
	const char *lp = getenv("RECOMP_TRACE_PTR_LOG"); trace_ptr_log = lp ? fopen(lp, "w") : 0; if (!trace_ptr_log) trace_ptr_log = stderr;
	for (const char *q = e; *q && ntrace_ptr < TRACE_PTR_MAX; ) {
		char *end; uint32_t at = (uint32_t)strtoul(q, &end, 16); q = end;
		const char *lab = ""; size_t ll = 0;
		if (*q == ':') { lab = ++q; while (*q && *q != ',') q++; ll = (size_t)(q - lab); }
		if (*q == ',') q++;
		if (!at) continue;
		const int k = ntrace_ptr++;
		trace_ptr[k].orig = RD32(at);
		snprintf(trace_ptr[k].label, sizeof trace_ptr[k].label, "%.*s", (int)(ll < 47 ? ll : 47), lab);
		WR32(at, (TRACE_PTR_BASE + 8u * (uint32_t)k) | (trace_ptr[k].orig & 1u));
		fprintf(trace_ptr_log, "trace ptr %#x (%s): %#x\n", at, trace_ptr[k].label, trace_ptr[k].orig);
	}
	fflush(trace_ptr_log);
}
static int trace_ptr_call(Cpu *c, uint32_t addr) {
	const uint32_t a = addr & ~1u;
	if (a < TRACE_PTR_BASE || a >= TRACE_PTR_BASE + 8u * TRACE_PTR_MAX || (a - TRACE_PTR_BASE) % 8) return 0;
	const int k = (int)((a - TRACE_PTR_BASE) / 8);
	if (k >= ntrace_ptr) return 0;
	extern uint64_t display_frames(void);
	const uint64_t n = __atomic_add_fetch(&trace_ptr[k].n, 1, __ATOMIC_RELAXED);
	fprintf(trace_ptr_log, "%llu %s #%llu lr %#x r0 %#x r1 %#x r2 %#x r3 %#x\n", (unsigned long long)display_frames(), trace_ptr[k].label,
	        (unsigned long long)n, c->r[14], c->r[0], c->r[1], c->r[2], c->r[3]);
	fflush(trace_ptr_log);
	GuestFn f = guest_lookup(trace_ptr[k].orig & ~1u);
	if (f) f(c); else recomp_call_external(c, trace_ptr[k].orig);
	return 1;
}
void recomp_call_external(Cpu *c, uint32_t addr) {
#ifdef RECOMP_VERIFY
	extern int verify_external(Cpu *c, uint32_t addr);   /* in a checker's child: ends the native run */
	if (verify_external(c, addr)) return;
#endif
	/* RECOMP_SCHED=vita: the system-call boundary is where a guest thread is preempted (kernel.c's
	 * scheduler) -- here before the call, and after a host system call returns (it may have woken a
	 * higher-priority thread, which the hardware would switch to at once) */
	if (recomp_sched_on) sched_yield_if_preempted();
	const char *name = import_name_any(addr);
	if (!name && ntrace_ptr && trace_ptr_call(c, addr)) return;   /* (RECOMP_TRACE_PTR) */
	if (!name) {   /* another module's function (its table isn't the caller's) */
		GuestFn f = guest_lookup(addr & ~1u);
		if (f) { f(c); return; }
		{ extern const char *kernel_thread_name(uint32_t *uid); uint32_t uid; const char *tn = kernel_thread_name(&uid);
		  fprintf(stderr, "call to %#x: neither recompiled code nor an import (lr %#x, thread '%s' uid %#x)\n", addr, c->r[14], tn, uid); }
		/* the guest call chain: recompiled functions are C functions, so the native stack IS the
		 * guest's (fn_<address> frames, innermost first); the registers say what was called through */
		fprintf(stderr, "  r0 %#x r1 %#x r2 %#x r3 %#x r4 %#x r5 %#x r6 %#x r7 %#x sp %#x\n",
		        c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->r[13]);
		plat_backtrace(stderr);
		{ extern void (*recomp_on_bad_call)(Cpu *, uint32_t); if (recomp_on_bad_call) recomp_on_bad_call(c, addr); }   /* a game's diagnostics (hooks.c) */
		/* code the analysis missed (reached only through a pointer it never saw built, or the rest of a function it
		 * cut short, branched to from the part it kept): recorded for analyze.py --seeds, which takes it as a
		 * function on the next run. Thumb: an odd address, one ARM code can't start at (not 4-aligned), or one
		 * Thumb code called or branched to (a branch target carries no Thumb bit; np_matching2's 0x8cee was
		 * recorded as ARM); ARM: the rest, except after a register BLX, whose target's bit 0 says (seedmode.h) */
		const char *sp = getenv("RECOMP_SEEDS");
		FILE *sf = addr >= 0x81000000u && addr < 0xa0000000u ? fopen(sp ? sp : "missed_functions.txt", "a") : 0;   /* (a call through a null or poisoned pointer is not a missed function) */
		if (sf) {   /* the instruction set: seedmode.h (after a register BLX, the target's bit 0) */
			const uint32_t lr = c->r[14], in = lr >= 0x81000004u && lr < 0xa0000000u;
			const uint32_t before = !in ? 0 : (lr & 1) ? RD16((lr & ~1u) - 2) : RD32(lr - 4);
			fprintf(sf, "%#x %s\n", addr & ~1u, seed_thumb(addr, lr, before, c->r) ? "thumb" : "arm"); fclose(sf);
		}
		snprintf(gaps_stop, sizeof gaps_stop, "a call to %#x, code the analysis missed (called from %#x; taken as a function on the next build)", addr, c->r[14]);
		summary("stopped"); exit(2);
	}
	uint32_t target; unsigned fl;
	Resolved *slot;
	HleFn fn = hle_resolve(addr, name, &target, &fl, &slot);
	if (fl & RF_LONGJMP) recomp_longjmp(c);   /* (returns only to fall back) */
	if (fl & RF_SETJMP) { static int warned; if (!warned++) fprintf(stderr, "setjmp called through a pointer (lr %#x): a longjmp to it can't unwind\n", c->r[14]); }
	if (target) {   /* a loaded module's export: its recompiled code */
		GuestFn f = guest_lookup(target & ~1u);
		/* the formatting functions are watched as when the host did them (RECOMP_LOG_FORMAT, the
		 * last formatted string on a stop): the buffer is the first argument */
		const int is_fmt = (fl & RF_FMT) != 0;
		uint32_t buf = c->r[0];
		if (f) {
			uint32_t a0 = c->r[0], a1 = c->r[1], a2 = c->r[2], a3 = c->r[3];
			gfxcov_api(name, fn, c, 1);   /* RECOMP_GFX_COVERAGE: handled by a module */
			if (fn) {   /* the boundary's observer, then Sony's function */
				/* the observer renders (the GPU's work on the hardware, done asynchronously there): under
				 * RECOMP_SCHED=vita the thread gives its run slot up meanwhile -- holding it, Unit 13's
				 * render worker kept a core 100+ ms per software-rendered scene */
				int b = sched_block_begin();
				uint32_t wv[4]; watch_snap(wv);
				fn(c);
				watch_check(wv, name, c);
				if (b) sched_block_end();
				c->r[0] = a0; c->r[1] = a1; c->r[2] = a2; c->r[3] = a3;
			}
			f(c);
			if ((fl & RF_GXM) && log_gxm())
				fprintf(stderr, "gxm %-44s %08x %08x %08x %08x -> %08x (Sony)\n", name, a0, a1, a2, a3, c->r[0]);
			{   /* RECOMP_TRACE_MODULE=<prefix>[,...]: calls to a loaded module's exports by those names, with the first
			     * four arguments and the result (RECOMP_LOG_IMPORTS sees only the host's) */
				static const char *tr; static int tr_init; if (!tr_init) { tr = getenv("RECOMP_TRACE_MODULE"); tr_init = 1; }
				if (tr) for (const char *p = tr; *p; ) {
					const size_t l = strcspn(p, ",");
					if (l && !strncmp(name, p, l)) { fprintf(stderr, "    module %s(%#x, %#x, %#x, %#x) -> %#x\n", name, a0, a1, a2, a3, c->r[0]); break; }
					p += l; if (*p) p++;
				}
			}
			if (is_fmt && buf) { extern void hle_note_format(const char *s); hle_note_format((char *)G(buf)); }
			return;
		}
	}
	gfxcov_api(name, fn, c, 0);   /* RECOMP_GFX_COVERAGE */
	/* the call's bookkeeping, without host_lock in the common case: every import call took it (and scanned the histogram's
	 * names) -- Assassin's Creed III: Liberation's three job threads queued on it (2026-11-22). The count goes in the stub's
	 * resolve slot, the thread's last call in its own record; the lock is for a thread's first call, the log and the end */
	const uint64_t k = __atomic_add_fetch(&ncalls, 1, __ATOMIC_RELAXED);
	if (slot) __atomic_add_fetch(&slot->calls, 1, __ATOMIC_RELAXED);
	else { pthread_mutex_lock(&host_lock); count(name); pthread_mutex_unlock(&host_lock); }
	RT_THREAD_LOCAL(int, my_last_tried, 0)
#define my_last_tried RT_TL(my_last_tried)
	if (!my_last_tried) { my_last_tried = 1; pthread_mutex_lock(&host_lock); if (nlasts < 64) { my_last = &lasts[nlasts++]; extern const char *kernel_thread_name(uint32_t *uid); my_last->tname = kernel_thread_name(0); } pthread_mutex_unlock(&host_lock); }
	if (my_last) { my_last->name = name; my_last->lr = c->r[14]; my_last->r0 = c->r[0]; my_last->r1 = c->r[1]; my_last->n++; my_last->at = k; my_last->inside = 1; }
	static const char *log_skip = (const char *)1; if (log_skip == (const char *)1) log_skip = getenv("RECOMP_LOG_SKIP");   /* "name,name,...": calls the log leaves out */
	if ((k <= nlog || (log_from && k >= log_from)) && log_frame_ok() && !(log_skip && name_in_list(log_skip, name))) {
		pthread_mutex_lock(&host_lock);
		fprintf(stderr, "%6llu t%d %-40s %08x %08x %08x %08x lr %08x%s\n", (unsigned long long)k, my_last ? (int)(my_last - lasts) : -1,
		        name, c->r[0], c->r[1], c->r[2], c->r[3], c->r[14], fn ? "" : "  (stub)");
		pthread_mutex_unlock(&host_lock);
	}
	if (k >= budget) { pthread_mutex_lock(&host_lock); summary("budget reached"); exit(0); }
	uint32_t a0 = c->r[0], a1 = c->r[1], a2 = c->r[2], a3 = c->r[3];
	/* no implementation and no module export: the call returns 0 -- or, for the device/network
	 * families the host doesn't emulate (NP, networking, HTTP/SSL, voice chat, Near), that family's
	 * "not initialised" error: a success that did nothing left games polling forever (Uncharted's
	 * MP4 intro), an error lets them take their offline path. RECOMP_STUB_ZERO=1: 0 for all. */
	static const struct { const char *prefix; uint32_t err; } stub_errs[] = {
		{"sceNetCtl", 0x80412101u}, {"sceNet", 0x80410101u}, {"sceNp", 0x80550002u}, {"sceHttp", 0x80431001u}, {"sceSsl", 0x80435001u}, {"sceVoice", 0x80451001u}, {"SceNearUtil", 0x80820001u},
		{"sceRudp", 0x80770001u},   /* SCE_RUDP_ERROR_NOT_INITIALIZED: the reliable-UDP transport of online play, which never connects */
		{0, 0} };
	uint32_t stub_ret = 0;
	if (!fn) {
		static int zero = -1; if (zero < 0) zero = getenv("RECOMP_STUB_ZERO") != 0;
		/* the families' set-up and tear-down calls still succeed: Shovel Knight asserts on sceNpInit's
		 * result ("if(!(ret == 0))") and stops at boot; it is the operational calls (state queries,
		 * requests, matching, scores) whose fake success left games waiting */
		size_t nl = strlen(name);
		int setup = (nl >= 4 && !strcmp(name + nl - 4, "Init")) || (nl >= 10 && !strcmp(name + nl - 10, "Initialize")) || (nl >= 4 && !strcmp(name + nl - 4, "Term"))
		         || (nl >= 9 && !strcmp(name + nl - 9, "Terminate")) || (nl >= 8 && !strcmp(name + nl - 8, "Shutdown")) || (nl >= 8 && !strcmp(name + nl - 8, "Finalize"))
		         || strstr(name, "Callback") || strstr(name, "RegisterHandler") || strstr(name, "InitWithParam") || strstr(name, "SetParam") || strstr(name, "Create") || strstr(name, "Delete") || strstr(name, "Destroy") || strstr(name, "Abort");
		if (!zero && !setup) for (int i = 0; stub_errs[i].prefix; i++) if (!strncmp(name, stub_errs[i].prefix, strlen(stub_errs[i].prefix))) { stub_ret = stub_errs[i].err; break; }
		/* said once per import, because a game feature that quietly does nothing (a ragdoll that freezes, a door that never opens, a silent gun) is usually one of these; counted in gaps.json */
		int seen = 0;
		pthread_mutex_lock(&host_lock);
		for (int i = 0; i < ngaps; i++) if (gaps[i].name == name) { seen = 1; gaps[i].calls++; break; }
		if (!seen && ngaps < (int)(sizeof gaps / sizeof *gaps)) { gaps[ngaps++] = (Gap){ name, 1, display_frames(), c->r[14], stub_ret }; gaps_write(); }
		pthread_mutex_unlock(&host_lock);
		if (!seen) fprintf(stderr, "    import %s: not implemented -- returns %#x (first call from lr %#x, r0 %#x r1 %#x)\n", name, stub_ret, c->r[14], a0, a1);
	}
	{	/* RECOMP_IMPORT_BT=name[,name...]: the host's stack at the first call of each (its fn_<addr> frames are the guest's
		 * calls) -- who reaches an import, through virtual calls a static search can't follow */
		static const char *bt = (const char *)1; if (bt == (const char *)1) bt = getenv("RECOMP_IMPORT_BT");
		const char *at = bt ? strstr(bt, name) : 0; size_t nl = at ? strlen(name) : 0;
		if (at && (at[nl] == 0 || at[nl] == ',') && (at == bt || at[-1] == ',')) {
			static const char *done[32]; static int nd; int seen = 0;
			pthread_mutex_lock(&host_lock);
			for (int i = 0; i < nd; i++) if (done[i] == name) seen = 1;
			if (!seen && nd < 32) done[nd++] = name;
			pthread_mutex_unlock(&host_lock);
			if (!seen) { fprintf(stderr, "    import %s: first called from\n", name); plat_backtrace(stderr); }
		}
	}
	uint32_t wv[4]; watch_snap(wv);
#ifdef __WIIU__
	{ extern uint32_t OSGetCoreId(void); if (my_last) { my_last->core = (int)OSGetCoreId(); if (my_last->core >= 0 && my_last->core < 3) my_last->on_core[my_last->core]++; } }
#endif
	if (fn) {
		const uint32_t pf_was = c->prof_fn; c->prof_fn = addr | 1u;   /* (the game-code profiler: inside this import -- odd: no function starts there) */
		const uint64_t t_in = plat_now_us(); fn(c); const uint64_t dt = plat_now_us() - t_in;
		c->prof_fn = pf_was;
		if (slot) __atomic_add_fetch(&slot->us, dt, __ATOMIC_RELAXED);
		if (my_last) my_last->us += dt;
	} else c->r[0] = stub_ret;
	if (my_last) my_last->inside = 0;
	recomp_excl_valid = 0;   /* an import is a system call: the exception's return leaves no exclusive monitor set, so a strex across it fails and the loop reads again */
	watch_check(wv, name, c);
	{	/* RECOMP_LOG_IMPORTS=name[,name...]: those imports (any whose name contains one of them) logged as they return -- the
		 * thread, the arguments, the result, the caller and the frame -- without the millions of the rest (RECOMP_LOG) */
		static const char *list = (const char *)1; static char buf[1024];
		if (list == (const char *)1) { const char *e = getenv("RECOMP_LOG_IMPORTS"); list = e ? (snprintf(buf, sizeof buf, ",%s,", e), buf) : 0; }
		if (list) {
			int hit = 0; const char *p = list;
			while (!hit && (p = strchr(p, ',')) && p[1]) { const char *q = strchr(p + 1, ','); char item[96]; size_t n = q ? (size_t)(q - p - 1) : 0;
				if (n && n < sizeof item) { memcpy(item, p + 1, n); item[n] = 0; hit = strstr(name, item) != 0; } p = q; }
			if (hit) { char tn[32] = ""; plat_thread_name(tn, sizeof tn); extern uint64_t display_frames(void);
				fprintf(stderr, "    imp f%llu [%s] %s(%#x, %#x, %#x, %#x) -> %#x lr %#x\n", (unsigned long long)display_frames(), tn, name, a0, a1, a2, a3, c->r[0], c->r[14]); }
		}
	}
	if (recomp_sched_on) sched_yield_if_preempted();
	if (log_gxm() && !strncmp(name, "sceGxm", 6))
		fprintf(stderr, "gxm %-44s %08x %08x %08x %08x -> %08x (host)\n", name, a0, a1, a2, a3, c->r[0]);
}

uint32_t recomp_unimpl_at;
void recomp_unimplemented(Cpu *c, uint32_t addr) {
	pthread_mutex_lock(&host_lock);
	fprintf(stderr, "unimplemented instruction at %#x (lr %#x)\n", addr, c->r[14]);
	snprintf(gaps_stop, sizeof gaps_stop, "an instruction the recompiler doesn't translate, at %#x", addr);
	if (*hle_last_format) fprintf(stderr, "last formatted string: %s\n", hle_last_format);
	summary("stopped"); exit(2);
}

/* a NANTRAP build's report (rt.h's NANCHK): a float operation in recompiled code made a NaN out of numbers. Named by the
 * host function it's in (fn_<guest address>) and the offset into it -- lldb's `disassemble -s` there, or the guest
 * function's code, finds the instruction -- the first time each place does it, with the frame and the thread. */
#if !defined(_WIN32) && !defined(__WIIU__)   /* (no dladdr on the Wii U: a NANTRAP build is a PC one) */
#include <dlfcn.h>
#include <execinfo.h>
#include <stdatomic.h>
/* (where the compiler kept a helper out of line -- NANCHK, FZF, RSQRTS_F32 -- the recompiled function is a frame or two
 * further up: frame pointers are always kept on arm64 Apple and Linux) */
static uint32_t nan_report(const char *what, void *at, void *up1, void *up2, uint32_t addr, int has_addr) {   /* -> the place's number */
	/* counted by the raw return address first (a hash, no lock: a place that stores NaN every frame costs a probe), named
	 * by dladdr only when it's reported */
	enum { N = 1 << 15 };
	static void *_Atomic keys[N]; static uint32_t _Atomic counts[N];
	/* RECOMP_NANTRAP_FROM=<frame>: nothing before that frame, then every place afresh -- an engine that keeps NaN as a
	 * "not set" value makes and stores it from the start, and the place that matters fired harmlessly long before */
	static long from = -1; extern uint64_t display_frames(void);
	if (from < 0) { const char *e = getenv("RECOMP_NANTRAP_FROM"); from = e ? atol(e) : 0; }
	/* a place: the return address and the one above it (a helper kept out of line -- NANCHK, FZF -- is one address for
	 * all its callers; the caller's tells them apart) */
	uintptr_t k = (uintptr_t)at ^ ((uintptr_t)up1 * 0x9E3779B97F4A7C15ull) ^ (uintptr_t)what;
	uint32_t h = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 49), n = 0;
	for (uint32_t probe = 0; probe < 64; probe++, h = (h + 1) & (N - 1)) {
		void *cur = atomic_load_explicit(&keys[h], memory_order_relaxed);
		if (!cur) { void *z = NULL; if (!atomic_compare_exchange_strong(&keys[h], &z, (void *)k) && z != (void *)k) continue; cur = (void *)k; }
		if (cur == (void *)k) { n = atomic_fetch_add_explicit(&counts[h], 1, memory_order_relaxed) + 1; break; }
	}
	if ((long)display_frames() < from) return h;
	if (n != 1 && (n & (n - 1))) return h;   /* the first time, then at each power of two (and a full table: every time) */
	Dl_info d0, d1;
	if (dladdr(at, &d0) && d0.dli_sname && strncmp(d0.dli_sname, "fn_", 3)) {
		if (up1 && dladdr(up1, &d1) && d1.dli_sname && !strncmp(d1.dli_sname, "fn_", 3)) at = up1;
		else if (up2 && dladdr(up2, &d1) && d1.dli_sname && !strncmp(d1.dli_sname, "fn_", 3)) at = up2;
	}
	Dl_info d; char name[32] = "", to[24] = "";
	plat_thread_name(name, sizeof name);
	if (has_addr) snprintf(to, sizeof to, " to %#x", addr);
	if (!has_addr && recomp_nan_tag) snprintf(to, sizeof to, " tag %#x", 0x7fe00000u | h);
	if (dladdr(at, &d) && d.dli_sname)
		fprintf(stderr, "nan %s: %s+%#lx%s frame %llu thread %s (x%u)\n", what, d.dli_sname, (unsigned long)((uint8_t *)at - (uint8_t *)d.dli_saddr),
		        to, (unsigned long long)display_frames(), name, n);
	else fprintf(stderr, "nan %s: %p%s frame %llu thread %s (x%u)\n", what, at, to, (unsigned long long)display_frames(), name, n);
	/* RECOMP_NANTRAP_BT=n: the first n recompiled functions up the host stack too (the callers that handed the NaN in) */
	static int bt = -1; if (bt < 0) { const char *e = getenv("RECOMP_NANTRAP_BT"); bt = e ? atoi(e) : 0; }
	if (bt > 0 && n == 1) {
		void *frames[32]; int nf = backtrace(frames, 32), shown = 0; char line[512]; int len = 0;
		for (int f = 1; f < nf && shown < bt; f++) {
			Dl_info fi; if (!dladdr(frames[f], &fi) || !fi.dli_sname || strncmp(fi.dli_sname, "fn_", 3)) continue;
			len += snprintf(line + len, sizeof line - len, " <- %s+%#lx", fi.dli_sname, (unsigned long)((uint8_t *)frames[f] - (uint8_t *)fi.dli_saddr));
			if (len >= (int)sizeof line) break;
			shown++;
		}
		fprintf(stderr, "    nan stack:%s\n", line);
	}
	return h;
}
__attribute__((noinline)) uint32_t recomp_nan_born(void) {
	uint32_t h = nan_report("born", __builtin_return_address(0), __builtin_return_address(1), __builtin_return_address(2), 0, 0);
	return recomp_nan_tag ? 0x7fe00000u | h : 0;   /* (h < 2^15: bit 21 marks a tag) */
}
__attribute__((noinline)) void recomp_nan_stored(uint32_t a) {
	nan_report("stored", __builtin_return_address(0), __builtin_return_address(1), __builtin_return_address(2), a, 1);
}
__attribute__((noinline)) void recomp_nan_loaded(uint32_t a) {
	nan_report("loaded", __builtin_return_address(0), __builtin_return_address(1), __builtin_return_address(2), a, 1);
}
#endif

/* a computed jump inside a recompiled function to an address that is none of its instructions and no function's entry: code
 * the analysis never saw (a block reached only through a table or arithmetic it didn't follow). Recorded as a function in the
 * jumping function's instruction set, as a call to missed code is (missed_functions.txt -> analyze.py --seeds); the next build
 * has it, and the jump's fallback runs it as a tail call */
void recomp_missed_jump(Cpu *c, uint32_t addr, int thumb) {
	pthread_mutex_lock(&host_lock);
	fprintf(stderr, "jump to %#x: code the analysis missed (lr %#x)\n", addr, c->r[14]);
	const char *sp = getenv("RECOMP_SEEDS");
	FILE *sf = addr >= 0x81000000u && addr < 0xa0000000u ? fopen(sp ? sp : "missed_functions.txt", "a") : 0;
	if (sf) { fprintf(sf, "%#x %s\n", addr & ~1u, thumb ? "thumb" : "arm"); fclose(sf); }
	snprintf(gaps_stop, sizeof gaps_stop, "a jump to %#x, code the analysis missed (taken as a function on the next build)", addr);
	if (*hle_last_format) fprintf(stderr, "last formatted string: %s\n", hle_last_format);
	summary("stopped"); exit(2);
}

static uint32_t module_starts[16];
static int nmodule_starts;
static void load_image(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); exit(1); }
	char magic[4]; uint32_t n;
	if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "VRIM", 4) || fread(&n, 4, 1, f) != 1) { fprintf(stderr, "%s: not an image\n", path); exit(1); }
	/* (the image's numbers are little-endian, as mkimage.py writes them: LE32 is nothing on a little-endian host) */
	n = LE32(n);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t h[3];
		if (fread(h, 4, 3, f) != 3) { fprintf(stderr, "%s: truncated\n", path); exit(1); }
		h[0] = LE32(h[0]); h[1] = LE32(h[1]); h[2] = LE32(h[2]);
#ifdef __WIIU__
		if (h[0] - WIIU_WINDOW_BASE >= guest_heap_end - WIIU_WINDOW_BASE || h[1] > guest_heap_end - h[0]) {
			fprintf(stderr, "%s: segment %#x (%#x bytes) is outside the guest window %#x-%#x (an image made without the Wii U's --var-base?)\n",
			        path, h[0], h[1], WIIU_WINDOW_BASE, guest_heap_end);
			exit(1);
		}
#endif
		if (h[2] && fread(G(h[0]), 1, h[1], f) != h[1]) { fprintf(stderr, "%s: truncated\n", path); exit(1); }
		fprintf(stderr, "loaded %#010x %#9x%s\n", h[0], h[1], h[2] ? "" : " (zero)");
		if (nseg < 64) { seg_lo[nseg] = h[0]; seg_hi[nseg] = h[0] + h[1]; nseg++; }
	}
	char tag[4];
	while (fread(tag, 1, 4, f) == 4) {
		if (!memcmp(tag, "TLS", 4)) {
			if (fread(tls_template, 4, 3, f) == 3) {
				for (int k = 0; k < 3; k++) tls_template[k] = LE32(tls_template[k]);
				fprintf(stderr, "TLS template %#x, %#x bytes, block %#x\n", tls_template[0], tls_template[1], tls_template[2]);
			}
		} else if (!memcmp(tag, "EXPT", 4)) {   /* a module's exports: (address, name) */
			if (fread(&n, 4, 1, f) != 1) break;
			n = LE32(n);
			exports = realloc(exports, (nexports + n) * sizeof *exports);
			if (fread(exports + nexports, sizeof *exports, n, f) != n) break;
			for (uint32_t i = 0; i < n; i++) { exports[nexports + i].name[59] = 0; exports[nexports + i].addr = LE32(exports[nexports + i].addr); }
			nexports += n;
		} else if (!memcmp(tag, "PPRM", 4)) {   /* the program's process parameters */
			extern uint32_t process_param;
			if (fread(&process_param, 4, 1, f) != 1) break;
			process_param = LE32(process_param);
		} else if (!memcmp(tag, "MSTA", 4)) {   /* a module's module_start */
			uint32_t a; if (fread(&a, 4, 1, f) != 1) break;
			a = LE32(a);
			if (nmodule_starts < 16) module_starts[nmodule_starts++] = a;
		} else if (!memcmp(tag, "VARS", 4)) {   /* imported variables: (slot address, name) */
			if (fread(&n, 4, 1, f) != 1) break;
			n = LE32(n);
			for (uint32_t i = 0; i < n; i++) {
				struct { uint32_t addr; char name[60]; } v;
				if (fread(&v, sizeof v, 1, f) != 1) break;
				v.name[59] = 0;
				hle_import_var(v.name, LE32(v.addr));
			}
			hle_import_vars_done();
		} else break;
	}
	fclose(f);
}

/* ---- guest profiler (a build with -DRECOMP_TRACE, see build.sh): every guest instruction
 * reports its address; with RECOMP_PROFILE=<seconds> set, the main thread's instructions are
 * counted per guest function from that time on, and printed when the run ends */
#ifdef RECOMP_TRACE
#include <time.h>
RT_THREAD_LOCAL(int, prof_main, 0)
#define prof_main RT_TL(prof_main)
static int prof_on;
static uint32_t *prof_hits;            /* per 2-byte instruction slot in the image */
#define PROF_BASE 0x81000000u
#define PROF_SIZE 0x00400000u
void recomp_trace(Cpu *c, uint32_t addr) {
#ifdef RECOMP_VERIFY
	extern void verify_trace(Cpu *c, uint32_t addr);
	verify_trace(c, addr);
#endif
	if (prof_on && prof_main && addr - PROF_BASE < PROF_SIZE) prof_hits[(addr - PROF_BASE) >> 1]++;
}
static void *prof_timer(void *arg) {
	usleep((useconds_t)(atof((char *)arg) * 1e6));
	fprintf(stderr, "== profiling the main thread from now\n");
	prof_on = 1;
	return 0;
}
static void prof_report(void) {
	if (!prof_hits) return;
	/* attribute each slot to the nearest recompiled function entry at or below it */
	typedef struct { uint32_t entry; uint64_t n; } F;
	static F fs[20000]; int nf = 0; uint64_t total = 0;
	uint32_t cur = 0; uint64_t acc = 0;
	for (uint32_t i = 0; i < PROF_SIZE / 2; i++) {
		uint32_t a = PROF_BASE + 2 * i;
		if (recomp_lookup(a)) { if (cur && acc && nf < 20000) fs[nf++] = (F){cur, acc}; cur = a; acc = 0; }
		acc += prof_hits[i]; total += prof_hits[i];
	}
	if (cur && acc && nf < 20000) fs[nf++] = (F){cur, acc};
	for (int i = 0; i < nf; i++) for (int j = i + 1; j < nf; j++) if (fs[j].n > fs[i].n) { F t = fs[i]; fs[i] = fs[j]; fs[j] = t; }
	fprintf(stderr, "== main-thread profile: %llu instructions\n", (unsigned long long)total);
	for (int i = 0; i < nf && i < (getenv("RECOMP_PROFILE_TOP") ? atoi(getenv("RECOMP_PROFILE_TOP")) : 40); i++)
		fprintf(stderr, "  %5.1f%%  fn_%08x\n", 100.0 * fs[i].n / (total ? total : 1), fs[i].entry);
}
#else
static void prof_report(void) {}
#endif

/* call guest code from a system call: a copy of the caller's registers, the stack below its own */
uint32_t guest_call(Cpu *parent, uint32_t fn, uint32_t a0, uint32_t a1) {
	GuestFn f = guest_lookup(fn & ~1u);
	if (!f) { fprintf(stderr, "guest callback %#x is not recompiled code\n", fn); return 0; }
	Cpu n = *parent;
	n.r[0] = a0; n.r[1] = a1;
	n.r[13] = (parent->r[13] - 512) & ~7u;
	n.r[14] = 0xfffffffe;
	f(&n);
	return n.r[0];
}

/* each guest thread's thread-local storage block, what TPIDRURO points at */
uint32_t tls_block(void) {
	uint32_t size = tls_template[2] > 0x4000 ? tls_template[2] : 0x4000;
	uint32_t a = guest_alloc(size, 64);
	memset(G(a), 0, size);
	if (tls_template[1]) memcpy(G(a), G(tls_template[0]), tls_template[1]);
	return a;
}

Cpu *recomp_main_cpu;   /* (the Wii U's game-code profiler, stubs.c: the main thread's Cpu) */
/* the game's main thread: module_start on a fresh stack */
static uint32_t game_entry;
static void *game(void *arg) {
	(void)arg;
	recomp_runfast();   /* FPCR is per host thread */
	recomp_tpidruro = tls_block();
	kernel_sched_init();   /* RECOMP_SCHED=vita: the main thread takes the first run slot */
	static Cpu c; recomp_main_cpu = &c;
	uint32_t stack = guest_alloc(1u << 20, 4096);   /* main thread: 1 MiB */
	c.r[13] = stack + (1u << 20) - 16;
	c.r[14] = 0xfffffffe;
	c.fpscr = 0x03000000;                          /* RunFast, as the Vita runs user code */
	hle_init(&c);
	if (getenv("RECOMP_IMPORTS")) {   /* RECOMP_IMPORTS=1: every import of the game and its modules with how the host resolves it, then exit -- the proactive sweep for stubs (a stub returns 0 and says nothing else) */
		static const char *names[8192]; int n = 0;
		for (int r = 0; r < 2; r++) {
			uint32_t lo = r ? 0x88000000u : 0x81000000u, hi = r ? 0x98000000u : 0x82000000u;   /* the modules: 16 slots of 0x01000000 from 0x88000000 (libfios2 is the fourth, at 0x8b000000) */
			for (uint32_t a = lo; a < hi && n < 8192; a += 2) { const char *nm = import_name_any(a); if (!nm) continue; int k; for (k = 0; k < n; k++) if (names[k] == nm || !strcmp(names[k], nm)) break; if (k == n) names[n++] = nm; }
		}
		int nh = 0, nm = 0, ns = 0;
		for (int pass = 0; pass < 3; pass++) for (int i = 0; i < n; i++) {
			HleFn fn = hle_find(names[i]); uint32_t t = fn && host_preferred(names[i]) ? 0 : export_addr(names[i]);
			int st = t ? 1 : fn ? 0 : 2;
			if (st != pass) continue;
			if (pass == 0) nh++; else if (pass == 1) nm++; else ns++;
			printf("%-7s %s\n", st == 0 ? "host" : st == 1 ? "module" : "STUB", names[i]);
		}
		printf("== %d imports: %d host, %d module, %d STUB (return 0)\n", n, nh, nm, ns); fflush(stdout); exit(0);
	}
#ifdef RECOMP_TRACE
	prof_main = 1;
	prof_hits = calloc(PROF_SIZE / 2, sizeof *prof_hits);
	if (getenv("RECOMP_PROFILE")) { pthread_t t; pthread_create(&t, 0, prof_timer, getenv("RECOMP_PROFILE")); }
#endif
	for (int i = 0; i < nmodule_starts; i++) {   /* the modules first, each on a thread of its own, as the loader does */
		extern uint32_t kernel_run_thread(const char *name, uint32_t entry);
		fprintf(stderr, "module %#x start\n", module_starts[i]);
		fprintf(stderr, "module start returned %#x\n", kernel_run_thread("module_start", module_starts[i]));
	}
	trace_ptr_install();
	fprintf(stderr, "module_start %#x\n", game_entry);
	guest_lookup(game_entry & ~1u)(&c);
	fprintf(stderr, "module_start returned %#x\n", c.r[0]);
	summary("module_start returned");
	exit(0);
}

/* a crash in the native program (recompiled code or the host): the host stack and every guest
 * thread's last system call, then the default action (a core / the debugger) */
static void on_crash(const char *what, void *addr) {   /* (platform.h: the default action follows) */
	fprintf(stderr, "\n== crash: %s at host address %p (guest %#llx)\n", what, addr,
	        (unsigned long long)((uint8_t *)addr - recomp_mem));
	plat_backtrace(stderr);
	summary_threads();
	snprintf(gaps_stop, sizeof gaps_stop, "a crash: %s at host address %p", what, addr); gaps_write();
}
static void on_signal(int sig) {   /* a run stopped from outside still reports where it was */
	(void)sig;
	summary("interrupted");
	prof_report();
	_exit(130);
}

/* the game's play settings, its pack's RUN_ENV built in by `vitarecomp build` (RECOMP_BUILTIN_ENV): each applied where the
 * environment doesn't set it already, so the binary plays as its conf says however it's started -- `vitarecomp run` sets
 * them itself; a run from an old checkout with an empty RUN_ENV lost RECOMP_SRGB and the aspect hook, and Killzone came out
 * washed out on Linux (2026-10-21). Headless runs (the tests: TEST_ENV is theirs) and RECOMP_NO_RUN_ENV=1 skip them. */
static void builtin_env(void) {
#ifdef RECOMP_BUILTIN_ENV
	if (getenv("RECOMP_HEADLESS") || (getenv("RECOMP_NO_RUN_ENV") && *getenv("RECOMP_NO_RUN_ENV") != '0')) return;
	static char buf[sizeof RECOMP_BUILTIN_ENV]; memcpy(buf, RECOMP_BUILTIN_ENV, sizeof buf);
	int n = 0;
	for (char *tok = strtok(buf, " \t"); tok; tok = strtok(0, " \t")) {
		char *eq = strchr(tok, '='); if (!eq || eq == tok) continue;
		*eq = 0; if (getenv(tok)) continue;
#ifdef _WIN32
		_putenv_s(tok, eq + 1);
#else
		setenv(tok, eq + 1, 0);
#endif
		n++;
	}
	if (n) fprintf(stderr, "    the game's built-in settings applied: %d (its pack's RUN_ENV; RECOMP_NO_RUN_ENV=1 skips them)\n", n);
#endif
}
int main(int argc, char **argv) {
#ifdef __WIIU__
	{ extern void plat_wiiu_startup(int *argc, char ***argv); plat_wiiu_startup(&argc, &argv); }   /* (the process loop, the log; argv and the environment from the SD card) */
#endif
	builtin_env();
#ifdef __linux__
	/* RECOMP_DEBUGGABLE=1: let any process attach a debugger (Yama ptrace_scope 1 only allows the
	 * parent): `gdb -p` / `eu-stack -p` thread dumps of a stalled run without root */
	if (getenv("RECOMP_DEBUGGABLE")) prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
	signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
#ifdef SIGPIPE
	signal(SIGPIPE, SIG_IGN);   /* (a write to a connection the other end closed is an error to handle, not the end of the game: the online service's own sockets) */
#endif
	plat_set_crash_handler(on_crash);
	if (argc < 3) { fprintf(stderr, "usage: %s <image.img> <module_start hex> [max import calls]\n", argv[0]); return 1; }
	settings_load(getenv("RECOMP_SETTINGS"));   /* settings.ini in the game's directory (runtime/core/settings.h); RECOMP_SETTINGS=path another file */
	/* under it, the shared settings every game reads (the launcher's Settings page): a played run's only -- a scripted one
	 * (RECOMP_HEADLESS: test, capture, verify) or one given its own file stays on its own, as the gate needs */
#ifndef __WIIU__   /* (the Wii U: one settings file, beside the game's data on the SD card) */
	if (!getenv("RECOMP_HEADLESS") && !getenv("RECOMP_SETTINGS")) {
		const char *sp = getenv("RECOMP_SETTINGS_SHARED");
		char *pref = sp ? NULL : SDL_GetPrefPath("ProjectNativ", "Nativ"), path[1024] = "";
		if (sp) snprintf(path, sizeof path, "%s", sp);
		else if (pref) {
			snprintf(path, sizeof path, "%ssettings.ini", pref);
			/* the name was Project Ativ: its settings are copied over once (as the launcher does) */
			const char *at = strstr(pref, "ProjectNativ");
			FILE *in = NULL, *out = NULL;
			if (at && strlen(at) == 19 && access(path, F_OK) != 0) {   /* "ProjectNativ/Nativ/" */
				char old[1024]; snprintf(old, sizeof old, "%.*sProjectAtiv%cAtiv%csettings.ini", (int)(at - pref), pref, at[12], at[18]);
				if ((in = fopen(old, "rb")) && (out = fopen(path, "wb"))) { char b[4096]; size_t n; while ((n = fread(b, 1, sizeof b, in)) > 0) fwrite(b, 1, n, out); }
			}
			if (in) fclose(in);
			if (out) fclose(out);
		}
		SDL_free(pref);
		if (path[0]) settings_load_shared(path);
	}
#endif
	if (argc > 3) budget = strtoull(argv[3], 0, 0);
	if (getenv("RECOMP_LOG")) nlog = strtoull(getenv("RECOMP_LOG"), 0, 0);
	if (getenv("RECOMP_LOG_FROM")) log_from = strtoull(getenv("RECOMP_LOG_FROM"), 0, 0);   /* and every call from #n on */
#ifndef __WIIU__
	recomp_mem = plat_reserve(1ull << 32);
	if (!recomp_mem) { fprintf(stderr, "can't reserve the 4 GiB guest address space\n"); return 1; }
#else
	{	extern uint32_t plat_wiiu_window_size(void);
		const uint32_t whole = plat_wiiu_window_size();
		uint8_t *all = whole > 2 * WIIU_GUARD + (64u << 20) ? plat_reserve(whole) : 0;
		if (!all) { fprintf(stderr, "can't reserve the guest window\n"); return 1; }
		/* (2026-12-03) guard zones on both sides of the window: a guest address just outside it, which a PC run's 4 GiB takes
		 * in, would wrap onto the console's own memory -- coreinit's data lies right below the block, the runtime's threads
		 * and heap above it. Here it lands in a zone of a known pattern instead; wiiu_guard_check (the watch thread) says so */
		const uint32_t w = whole - 2 * WIIU_GUARD;
		uint8_t *block = all + WIIU_GUARD;
		guard_lo = all; guard_hi = block + w;
		memset(guard_lo, WIIU_GUARD_BYTE, WIIU_GUARD); memset(guard_hi, WIIU_GUARD_BYTE, WIIU_GUARD);
		recomp_mem = (uint8_t *)((uintptr_t)block - WIIU_WINDOW_BASE);   /* (G(WIIU_WINDOW_BASE) is the block's first byte) */
		guest_heap_end = WIIU_WINDOW_BASE + w;
		stray_sink = (uint8_t *)malloc((1u << 20) + 4096); if (stray_sink) memset(stray_sink, 0, (1u << 20) + 4096);
		recomp_win_size = w;
		fprintf(stderr, "wiiu: guest window %#x-%#x (%u MiB) at host %p\n", WIIU_WINDOW_BASE, guest_heap_end, w >> 20, (void *)block);
	}
#endif
	load_image(argv[1]);
	if (getenv("RECOMP_MODULES")) {   /* "a.img,b.img": modules loaded with the program */
		char list[4096]; snprintf(list, sizeof list, "%s", getenv("RECOMP_MODULES"));
		for (char *p = strtok(list, ","); p; p = strtok(0, ",")) load_image(p);
	}
#ifdef __WIIU__
	{	/* the heap from the end of the last image (1 MiB aligned) to the window's end */
		uint32_t top = WIIU_WINDOW_BASE;
		for (int i = 0; i < nseg; i++) if (seg_hi[i] > top) top = seg_hi[i];
		guest_heap = heap_top = (top + 0xfffffu) & ~0xfffffu;
		fprintf(stderr, "wiiu: guest heap %#x-%#x (%u MiB)\n", guest_heap, guest_heap_end, (guest_heap_end - guest_heap) >> 20);
	}
#endif
	game_entry = strtoul(argv[2], 0, 16);
	if (!guest_lookup(game_entry & ~1u)) { fprintf(stderr, "%#x is not a recompiled function\n", game_entry); return 1; }
	window_run(game, 0);   /* window.c: on its own thread with a window, or right here headless */
	return 0;
}

#ifdef __WIIU__
/* (2026-12-04, temporary) GoW II's cave wall: a snapshot of the guest for an offline replay. On the console Kratos re-grabs the
 * wall nearly every frame because the collision query 0x8103a9ee (called from 0x8105c2e4) gives -1.0; Cemu doesn't. After the
 * 5th re-grab (game_part2.c's call to nativ_snap_regrab at 0x8105c3d4), the next call of the query while on the wall dumps every
 * non-zero 64 KB of the guest window and the registers to the card (nativ/snap/mem.bin), and the query's inner steps and result
 * are logged ("snap ...") for that one call: an ARM emulator then runs the same call from the same state on the PC */
#include <coreinit/time.h>
#include <sys/stat.h>
static int snap_regrabs, snap_state;   /* state: 0 waiting, 1 tracing the call, 2 done */
void nativ_snap_regrab(void) { snap_regrabs++; }
int nativ_snap_tracing(void) { return snap_state == 1; }
void nativ_snap_trace(uint32_t what, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
	if (snap_state == 1) fprintf(stderr, "snap trace %u: %08x %08x %08x %08x\n", what, a, b, c, d);
}
static int snap_write(const char *path, Cpu *c) {
	FILE *f = fopen(path, "wb");
	if (!f) { fprintf(stderr, "snap: can't create %s\n", path); return 0; }
	static char vb[256 << 10]; setvbuf(f, vb, _IOFBF, sizeof vb);
	uint32_t hdr[4] = { 0x50414e53u, 1, WIIU_WINDOW_BASE, guest_heap_end };   /* "SNAP" (host order: big-endian) */
	fwrite(hdr, 4, 4, f);
	uint32_t regs[16 + 64 + 8];
	for (int i = 0; i < 16; i++) regs[i] = c->r[i];
	for (int i = 0; i < 64; i++) regs[16 + i] = c->vfp.s[VS(i)];
	regs[80] = c->n; regs[81] = c->z; regs[82] = c->c; regs[83] = c->v; regs[84] = c->fpscr; regs[85] = recomp_tpidruro; regs[86] = c->ge; regs[87] = c->q;
	fwrite(regs, 4, 88, f);
	const OSTime t0 = OSGetTime(); uint32_t chunks = 0;
	for (uint32_t a = WIIU_WINDOW_BASE; a < guest_heap_end && a >= WIIU_WINDOW_BASE; a += 0x10000) {
		const uint32_t n = guest_heap_end - a < 0x10000 ? guest_heap_end - a : 0x10000;
		const uint32_t *p = (const uint32_t *)G(a); int any = 0;
		for (uint32_t k = 0; k < n / 4 && !any; k++) any = p[k] != 0;
		if (!any) continue;
		const uint32_t ch[2] = { a, n }; fwrite(ch, 4, 2, f); fwrite(G(a), 1, n, f); chunks++;
	}
	const uint32_t end[2] = { 0, 0 }; fwrite(end, 4, 2, f);
	const int ok = !ferror(f); fclose(f);
	fprintf(stderr, "snap: %s: %u chunks in %llu ms (%s); r0 %08x r1 %08x r2 %08x r3 %08x sp %08x lr %08x tp %08x fpscr %08x\n", path, chunks,
	        (unsigned long long)OSTicksToMilliseconds(OSGetTime() - t0), ok ? "ok" : "WRITE ERROR", c->r[0], c->r[1], c->r[2], c->r[3], c->r[13], c->r[14], recomp_tpidruro, c->fpscr);
	return ok;
}
/* the call of Kratos' movement update 0x811bc018 (from 0x811bd4c8) while on the wall after the 5th re-grab: memory at its start and end */
void nativ_snap_pre(Cpu *c) {
	if (snap_state == 3) { snap_state = 0; mkdir("fs:/vol/external01/nativ/snap", 0777); snap_write("fs:/vol/external01/nativ/snap/mem.bin", c); return; }   /* (the self-test) */
	if (snap_state || snap_regrabs < 5 || !(RD32(c->r[0] + 0x168) & 0x800)) return;
	const char *e = getenv("NATIV_SNAP"); if (e && *e == '0') { snap_state = 2; return; }
	mkdir("fs:/vol/external01/nativ/snap", 0777);
	fprintf(stderr, "snap: Kratos' update at frame start, obj %08x, regrabs %d\n", c->r[0], snap_regrabs);
	snap_state = snap_write("fs:/vol/external01/nativ/snap/mem.bin", c) ? 1 : 2;
}
/* NATIV_SNAP_TEST=1: one dump 30 s in, from the watch thread with an empty register set (Cemu: the writer checked) */
void nativ_snap_selftest(void) { static Cpu z; z.r[0] = WIIU_WINDOW_BASE; snap_state = 3; nativ_snap_pre(&z); snap_state = 0; }
void nativ_snap_post(Cpu *c) {
	if (snap_state != 1) return;
	snap_write("fs:/vol/external01/nativ/snap/mem_after.bin", c);
	snap_state = 2;
}
#endif
