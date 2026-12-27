/* What the Wii U runtime has no implementation of yet (phase 2: the core alone, up to module_start), so the core links:
 * every subsystem's system-call table empty (its imports fall to main.c's catch-all, a stub that returns 0, as on PC for
 * an import nobody implements) and the few functions the core calls into them. Each goes when its subsystem is ported:
 * display.c (the guest clock, vblank), window.c (window_run), gxm/gpu, NGS, input, networking, diagnostics. */
#include <proc_ui/procui.h>
#include "hle.h"
#include "platform.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <coreinit/spinlock.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/core.h>
#include <coreinit/memdefaultheap.h>   /* (MEMAllocFromDefaultHeapEx is a function POINTER there: declared by hand as a function, the call jumped into .rodata -- ISI at 0x1004f870, 2026-12-02) */
#include <malloc.h>
#include <whb/proc.h>

/* ---- the subsystems' system calls: none yet */
static const HleEntry none[] = {{0, 0}};
const HleEntry *const hle_wiiu_none = none;
#define EMPTY_TABLE(n) const HleEntry n[] = {{0, 0}};
EMPTY_TABLE(hle_gesture) EMPTY_TABLE(hle_camera) EMPTY_TABLE(hle_audioin)
EMPTY_TABLE(hle_net) EMPTY_TABLE(hle_np) EMPTY_TABLE(hle_http) EMPTY_TABLE(hle_ssl_local)
/* ---- PSN, offline (net/np.c's hle_np_offline, which the Wii U build leaves out): the service state reads SIGNED_OUT (1) and the
 * state callback a game registers hears it once, at the next sceNpCheckCallback. Hotline Miami registers one and stays on its first
 * screen without it (2026-12-09) */
static uint32_t np_cb, np_arg; static int np_pending;
static void h_np_ok(Cpu *c) { RET(0); }
static void h_np_state(Cpu *c) { if (A0) WR32(A0, 1); RET(0); }
static void h_np_register(Cpu *c) { np_cb = A0; np_arg = A1; np_pending = A0 != 0; RET(0); }
static void h_np_unregister(Cpu *c) { np_cb = 0; np_pending = 0; RET(0); }
static void h_np_check(Cpu *c) {
	uint32_t cb = np_pending ? np_cb : 0, arg = np_arg; np_pending = 0;
	if (cb) { fprintf(stderr, "    np: service state SIGNED_OUT -> callback %#x\n", cb); guest_call4(c, cb, 1, arg, arg, 0); }   /* (Hotline Miami reads its user data from the THIRD argument) */
	RET(0);
}
const HleEntry hle_np_offline[] = {
	{"sceNpInit", h_np_ok}, {"sceNpTerm", h_np_ok}, {"sceNpGetServiceState", h_np_state},
	{"sceNpRegisterServiceStateCallback", h_np_register}, {"sceNpUnregisterServiceStateCallback", h_np_unregister},
	{"sceNpCheckCallback", h_np_check},
	{0, 0},
};

/* (display.c's: the guest clock, vblanks, sceAudioOut, sceCtrl/sceTouch/sceMotion -- compiled for the Wii U since phase 3) */

/* ---- window.c: the game on a thread of its own, the main thread kept for the console's process loop (ProcUI: HOME
 * button, the system's requests), as window.c keeps its own for the window */
void plat_wiiu_log_flush(void);
static void *(*game_fn)(void *);
static void *game_arg;
/* the threads' cores (NATIV_CORE_GAME / _GFX / _OTHER: the cores' digits, e.g. "0" or "12"): the game's main thread on a core of
 * its own (0) -- it shared core 1 with this thread's GX2 command runs (~15-18 ms a frame) and AX, and the profile showed every
 * thread wandering from core to core; the graphics worker on 2; the guest's other threads (mostly waiting, the sound mixer the
 * busy one) on 1 and 2 */
uint32_t wiiu_core_mask(const char *env, uint32_t def) {
	const char *e = getenv(env); if (!e || !*e) return def;
	uint32_t m = 0; for (; *e; e++) if (*e >= '0' && *e <= '2') m |= 1u << (*e - '0');
	return m ? m : def;
}
/* a detached thread born on the given cores (OSCreateThread's attributes, as wut's pthread_create does it but with the cores in
 * place of "any"): on the console a running thread setting its own affinity is ignored, and suspending one from its creator to set
 * it left the game's thread suspended for good (2026-12-01: the suspend lands later, after the resume) */
typedef struct { void *(*fn)(void *); void *arg; } WiiuStart;
static int wiiu_thread_entry(int argc, void *argv) {
	(void)argc; WiiuStart s = *(WiiuStart *)argv; free(argv);
	s.fn(s.arg);
	return 0;
}
static void thr_remove(OSThread *t);
static void wiiu_thread_dealloc(OSThread *t, void *stack) { thr_remove(t); free(t); free(stack); }
int wiiu_thread_start_p(void *(*fn)(void *), void *arg, size_t stack, uint32_t mask, int prio);
int wiiu_thread_start(void *(*fn)(void *), void *arg, size_t stack, uint32_t mask) { return wiiu_thread_start_p(fn, arg, stack, mask, 16); }
int wiiu_thread_start_p(void *(*fn)(void *), void *arg, size_t stack, uint32_t mask, int prio) {
	stack = (stack + 15u) & ~(size_t)15u;
	OSThread *t = (OSThread *)memalign(16, sizeof(OSThread));
	uint8_t *st = (uint8_t *)memalign(16, stack);
	WiiuStart *s = (WiiuStart *)malloc(sizeof *s);
	if (!t || !st || !s) { free(t); free(st); free(s); return -1; }
	memset(t, 0, sizeof *t); s->fn = fn; s->arg = arg;
	if (!OSCreateThread(t, wiiu_thread_entry, 0, (char *)s, st + stack, (uint32_t)stack, prio, (OSThreadAttributes)((mask & 7u) | OS_THREAD_ATTRIB_DETACHED))) {
		free(t); free(st); free(s); return -1;
	}
	OSSetThreadDeallocator(t, wiiu_thread_dealloc);
	{ extern void thr_add_ext(OSThread *); thr_add_ext(t); }
	{ static int q = -1; if (q < 0) { const char *e = getenv("NATIV_QUANTUM"); q = e && *e ? atoi(e) : 0; } if (q > 0) OSSetThreadRunQuantum(t, (uint32_t)q); }   /* (2026-12-03: none by default -- with a 1 ms quantum on every thread the console froze within 4-21 min, a core or all of them stopping dead; without it, 51 min clean. NATIV_QUANTUM=<us> sets one) */
	OSResumeThread(t);
	return 0;
}
static void *game_thread(void *a) {
	(void)a;
	OSYieldThread();
	fprintf(stderr, "wiiu: the game's main thread on cores %#x (now %u)\n", (unsigned)OSGetThreadAffinity(OSGetCurrentThread()), (unsigned)OSGetCoreId());
	return game_fn(game_arg);
}
/* a CPU exception (DSI, ISI, program) in any thread: without a handler the console just stopped, the log ending where it was
 * (2026-11-30, gameplay). The callback notes the context and sends the thread on to crash_report, which writes it to the log,
 * puts the log on the card and shows it on the screen (OSFatal): a photo of it is enough. PC/LR are host addresses -- the build's
 * gow.elf turns them into functions (addr2line) */
#include <coreinit/exception.h>
#include <coreinit/debug.h>
#include <coreinit/thread.h>
static char crash_msg[1536];
static void crash_report(void) {
	fprintf(stderr, "%s\n", crash_msg);
	plat_wiiu_log_flush();
	plat_sleep_ns(200000000ull);   /* (the log over the network: its thread sends the report before OSFatal stops everything) */
	OSFatal(crash_msg);
}
static BOOL crash_cb(const char *what, OSContext *c) {
	const char *tn = OSGetThreadName(OSGetCurrentThread());
	int n = snprintf(crash_msg, sizeof crash_msg, "Nativ: %s exception\nthread %s\nPC %08x LR %08x DAR %08x DSISR %08x CTR %08x\n",
	                 what, tn ? tn : "?", (unsigned)c->srr0, (unsigned)c->lr, (unsigned)c->dar, (unsigned)c->dsisr, (unsigned)c->ctr);
	for (int i = 0; i < 32 && n < (int)sizeof crash_msg - 20; i++) n += snprintf(crash_msg + n, sizeof crash_msg - (size_t)n, "r%d %08x%s", i, (unsigned)c->gpr[i], i % 4 == 3 ? "\n" : "  ");
	/* the stack's first return addresses (back chain from r1) */
	uint32_t sp = c->gpr[1];
	n += snprintf(crash_msg + n, sizeof crash_msg - (size_t)n, "stack:");
	for (int k = 0; k < 8 && sp >= 0x10000000u && sp < 0x50000000u && !(sp & 3) && n < (int)sizeof crash_msg - 16; k++) {
		const uint32_t next = *(const uint32_t *)sp; if (next <= sp || next >= 0x50000000u) break;
		n += snprintf(crash_msg + n, sizeof crash_msg - (size_t)n, " %08x", *(const uint32_t *)(next + 4)); sp = next;
	}
	c->srr0 = (uint32_t)(uintptr_t)crash_report;   /* (on to the report, in the thread's own context) */
	return TRUE;
}
static BOOL crash_dsi(OSContext *c) { return crash_cb("DSI (bad data access)", c); }
static BOOL crash_isi(OSContext *c) { return crash_cb("ISI (bad code address)", c); }
static BOOL crash_prog(OSContext *c) { return crash_cb("program (bad instruction / trap)", c); }
/* the stall watch on a thread of its own: the log onto the card every 2 s whatever the main thread is doing (a stall there kept
 * it from ever being written: the log just stopped), and when the main thread, the graphics thread or the game's import calls
 * stop moving for 4 s, where each one is */
static void *watch_thread(void *a) {
	(void)a;
	extern volatile uint32_t gx2_main_steps, gx2_worker_items; extern void gx2_debug_state(void), wiiu_threads_summary(void); extern uint64_t wiiu_import_calls(void);
	extern uint32_t gx2_debug_frames(void);
	static uint32_t beat;
	uint32_t ls = 0, lw = 0, lf = 0; uint64_t lc = 0; int still = 0, said = 0;
	for (;;) {
		plat_sleep_ns(1000000000ull);
		const uint32_t st = gx2_main_steps, wi = gx2_worker_items, fr = gx2_debug_frames(); const uint64_t ca = wiiu_import_calls();
		const int main_stuck = st == ls, calls_stuck = ca == lc, frames_stuck = fr == lf && fr > 0;   /* (the game's flips too: its audio thread keeps calling while the rest of it hangs) */
		if ((main_stuck || calls_stuck || frames_stuck) && ProcUIInForeground()) still++; else { still = 0; said = 0; }
		if (still >= 4 && said < 3) {
			said++;
			fprintf(stderr, "wiiu: STALL for %d s: main thread %s, graphics thread %s, game's import calls %s, game's frames %s (%u)\n", still,
			        main_stuck ? "stopped" : "moving", wi == lw ? "stopped" : "moving", calls_stuck ? "stopped" : "moving", frames_stuck ? "stopped" : "moving", fr);
			gx2_debug_state(); wiiu_threads_summary();
		}
		{	/* a heartbeat every 5 s (2026-12-01): a freeze that leaves no STALL report shows by when these stop -- everything
			 * stopped (this thread too), or the card's writes -- and what still moved up to then */
			if (++beat % 5 == 0) {
				/* (2026-12-02) the largest block the default heap still gives, every 5 s: two freezes came right after "no 32 MB block" and the log shows no file call at the end */
								uint32_t big = 0; for (uint32_t sz = 64u << 20; sz >= 256u << 10 && !big; sz >>= 1) { void *t = MEMAllocFromDefaultHeapEx(sz, 64); if (t) { big = sz; MEMFreeToDefaultHeap(t); } }
				fprintf(stderr, "wiiu: alive %u s: main steps %u, graphics items %u, game frames %u, import calls %llu, heap block >= %u KB\n",
				        beat, st, wi, fr, (unsigned long long)ca, big >> 10);
			}
		}
		ls = st; lw = wi; lc = ca; lf = fr;
		{ extern void wiiu_guard_check(void); wiiu_guard_check(); }
		{	/* a write to the SD card that doesn't come back (the log's: platform_wiiu.c) -- said once, into the buffer, for when it does */
			extern uint32_t plat_wiiu_log_stuck_ms(void); static int said_log;
			const uint32_t ms = plat_wiiu_log_stuck_ms();
			if (ms > 3000 && !said_log) { said_log = 1; fprintf(stderr, "wiiu: the log's write to the SD card has been stuck for %u ms\n", (unsigned)ms); gx2_debug_state(); wiiu_threads_summary(); }
			if (!ms) said_log = 0;
		}
		if (beat % 5 == 0 || still >= 4) plat_wiiu_log_flush();   /* (every 5 s, 2026-12-01: each flush closes and reopens the file, a directory write on the card -- once a second, with a card that drops reads and writes) */
	}
	return 0;
}
/* (NATIV_PROF) the CPU time of every thread started here (the game's, the guest's, the graphics worker) and of the main thread,
 * from coreinit's own count (OSThread.coreTimeConsumedNs): the profile's "cpu" line (gfx_gx2.c). 2026-12-01: which core has room
 * for more work. (A spinning lowest-priority thread per core, to count idle time, stalled Cemu) */
#define THR_N 96
static OSThread *volatile thr_list[THR_N]; static uint64_t thr_last[THR_N]; static int thr_n;
static void thr_add(OSThread *t) { const int k = __atomic_fetch_add(&thr_n, 1, __ATOMIC_RELAXED); if (k < THR_N) thr_list[k] = t; }
static void thr_remove(OSThread *t) { for (int k = 0; k < thr_n && k < THR_N; k++) if (thr_list[k] == t) thr_list[k] = 0; }
static void core_idle_start(void) { thr_add(OSGetCurrentThread()); }   /* (the main thread) */
/* (NATIV_PROF) the game's own code by function: a thread samples the game main thread's Cpu.prof_fn (-DRECOMP_FPROF: the innermost
 * guest function running) every millisecond, and the profile shows the functions most often found running since the last report.
 * 2026-12-01: the game's main thread runs ~85 ms of its own code a frame in busy scenes -- where it goes */
#define FP_N 16384   /* (a game has ~14,000 functions) */
static struct { uint32_t fn, n, last; } fp_tab[FP_N]; static uint32_t fp_total, fp_total_last, fp_full;
extern Cpu *recomp_main_cpu;
static void *fprof_thread(void *a) {
	(void)a;
	for (;;) {
		OSSleepTicks(OSMicrosecondsToTicks(997));
		const Cpu *c = recomp_main_cpu; if (!c) continue;
		const uint32_t fn = __atomic_load_n(&c->prof_fn, __ATOMIC_RELAXED);
		uint32_t h = (fn * 2654435761u) >> 18;
		for (int k = 0; k < 64; k++, h = (h + 1) & (FP_N - 1)) {
			if (fp_tab[h].fn == fn && fp_tab[h].n) { fp_tab[h].n++; goto done; }
			if (!fp_tab[h].n) { fp_tab[h].fn = fn; fp_tab[h].n = 1; goto done; }
		}
		fp_full++;
	done:
		fp_total++;
	}
	return 0;
}
int wiiu_thread_start_p(void *(*fn)(void *), void *arg, size_t stack, uint32_t mask, int prio);
#ifdef RECOMP_FPROF
static void fprof_start(void) { const char *e = getenv("NATIV_PROF"); if (e && atoi(e) > 0) wiiu_thread_start_p(fprof_thread, 0, 64u << 10, 6u, 12); }
#else
static void fprof_start(void) {}   /* (a build without -DRECOMP_FPROF: no profile to sample) */
#endif
void wiiu_core_idle_line(void) {
	const uint32_t total = fp_total - fp_total_last; fp_total_last = fp_total;
	if (!total) return;
	static uint32_t d[FP_N]; for (int k = 0; k < FP_N; k++) { d[k] = fp_tab[k].n - fp_tab[k].last; fp_tab[k].last = fp_tab[k].n; }
	{	/* a few hot functions, or time spread thin: the share of the 25, 100 and 400 costliest */
		static uint32_t e[FP_N]; uint32_t used = 0, sum = 0;
		for (int k = 0; k < FP_N; k++) if (d[k]) e[used++] = d[k];
		for (uint32_t i = 1; i < used; i++) { const uint32_t v = e[i]; uint32_t j = i; for (; j && e[j - 1] < v; j--) e[j] = e[j - 1]; e[j] = v; }
		fprintf(stderr, "  game code spread: %u functions seen, %u samples dropped; share of the costliest", used, fp_full);
		for (uint32_t i = 0; i < used; i++) { sum += e[i]; if (i == 24 || i == 99 || i == 399) fprintf(stderr, " %u: %.0f%%", i + 1, 100.0 * (double)sum / (double)total); }
		fprintf(stderr, "\n");
	}
	fprintf(stderr, "  game code (main thread, %u samples):", total);
	for (int r = 0; r < 40; r++) {
		int best = -1; uint32_t bv = 0;
		for (int k = 0; k < FP_N; k++) if (d[k] > bv) { bv = d[k]; best = k; }
		if (best < 0 || bv * 200u < total) break;   /* (down to 0.5%) */
		{ const uint32_t f = fp_tab[best].fn; const char *nm = 0;
#ifdef RECOMP_FPROF
		  { extern const char *recomp_import_name_any(uint32_t a); if (f & 1u) nm = recomp_import_name_any(f & ~1u); }
#endif
		 
		  if (nm) fprintf(stderr, " [%s] %.1f%%", nm, 100.0 * (double)bv / (double)total); else fprintf(stderr, " %08x %.1f%%", f, 100.0 * (double)bv / (double)total); }
		d[best] = 0;
	}
	fprintf(stderr, "\n");
}
void thr_add_ext(OSThread *t) { thr_add(t); }
/* set once the screen is handed over to HOME, until it is back: WHBProcIsRunning can still return with ProcUIInForeground
 * saying yes, and one more step of GPU work went out after ProcUIDrawDoneRelease */
static volatile int home_away;
static volatile int gx2_owner_on, gx2_owner_ready, gx2_owner_run, gx2_owner_fg = 1, gx2_owner_busy;
static uint32_t home_acquire(void *unused) {
	extern volatile int gx2_screen_back;
	gx2_screen_back = 1;
	home_away = 0;
	fprintf(stderr, "wiiu: HOME: the screen is back\n");
	return 0;
}
/* (build.sh --wrap: WHBProcIsRunning's last step of a release) */
void __real_ProcUIDrawDoneRelease(void);
void __wrap_ProcUIDrawDoneRelease(void) {
	fprintf(stderr, "wiiu: HOME: handing the screen over\n");
	home_away = 1;
	if (gx2_owner_on) {
		for (int i = 0; i < 200 && gx2_owner_busy; i++) plat_sleep_ns(1000000);
	}
	__real_ProcUIDrawDoneRelease();
}
static void *gx2_owner_thread(void *unused) {
	(void)unused;
	extern void wiiu_present_init(void), gx2_backend_init(void);
	extern int gx2_backend_step(int ms);
	extern void wiiu_watchdog_tick(void);
	fprintf(stderr, "wiiu: GX2 owner thread on core %u (prio 10)\n", (unsigned)OSGetCoreId());
	wiiu_present_init();   /* (GX2 context belongs to this thread) */
	gx2_backend_init();
	__atomic_store_n(&gx2_owner_ready, 1, __ATOMIC_RELEASE);
	uint64_t wd = plat_now_us(); int fg = 1;
	while (__atomic_load_n(&gx2_owner_run, __ATOMIC_ACQUIRE)) {
		if (!gx2_owner_fg || home_away) {
			if (fg) { fg = 0; fprintf(stderr, "wiiu: in the background (HOME): drawing paused\n"); plat_wiiu_log_flush(); }
			plat_sleep_ns(16000000); continue;
		}
		if (!fg) { fg = 1; fprintf(stderr, "wiiu: in the foreground again\n"); }
		__atomic_store_n(&gx2_owner_busy, 1, __ATOMIC_RELEASE);
		if (!home_away && gx2_owner_fg) gx2_backend_step(16);
		__atomic_store_n(&gx2_owner_busy, 0, __ATOMIC_RELEASE);
		const uint64_t now = plat_now_us();
		if (now - wd > 10000000u) { wd = now; wiiu_watchdog_tick(); }
	}
	return 0;
}
void window_run(void *(*fn)(void *), void *arg) {
	game_fn = fn; game_arg = arg;
	OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_DSI, crash_dsi);
	OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_ISI, crash_isi);
	OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_PROGRAM, crash_prog);
	extern void wiiu_present_init(void), wiiu_present_frame(void);
	const char *g = getenv("RECOMP_GFX"); const int soft = g && !strcmp(g, "soft");   /* RECOMP_GFX=soft: the software renderer, as before the GX2 backend */
	const char *gm = getenv("NATIV_GX2_MAIN_CORE");
	const int sep_gx2 = !soft && gm && *gm;
	if (sep_gx2) {
		gx2_owner_on = 1; gx2_owner_run = 1; gx2_owner_fg = 1; gx2_owner_ready = 0;
		const uint32_t gmask = wiiu_core_mask("NATIV_GX2_MAIN_CORE", 1u);
		if (wiiu_thread_start_p(gx2_owner_thread, 0, 1024u << 10, gmask, 10)) {
			fprintf(stderr, "wiiu: can't start the GX2 owner thread\n"); return;
		}
		while (!__atomic_load_n(&gx2_owner_ready, __ATOMIC_ACQUIRE)) plat_sleep_ns(1000000);
	} else {
		wiiu_present_init();   /* (GX2 on this thread: present_wiiu.c) */
		if (!soft) { extern void gx2_backend_init(void); gx2_backend_init(); }
	}
	ProcUIRegisterCallback(PROCUI_CALLBACK_ACQUIRE, home_acquire, 0, 150);
	{ const char *e = getenv("NATIV_AUDIO_OFF"); if (!(e && *e == '1')) { extern void audio_wiiu_init(void); audio_wiiu_init(); } }   /* (AX on this thread, core 1: audio_wiiu.c) */
	/* (the guest's main thread: the deepest recompiled frames; core 0 to itself, prio 12 above Render's 16 so Render only uses core 0 when main blocks) */
	if (wiiu_thread_start_p(game_thread, 0, (getenv("RECOMP_MAIN_STACK_KB") ? (size_t)atoi(getenv("RECOMP_MAIN_STACK_KB")) : 8192u) << 10,
	                        wiiu_core_mask("NATIV_CORE_GAME", 1u), 12)) { fprintf(stderr, "wiiu: can't start the game's thread\n"); return; }
	if (!soft) wiiu_thread_start_p(watch_thread, 0, 256u << 10, 7u, 8);   /* (above the game's threads and audio: a freeze with every core busy left no STALL report and the log's last 1-2 s unwritten, 2026-12-01) */
	fprof_start();   /* (NATIV_PROF: the game's code by function in the profile) */
	extern void wiiu_watchdog_tick(void);
	if (soft)
		for (unsigned k = 1; WHBProcIsRunning(); k++) { wiiu_present_frame(); plat_sleep_ns(15000000); if (k % 600 == 0) wiiu_watchdog_tick(); }   /* (the software renderer: ~60 presents a second; the watchdog every ~10 s) */
	else if (sep_gx2) {
		while (WHBProcIsRunning()) {
			gx2_owner_fg = ProcUIInForeground() && !home_away;
			plat_sleep_ns(16000000);
		}
		__atomic_store_n(&gx2_owner_run, 0, __ATOMIC_RELEASE);
		for (int i = 0; i < 200 && gx2_owner_busy; i++) plat_sleep_ns(1000000);
	} else {   /* the GX2 backend (gfx_gx2.c): this thread runs its queue, presenting as the game flips */
		extern int gx2_backend_step(int ms);
		uint64_t wd = plat_now_us();
		uint64_t lf = plat_now_us(); int fg = 1;
		while (WHBProcIsRunning()) {
			/* HOME (or the system) took the console: ProcUI has released the foreground -- WHBGfx's buffers are gone and GX2 may not be
			 * used until it comes back. The queue waits (the game thread stops at its next flip, two frames ahead); the log is put on
			 * the card first, as the console may be turned off from there. Running the queue in the background froze the console */
			if (!ProcUIInForeground() || home_away) {
				if (fg) { fg = 0; fprintf(stderr, "wiiu: in the background (HOME): drawing paused\n"); plat_wiiu_log_flush(); }
				plat_sleep_ns(16000000); continue;
			}
			if (!fg) { fg = 1; fprintf(stderr, "wiiu: in the foreground again\n"); }
			gx2_backend_step(16);
			const uint64_t now = plat_now_us();
			if (now - wd > 10000000u) { wd = now; wiiu_watchdog_tick(); }
			(void)lf;   /* (the log on the card: the stall watch's, every 5 s) */
		}
	}
	fprintf(stderr, "wiiu: the system asked the title to close\n");
	plat_wiiu_log_flush();
}

/* ---- the GPU's texture write tracking (guestwatch.c), the graphics coverage report, GXM's observers: none */
void gwatch_read_open(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void gwatch_write_begin(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void gwatch_write_end(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void gfxcov_api(const char *name, HleFn fn, Cpu *c, int module) { (void)name; (void)fn; (void)c; (void)module; }
void recomp_hook_gxm_register(Cpu *c) { (void)c; }
void gfx_gpu_builds_stop(void) {}

/* ---- networking and the overlay: offline, no overlay */
int net_online(void) { return 0; }
const char *net_online_needs(void) { return ""; }
int matching_local(void) { return 0; }
int overlay_draws_hud(void) { return 0; }
void overlay_toast_titled(const char *title, const char *body, double seconds) { (void)seconds; fprintf(stderr, "    toast: %s: %s\n", title ? title : "", body ? body : ""); }

/* ---- diagnostics (debug/): off */
void (*recomp_on_bad_call)(Cpu *, uint32_t);
int waitstats_on(void) { return 0; }
uint64_t waitstats_now(void) { return plat_now_us() * 1000u; }
void waitstats_begin(uint64_t t0) { (void)t0; }
void waitstats_wait(uint64_t t0, uint64_t woken_at) { (void)t0; (void)woken_at; }
void waitstats_sleep(uint64_t t0) { (void)t0; }
void waitstats_name(const char *n) { (void)n; }

/* ---- newlib's gaps: positioned reads and writes (under one lock: the file offset is shared), sync */
static OSMutex pio_lock; static int pio_init;
static void pio_take(void) { if (!__atomic_load_n(&pio_init, __ATOMIC_ACQUIRE)) { OSInitMutex(&pio_lock); __atomic_store_n(&pio_init, 1, __ATOMIC_RELEASE); } OSLockMutex(&pio_lock); }
ssize_t pread(int fd, void *buf, size_t n, off_t off) {
	pio_take(); const off_t was = lseek(fd, 0, SEEK_CUR); ssize_t r = -1;
	if (lseek(fd, off, SEEK_SET) == off) r = read(fd, buf, n);
	lseek(fd, was, SEEK_SET); OSUnlockMutex(&pio_lock); return r;
}
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) {
	pio_take(); const off_t was = lseek(fd, 0, SEEK_CUR); ssize_t r = -1;
	if (lseek(fd, off, SEEK_SET) == off) r = write(fd, buf, n);
	lseek(fd, was, SEEK_SET); OSUnlockMutex(&pio_lock); return r;
}
void sync(void) {}

/* ---- libatomic's 8-byte calls (the 750 has no 64-bit atomics; GCC calls these for main.c's 64-bit counters). Every import
 * does three of them and a fixed-clock time read about four, so they take coreinit's spin lock (interrupts off: a holder
 * can't be preempted), one of 16 picked by the address. They had one OSMutex for all of them, across the three cores:
 * Persona 4 Golden's main thread spent 15-26% of its own time on its clock reads */
static OSSpinLock a8_locks[16];   /* (zeroed is unlocked, as OSInitSpinLock leaves one) */
static OSSpinLock *a8_take(const volatile void *p) { OSSpinLock *l = &a8_locks[((uintptr_t)p >> 3) & 15u]; OSUninterruptibleSpinLock_Acquire(l); return l; }
#define a8_drop(l) OSUninterruptibleSpinLock_Release(l)
uint64_t __atomic_load_8(const volatile void *p, int order) { (void)order; OSSpinLock *l = a8_take(p); uint64_t v = *(const volatile uint64_t *)p; a8_drop(l); return v; }
void __atomic_store_8(volatile void *p, uint64_t v, int order) { (void)order; OSSpinLock *l = a8_take(p); *(volatile uint64_t *)p = v; a8_drop(l); }
uint64_t __atomic_fetch_add_8(volatile void *p, uint64_t v, int order) { (void)order; OSSpinLock *l = a8_take(p); uint64_t o = *(volatile uint64_t *)p; *(volatile uint64_t *)p = o + v; a8_drop(l); return o; }
uint64_t __atomic_add_fetch_8(volatile void *p, uint64_t v, int order) { (void)order; OSSpinLock *l = a8_take(p); uint64_t o = *(volatile uint64_t *)p + v; *(volatile uint64_t *)p = o; a8_drop(l); return o; }
uint64_t __atomic_exchange_8(volatile void *p, uint64_t v, int order) { (void)order; OSSpinLock *l = a8_take(p); uint64_t o = *(volatile uint64_t *)p; *(volatile uint64_t *)p = v; a8_drop(l); return o; }
_Bool __atomic_compare_exchange_8(volatile void *p, void *expect, uint64_t v, _Bool weak, int so, int fo) {
	(void)weak; (void)so; (void)fo; OSSpinLock *l = a8_take(p);
	uint64_t cur = *(volatile uint64_t *)p; const _Bool ok = cur == *(uint64_t *)expect;
	if (ok) *(volatile uint64_t *)p = v; else *(uint64_t *)expect = cur;
	a8_drop(l); return ok;
}

/* ---- graphics (display.c's presents: gfx_present; phase 3's GX2 backend), the overlay, the frame-cost and stall reports */
#include "gfx.h"
void gfx_gpu_get_counts(uint32_t *gpu_draws, uint32_t *fallback_draws) { if (gpu_draws) *gpu_draws = 0; if (fallback_draws) *fallback_draws = 0; }
void gfx_gpu_last_frame_costs(GfxGpuFrameCosts *out) { if (out) memset(out, 0, sizeof *out); }
int overlay_game_paused(void) { return 0; }
int overlay_layout_ask(void) { return 1; }   /* (the touch layout) */
void (*hook_seq_arm)(const char *);
void memscan_frame(uint64_t frame) { (void)frame; }
void stallprof_present(void) {}
void waitstats_present(void) {}
