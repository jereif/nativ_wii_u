/* The Wii U's GPU backend: gfx_dispatch.c's gfx_gpu_* calls (gfx_gpu.c's place on PC) drawn with GX2.
 *
 * Two threads share the work. The game's thread (whichever one calls into gxm: gfx_dispatch.c's lock keeps them in
 * order) does everything a CPU does: the programs' secondary runs, the shaders (usse_spirv.c's SPIR-V in its
 * attribute-input form, SPIRV-Cross's GLSL, CafeGLSL's Latte code -- once per program and texture-unit binding), the
 * vertex records (gfx_soft.c's packer), the uniform blocks, the textures' decode. It writes them into GPU memory and
 * queues a command. The main thread, GX2's (WHBGfx was set up there: present_wiiu.c), runs the queue: render targets,
 * state, draws, and a present when the game flips. Per-draw memory comes from one ring (the arena), handed back once
 * the GPU is done with it (after a present, or when the game thread runs out: GX2DrawDone).
 *
 * The shaders: a vertex module takes its PA record as uvec4 vertex attributes (usse_spirv_set_attrib_input) and its
 * LDST windows from a uniform block; every block, sampler and attribute is renamed in the GLSL (NSA, NWIN, NS<binding>,
 * a<location>) and found again by name in what CafeGLSL reports. Uniform blocks are little-endian on Latte: the SA
 * words are swapped, the LDST windows (guest memory, already little-endian) copied as they are.
 *
 * Not yet: point sprites and lines, cube maps, mip levels (level 0 only), float and sRGB render targets (all RGBA8),
 * render targets read back by the CPU, fragment LDST, a shader cache on the SD card. NATIV_GX2_CULL=1 culls (=2 the
 * other winding); NATIV_GX2_LOG=1 says what each new shader got. */
#include <stdarg.h>
#include <coreinit/cache.h>
#include <coreinit/time.h>
#include "rt.h"
#include "gfx.h"
#include "usse.h"
#include "usse_spirv.h"
#include "platform.h"
#include <spirv_cross_c.h>
#include <cafeglsl/CafeGLSLCompiler.h>
#include <gx2/context.h>
#include <gx2/clear.h>
#include <gx2/draw.h>
#include <gx2/enum.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/texture.h>
#include <gx2/utils.h>
void GX2ConvertDepthBufferToTextureSurface(GX2DepthBuffer *src, GX2Surface *dst, uint32_t dstMip, uint32_t dstSlice);   /* (gx2.rpl's; not in wut's headers) */
#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memexpheap.h>
#include <coreinit/memheap.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <strings.h>
#include <errno.h>
#include <sys/stat.h>
#include <gfd.h>
/* ---- freeze hunt (2026-12-03): where the graphics threads are, and guards on every default-heap buffer of this file.
 * The console froze with the GPU done and the worker not leaving one draw. gx_stage/gx_heap_line go out in each network
 * beat (udplog_wiiu.c); a buffer written past its end, freed twice or freed wild is named by the source lines that
 * allocated and freed it. */
volatile const char *gx_stage = "-";
volatile uint32_t gx_stage_v, gx_stage_f, gx_stage_n, gx_heap_line, gx_heap_size, gx_heap_bad;
#define GH_MAGIC 0x47554152u
#define GH_DEAD  0x44454144u
#define GH_TAIL  0xA55AC33Cu
#define GH_N 16384
typedef struct { uint32_t magic, line, size, slot, pad; } GH;
static void *gh_live[GH_N]; static int gh_free_slots[GH_N], gh_nfree = -1; static pthread_mutex_t gh_m = PTHREAD_MUTEX_INITIALIZER;
static uint32_t *gh_tail(void *user, uint32_t size) { return (uint32_t *)((uint8_t *)user + ((size + 63u) & ~63u)); }
static void gh_say(const char *what, void *p, uint32_t aline, uint32_t size, uint32_t line) {
	gx_heap_bad++;
	if (gx_heap_bad <= 40) fprintf(stderr, "HEAPGUARD: %s: buffer %p of %u bytes allocated at gfx_gx2.c:%u, seen at line %u (stage %s, v %#x f %#x)\n", what, p, size, aline, line, (const char *)gx_stage, gx_stage_v, gx_stage_f);
}
static int gh_ok(void *user, uint32_t line) {   /* 0: not a live buffer of ours */
	GH *h = (GH *)user - 1;
	if (h->magic != GH_MAGIC) { gh_say(h->magic == GH_DEAD ? "freed twice" : "header overwritten or wild pointer", user, h->magic == GH_DEAD ? h->line : 0, h->magic == GH_DEAD ? h->size : 0, line); return 0; }
	uint32_t *tl = gh_tail(user, h->size);
	DCFlushRange(tl, 32);
	for (int i = 0; i < 8; i++) if (tl[i] != GH_TAIL) {
		gh_say("written past its end", user, h->line, h->size, line);
		fprintf(stderr, "HEAPGUARD: after the end: %08x %08x %08x %08x %08x %08x %08x %08x\n", tl[0], tl[1], tl[2], tl[3], tl[4], tl[5], tl[6], tl[7]);
		for (int k = 0; k < 8; k++) tl[k] = GH_TAIL; DCFlushRange(tl, 32);
		break;
	}
	return 1;
}
static void *gh_alloc(uint32_t size, uint32_t align, uint32_t line) {
	const uint32_t pad = align > 64 ? align : 64;
	gx_heap_size = size; gx_heap_line = line;
	uint8_t *raw = (uint8_t *)MEMAllocFromDefaultHeapEx(pad + ((size + 63u) & ~63u) + 64u, (int)pad);
	gx_heap_line = 0;
	if (!raw) return 0;
	void *user = raw + pad; GH *h = (GH *)user - 1;
	h->magic = GH_MAGIC; h->line = line; h->size = size; h->pad = pad;
	uint32_t *tl = gh_tail(user, size); for (int i = 0; i < 8; i++) tl[i] = GH_TAIL; DCFlushRange(tl, 32);
	pthread_mutex_lock(&gh_m);
	if (gh_nfree < 0) for (gh_nfree = 0; gh_nfree < GH_N; gh_nfree++) gh_free_slots[gh_nfree] = GH_N - 1 - gh_nfree;
	h->slot = gh_nfree ? (uint32_t)gh_free_slots[--gh_nfree] : GH_N;
	if (h->slot < GH_N) gh_live[h->slot] = user;
	pthread_mutex_unlock(&gh_m);
	return user;
}
static void gh_release(void *user, uint32_t line) {
	pthread_mutex_lock(&gh_m);
	if (!gh_ok(user, line)) { pthread_mutex_unlock(&gh_m); return; }   /* (left alone: the real free would damage the heap) */
	GH *h = (GH *)user - 1;
	h->magic = GH_DEAD;
	if (h->slot < GH_N) { gh_live[h->slot] = 0; gh_free_slots[gh_nfree++] = (int)h->slot; }
	void *raw = (uint8_t *)user - h->pad;
	pthread_mutex_unlock(&gh_m);
	gx_heap_line = line; MEMFreeToDefaultHeap(raw); gx_heap_line = 0;
}
static void gh_sweep(void) {   /* (each present) 1024 slots checked: all of them every 16 frames */
	static uint32_t at;
	pthread_mutex_lock(&gh_m);
	for (int i = 0; i < 1024; i++, at = (at + 1) % GH_N) if (gh_live[at]) gh_ok(gh_live[at], __LINE__);
	pthread_mutex_unlock(&gh_m);
}
static void gh_selftest(void) {   /* NATIV_GUARD_TEST=1: one buffer overrun and freed twice on purpose */
	uint8_t *p = (uint8_t *)gh_alloc(100, 64, __LINE__); if (!p) return;
	p[128] = 1; gh_release(p, __LINE__); gh_release(p, __LINE__);
}
#ifdef NATIV_HEAPGUARD   /* (2026-12-03 diagnosis, off for play: it cost the graphics thread a mutex per buffer and a sweep per frame) */
#define MEMAllocFromDefaultHeapEx(size, align) gh_alloc((size), (align), __LINE__)
#define MEMFreeToDefaultHeap(p) gh_release((p), __LINE__)
#define GH_SWEEP() gh_sweep()
#else
#define GH_SWEEP() ((void)0)
#endif
static void tex_mem_report(void);   /* (below the textures' table) */
#define STAGE(s) (gx_stage = (s))
/* NATIV_GX2_DCSTORE=1 (real Wii U): use DCStoreRange/DCStoreRangeNoSync (dcbst) instead of DCFlushRange (dcbf) for
 * CPU-written buffers and textures read by the GPU, keeping valid lines warm in Espresso's L1/L2 caches. */
static int gx2_dcstore(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_DCSTORE"); v = e && *e == '1'; if (v) fprintf(stderr, "gx2: CPU->GPU cache flush uses DCStoreRange (NATIV_GX2_DCSTORE=1)\n"); } return v; }
#define GX2_DC_STORE(p, n) do { if (gx2_dcstore()) DCStoreRange((p), (n)); else DCFlushRange((p), (n)); } while (0)
#define GX2_DC_STORE_NOSYNC(p, n) do { if (gx2_dcstore()) DCStoreRangeNoSync((p), (n)); else DCFlushRangeNoSync((p), (n)); } while (0)

static int log_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_LOG"); v = e && *e == '1'; } return v; }
static uint32_t frame_no;
/* (the stall watch, stubs.c's watchdog thread: where the main thread and the graphics thread are, and how far they've got) */
volatile const char *gx2_main_at = "start", *gx2_worker_at = "not started"; volatile uint32_t gx2_main_steps, gx2_worker_items;
static int w_state = -1;   /* (the graphics worker, at the end of the file: -1 not decided, 0 off, 1 on) */

/* ---------------------------------------------------------------- the profile (NATIV_PROF=n, default 300: a report every n frames,
 * 0: none) -- where a frame's time goes, to find what makes it slow on the console. The game thread (it calls gfx_gpu_draw and
 * gfx_gpu_present) times its graphics work by stage, its waits, and the rest (the game itself); the main thread times running the
 * commands, the present, and its waits for the GPU; the GPU's own time is the span between two bottom-of-pipe timestamps a frame.
 * Totals only grow; a report prints the difference since the last one, per frame */
static uint64_t sec_us;   /* (NATIV_PROF) the secondary programs' time (sec_run) */
typedef struct {
	uint64_t frame, setup, shader, index, ix_ic, ix_vc, ix_arena, pack, tex, tex_sig, tex_up, unif, win, rest, arena_wait, throttle, flush;   /* (us, game thread) */
	uint64_t draws, verts, tris, win_bytes, tex_ups, tex_up_bytes, frames, vfd;   /* vfd: draws whose vertices the GPU fetched (vfetch_on) */
	uint64_t skip[8];
} ProfG;
typedef struct { uint64_t exec, present, drawdone, space_wait, gpu, gpu_frames, cmds; } ProfM;   /* (us, main thread) */
static ProfG pg, pg_last; static ProfM pm, pm_last;
static uint64_t vc_hits, vc_misses, vc_repacks, ic_hits, ic_misses; static uint32_t vc_bytes;   /* (the vertex cache's, below) */
enum { SKIP_PRIM, SKIP_PROG, SKIP_SHADER, SKIP_FLDST, SKIP_BIG, SKIP_ARENA, SKIP_CLIP, SKIP_DIAG };
static const char *const skip_name[8] = { "points/lines", "no program", "shader failed", "fragment LDST", "too many vertices", "no arena", "region clip", "NATIV_GX2_SKIP" };
typedef struct { uint32_t key, addr, prog; uint64_t us, draws; } GtsSum;   /* (the GPU's time by scene: gts_take) */
static GtsSum gsum[32]; static int ngsum;
static int prof_every(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_PROF"); v = e ? atoi(e) : 300; } return v; }
static inline uint64_t tnow(void) { return plat_now_us(); }
/* once per kind: a note of what the backend can't draw as the game asked (the glitches' likely causes) */
static void note_once(const char *kind, uint32_t key, const char *fmt, ...) {
	static struct { const char *k; uint32_t key; } seen[256]; static int nseen;
	for (int i = 0; i < nseen; i++) if (seen[i].k == kind && seen[i].key == key) return;
	if (nseen < 256) { seen[nseen].k = kind; seen[nseen].key = key; nseen++; }
	va_list ap; va_start(ap, fmt);
	fprintf(stderr, "gx2 note (frame %u): %s: ", frame_no, kind); vfprintf(stderr, fmt, ap); fprintf(stderr, "\n");
	va_end(ap);
}
static void prof_report(void) {
	const uint64_t n = pg.frames - pg_last.frames; if (!n) return;
	#define P_G(f) ((double)(pg.f - pg_last.f) / (double)n)
	#define P_GMS(f) (P_G(f) / 1000.0)
	#define P_M(f) ((double)(pm.f - pm_last.f) / (double)n / 1000.0)
	const double frame = P_GMS(frame), gfx = P_GMS(setup) + P_GMS(shader) + P_GMS(index) + P_GMS(pack) + P_GMS(tex) + P_GMS(unif) + P_GMS(rest);
	const double waits = P_GMS(arena_wait) + P_GMS(throttle) + P_GMS(flush);
	const uint64_t gn = pm.gpu_frames - pm_last.gpu_frames;
	char gpu[32]; if (gn) snprintf(gpu, sizeof gpu, "%.1f", (double)(pm.gpu - pm_last.gpu) / (double)gn / 1000.0); else snprintf(gpu, sizeof gpu, "n/a");
	fprintf(stderr, "prof frames %u-%u: %.1f fps, %.1f ms a frame\n", frame_no - (uint32_t)n + 1, frame_no, frame > 0 ? 1000.0 / frame : 0.0, frame);
	fprintf(stderr, w_state > 0 ? "  graphics thread: idle %.1f ms, graphics %.1f ms, waiting %.1f ms (GPU/main thread %.1f, arena %.1f, the game held back %.1f)\n"
	                            : "  game thread: game itself %.1f ms, graphics %.1f ms, waiting %.1f ms (GPU/main thread %.1f, arena %.1f, log %.1f)\n",
	        frame - gfx - waits, gfx, waits, P_GMS(throttle), P_GMS(arena_wait), P_GMS(flush));
	fprintf(stderr, "  graphics: setup+secondary %.1f, shaders %.1f, indices %.1f (index cache %.1f, vertex cache %.1f, arena %.1f), vertex packing %.1f, textures %.1f (signatures %.1f, uploads %.1f), uniforms %.1f (LDST windows %.1f), rest %.1f ms\n",
	        P_GMS(setup), P_GMS(shader), P_GMS(index), P_GMS(ix_ic), P_GMS(ix_vc), P_GMS(ix_arena), P_GMS(pack), P_GMS(tex), P_GMS(tex_sig), P_GMS(tex_up), P_GMS(unif), P_GMS(win), P_GMS(rest));
	fprintf(stderr, "  main thread: running commands %.1f ms (%.0f a frame), present %.1f, waiting for the GPU %.1f (+%.1f for arena room); GPU busy %s ms\n",
	        P_M(exec), (double)(pm.cmds - pm_last.cmds) / (double)n, P_M(present), P_M(drawdone), P_M(space_wait), gpu);
	extern uint32_t vf_why[8]; static uint32_t vfw_last[8]; double vfw[8]; for (int k = 0; k < 8; k++) { vfw[k] = (double)(vf_why[k] - vfw_last[k]) / (double)n; vfw_last[k] = vf_why[k]; }
	fprintf(stderr, "  a frame: %.0f draws (%.0f fetching on the GPU; the rest: %.0f not triangles, %.0f packer slow, %.0f streams, %.0f shader, %.0f range, %.0f skinned), %.0f vertices packed, %.0f triangles, LDST windows %.2f MB copied, %.1f texture uploads (%.2f MB)\n",
	        P_G(draws), P_G(vfd), vfw[0], vfw[1], vfw[2], vfw[3], vfw[4], vfw[5], P_G(verts), P_G(tris), P_G(win_bytes) / 1048576.0, P_G(tex_ups), P_G(tex_up_bytes) / 1048576.0);
	{	static uint64_t lh, lm, lr, ih, im;
		fprintf(stderr, "  vertex cache: %.1f hits, %.1f packed new, %.1f repacked a frame; index cache: %.1f hits, %.1f built a frame; %u MB held\n",
		        (double)(vc_hits - lh) / (double)n, (double)(vc_misses - lm) / (double)n, (double)(vc_repacks - lr) / (double)n, (double)(ic_hits - ih) / (double)n, (double)(ic_misses - im) / (double)n, vc_bytes >> 20);
		lh = vc_hits; lm = vc_misses; lr = vc_repacks; ih = ic_hits; im = ic_misses;
		{	/* the memory the default heap (MEM2) has left: the textures, the vertex and index caches, CafeGLSL's shaders and the arena all
			 * come from it, and running it dry may take something of the system's down with it */
			MEMHeapHandle hh = MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM2);
			/* (the largest block the default heap still gives, found by asking: 64 MB down in halves to 256 KB, each freed at once) */
			uint32_t big = 0; for (uint32_t sz = 64u << 20; sz >= 256u << 10 && !big; sz >>= 1) { void *t = MEMAllocFromDefaultHeapEx(sz, 64); if (t) { big = sz; MEMFreeToDefaultHeap(t); } }
			fprintf(stderr, "  memory: default heap gives a block of %u KB or more (MEM2 base heap says %u KB free); vertex/index caches %u MB\n",
			        big >> 10, (unsigned)(MEMGetTotalFreeSizeForExpHeap(hh) >> 10), vc_bytes >> 20);
			tex_mem_report();
		}
		extern uint32_t sec_hits_get(void), sec_runs_get(void); static uint32_t sh, sr;
		{	/* the secondary programs: their time, their length, their instructions by kind (2026-12-01: what to make faster) */
			extern uint32_t usse_sec_ops[32], usse_sec_instr; static uint32_t lops[32], linstr; static uint64_t lus;
			static const char *const nm[32] = { "nop", "vmad2", "vnmad", "vmad", "vdp", "vdual", "vcomp", "vmov", "vpck", "vtst", "vtstmsk", "vbw", "sop2", "sop2m", "sop3",
			                                    "i8mad", "i16mad", "i32mad", "i32mad2", "smp", "br", "smlsi", "smbo", "kill", "limm", "depthf", "ldst", "unsupported" };
			const double runs = (double)(sec_runs_get() - sr), ins = (double)(usse_sec_instr - linstr);
			uint32_t d[32]; for (int o = 0; o < 32; o++) d[o] = usse_sec_ops[o] - lops[o];
			fprintf(stderr, "  secondary programs: %.1f run a frame, %.1f ms, %.0f instructions each:", runs / (double)n, (double)(sec_us - lus) / 1000.0 / (double)n, runs > 0 ? ins / runs : 0.0);
			for (int k = 0; k < 6; k++) {
				int best = -1; uint32_t bv = 0;
				for (int o = 0; o < 32; o++) if (d[o] > bv) { bv = d[o]; best = o; }
				if (best < 0) break;
				fprintf(stderr, " %s %.0f%%", nm[best] ? nm[best] : "?", ins > 0 ? 100.0 * (double)bv / ins : 0.0); d[best] = 0;
			}
			fprintf(stderr, "\n");
			{ extern uint32_t usse_fast_n, usse_slow_n; static uint32_t lf, lsl; const double f = (double)(usse_fast_n - lf), sl = (double)(usse_slow_n - lsl);
			  fprintf(stderr, "    vmad/vnmad by the fast path: %.0f%% of %.0f a frame\n", f + sl > 0 ? 100.0 * f / (f + sl) : 0.0, (f + sl) / (double)n); lf = usse_fast_n; lsl = usse_slow_n; }
			memcpy(lops, usse_sec_ops, sizeof lops); linstr = usse_sec_instr; lus = sec_us;
		}
		sh = sec_hits_get(); sr = sec_runs_get();
		{ extern void wiiu_core_idle_line(void); wiiu_core_idle_line(); }
	}
	{ extern void import_profile_report(uint32_t frames); import_profile_report((uint32_t)n); }   /* (core/main.c: each thread's time in imports, the costliest) */
	{ extern void kernel_waits_report(uint32_t frames); kernel_waits_report((uint32_t)n); }   /* (core/kernel.c: who waits for what, and who wakes them) */ if (getenv("NATIV_THREAD_REPORT")) { extern void wiiu_threads_summary(void); wiiu_threads_summary(); }
	if (ngsum) {
		fprintf(stderr, "  GPU by scene (ms a frame, draws a frame):");
		for (int k = 0; k < ngsum; k++) if (gsum[k].us) fprintf(stderr, " [%#x/%08x %.1f ms, %.0f]", gsum[k].addr, gsum[k].key, (double)gsum[k].us / 1000.0 / (double)n, (double)gsum[k].draws / (double)n);
		fprintf(stderr, "\n"); ngsum = 0;
	}
	char sk[256]; int o = 0; sk[0] = 0;
	for (int i = 0; i < 8; i++) if (pg.skip[i] != pg_last.skip[i] && o < 200) o += snprintf(sk + o, sizeof sk - (size_t)o, " %s %.1f;", skip_name[i], (double)(pg.skip[i] - pg_last.skip[i]) / (double)n);
	if (o) fprintf(stderr, "  draws left out a frame:%s\n", sk);
	#undef P_G
	#undef P_GMS
	#undef P_M
	pg_last = pg; pm_last = pm;
}
/* NATIV_GX2_TRACE=a-b[,c-d...]: every scene and draw of frames a..b (presents), with its textures and state */
static volatile uint32_t trace_dyn;   /* (L+R+minus: the frame after the key traced too) */
static int trace_on(void) {
	if (trace_dyn && frame_no == trace_dyn) return 1;
	static int n = -1, lo[4], hi[4];
	if (n < 0) {
		const char *e = getenv("NATIV_GX2_TRACE"); n = 0;
		while (e && *e && n < 4) {
			lo[n] = atoi(e); const char *d = strchr(e, '-'), *c = strchr(e, ',');
			hi[n] = d && (!c || d < c) ? atoi(d + 1) : lo[n]; n++;
			e = c ? c + 1 : 0;
		}
	}
	for (int i = 0; i < n; i++) if ((int)frame_no >= lo[i] && (int)frame_no <= hi[i]) return 1;
	return 0;
}
/* NATIV_GX2_TEX_POOL_MB (a game's pack; 0, the default: none): that much of the heap taken at the first GPU allocation, while it is
 * still whole, and handed out as a buddy allocator's blocks -- 1 to 16 MB, each a power of two, a freed one joining its free twin
 * again -- to the surfaces of 1 MB and more (textures, render targets). In the default heap those came and went in every size and
 * broke it up: Angry Birds Trilogy had 100+ MB free in blocks of 4-8 MB and no 8 MB one for a 2048x2048 texture, its menu white
 * and the caged birds missing (2026-12-10). Full: the default heap, as before */
/* NATIV_GX2_TEX_POOL_UNIT_KB (a game's pack; default 1024): its smallest block, a power of two from 64 KB -- The Walking Dead's
 * textures, at half size (NATIV_GX2_PVR_HALF), were mostly 256 KB to 1 MB: in the default heap they filled it while the pool stood
 * half empty, 2026-12-10. The largest block stays 16 MB */
enum { PB_MAXTOP = 8, PB_MAXU = 4096 };
static uint32_t pb_unit = 1u << 20; static int pb_top = 4;
static uint8_t *pb_base; static uint32_t pb_units; static uint8_t pb_free[PB_MAXTOP + 1][PB_MAXU], pb_order[PB_MAXU];
static pthread_mutex_t pb_m = PTHREAD_MUTEX_INITIALIZER; static int pb_full;
static int pb_take(int k) {
	if (k > pb_top) return -1;
	const uint32_t n = pb_units >> k;
	for (uint32_t i = 0; i < n; i++) if (pb_free[k][i]) { pb_free[k][i] = 0; return (int)i; }
	const int j = pb_take(k + 1); if (j < 0) return -1;
	pb_free[k][2 * j + 1] = 1; return 2 * j;
}
static void *pb_alloc(uint32_t size) {
	static int inited;
	if (!inited) {
		inited = 1;
		const char *ue = getenv("NATIV_GX2_TEX_POOL_UNIT_KB"); uint32_t ukb = ue ? (uint32_t)atoi(ue) : 1024;
		if (ukb >= 64 && ukb <= 1024 && !(ukb & (ukb - 1))) { pb_unit = ukb << 10; pb_top = 0; while ((pb_unit << pb_top) < (16u << 20)) pb_top++; }
		const uint32_t per_mb = (1u << 20) / pb_unit;
		const char *e = getenv("NATIV_GX2_TEX_POOL_MB"); uint32_t mb = e ? (uint32_t)atoi(e) : 0; mb &= ~15u; if (mb * per_mb > PB_MAXU) mb = (PB_MAXU / per_mb) & ~15u;
		for (; mb >= 16 && !pb_base; mb -= 16) pb_base = (uint8_t *)MEMAllocFromDefaultHeapEx(mb << 20, 1u << 16);
		if (pb_base) { mb += 16; pb_units = mb * per_mb; for (uint32_t i = 0; i < mb / 16; i++) pb_free[pb_top][i] = 1; fprintf(stderr, "gx2: texture pool %u MB (surfaces of %u KB and more)\
", mb, pb_unit >> 10); }
	}
	if (!pb_base || size < pb_unit || size > (pb_unit << pb_top)) return 0;
	int k = 0; while ((pb_unit << k) < size) k++;
	pthread_mutex_lock(&pb_m);
	const int i = pb_take(k);
	if (i >= 0) pb_order[(uint32_t)i << k] = (uint8_t)(k + 1);
	pthread_mutex_unlock(&pb_m);
	return i < 0 ? 0 : pb_base + ((size_t)(uint32_t)i << k) * pb_unit;
}
static int pb_release(void *p) {   /* (1: it was the pool's, given back) */
	if (!pb_base || (uint8_t *)p < pb_base || (uint8_t *)p >= pb_base + (size_t)pb_units * pb_unit) return 0;
	uint32_t u = (uint32_t)(((uint8_t *)p - pb_base) / pb_unit);
	pthread_mutex_lock(&pb_m);
	int k = pb_order[u] - 1; pb_order[u] = 0;
	if (k >= 0) {
		uint32_t i = u >> k;
		while (k < pb_top && pb_free[k][i ^ 1u]) { pb_free[k][i ^ 1u] = 0; i >>= 1; k++; }
		pb_free[k][i] = 1;
	}
	pthread_mutex_unlock(&pb_m);
	return 1;
}
static void *gpu_alloc(uint32_t size, uint32_t align) { void *p = MEMAllocFromDefaultHeapEx(size, align); if (p) memset(p, 0, size); return p; }
static void *gpu_alloc_big(uint32_t size, uint32_t align) {   /* (textures and render targets: the pool first) */
	void *p = align <= (1u << 16) ? pb_alloc(size) : 0;
	if (p) { memset(p, 0, size); return p; }
	if (pb_base && size >= pb_unit) pb_full = 1;
	return gpu_alloc(size, align);
}
static void gpu_free(void *p) { if (p && !pb_release(p)) MEMFreeToDefaultHeap(p); }
#ifndef NATIV_HEAPGUARD
#define MEMFreeToDefaultHeap(p) gpu_free(p)   /* (from here on every free knows the pool's blocks) */
#endif
static inline uint32_t bswap(uint32_t v) { return __builtin_bswap32(v); }

/* Latte's near and far planes: off (depth clamped, not clipped, as gfx_soft.c and gfx_gpu.c). NATIV_GX2_ZCLIP=1: on (diagnosis --
 * God of War II's close-up of Kratos came out whole at one moment and not another with them on) */
static int dbg_zclip = -1;   /* (the debug keys toggle it: L+R+A) */
static BOOL zclip_on(void) { if (dbg_zclip < 0) { const char *e = getenv("NATIV_GX2_ZCLIP"); dbg_zclip = e && *e == '1'; } return dbg_zclip ? TRUE : FALSE; }
/* ---------------------------------------------------------------- the arena: per-draw GPU memory, a ring */
static uint32_t ARENA_SIZE = 40u << 20;   /* NATIV_GX2_ARENA_MB: another size (diagnosis) */
static uint8_t *arena;
static uint64_t a_head, a_tail;
static uint32_t a_tail32;   /* (a_tail's low word, for the game's side to read without the lock: arena_alloc) */   /* bytes handed out / handed back since the start (positions mod ARENA_SIZE) */
static pthread_mutex_t q_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cv = PTHREAD_COND_INITIALIZER, space_cv = PTHREAD_COND_INITIALIZER;
static int want_space;
static int space_waiters, q_waiting;   /* (threads in pthread_cond_wait(&space_cv): the main thread wakes them per command only when there are any -- a broadcast a command, ~500 a frame, before) */
static void *arena_alloc(uint32_t n) {   /* (game thread) 256-aligned; waits for the GPU when the ring is full */
	const char *was_at = gx2_worker_at; (void)was_at;
	n = (n + 255) & ~255u;
	if (n > ARENA_SIZE / 2) return 0;
	{	/* (the usual case, without the lock the main thread takes ~900 times a frame: only this thread moves a_head) */
		const uint32_t pos = (uint32_t)(a_head % ARENA_SIZE), skip = pos + n > ARENA_SIZE ? ARENA_SIZE - pos : 0;
		const uint32_t used = (uint32_t)a_head - __atomic_load_n(&a_tail32, __ATOMIC_ACQUIRE);
		if (ARENA_SIZE - used >= skip + n) { a_head += skip; void *p = arena + a_head % ARENA_SIZE; a_head += n; return p; }
	}
	pthread_mutex_lock(&q_m);
	for (;;) {
		uint32_t pos = (uint32_t)(a_head % ARENA_SIZE), skip = pos + n > ARENA_SIZE ? ARENA_SIZE - pos : 0;
		if (ARENA_SIZE - (a_head - a_tail) >= (uint64_t)skip + n) { a_head += skip; break; }
		want_space = 1; pthread_cond_signal(&q_cv);
		{ const uint64_t t = tnow(); space_waiters++; pthread_cond_wait(&space_cv, &q_m); space_waiters--; pg.arena_wait += tnow() - t; }
	}
	void *p = arena + a_head % ARENA_SIZE; a_head += n;
	pthread_mutex_unlock(&q_m);
	return p;
}

/* ---------------------------------------------------------------- the command queue (game thread -> main thread) */
enum { C_SCENE = 1, C_DRAW, C_END, C_PRESENT, C_DEPTHTEX, C_TEXCOPY, C_TARGCOPY };
typedef struct { GX2Surface src; GX2Surface *dst; } TexCopyRec;   /* (src by value: its image is handed back a few frames later) */   /* C_TEXCOPY: a BC texture's linear staging copy into its tiled surface, by the GPU */
typedef struct { int type; void *p; uint64_t head; } Cmd;
#define QN 16384
static Cmd q[QN]; static uint32_t q_w, q_r;
static void push(int type, void *p) {
	if (q_w - __atomic_load_n(&q_r, __ATOMIC_ACQUIRE) >= QN) {
		pthread_mutex_lock(&q_m);
		while (q_w - q_r >= QN) { pthread_cond_signal(&q_cv); space_waiters++; pthread_cond_wait(&space_cv, &q_m); space_waiters--; }
		pthread_mutex_unlock(&q_m);
	}
	/* (lock-free: this thread alone moves q_w; the main thread is woken only when it sleeps, its flag and q_w checked across a fence) */
	q[q_w % QN] = (Cmd){ type, p, a_head }; __atomic_store_n(&q_w, q_w + 1, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&q_waiting, __ATOMIC_RELAXED)) { pthread_mutex_lock(&q_m); pthread_cond_signal(&q_cv); pthread_mutex_unlock(&q_m); }
}

/* ---------------------------------------------------------------- render targets and depth buffers */
typedef struct { uint32_t addr, w, h; GX2Texture tex; GX2ColorBuffer cb; int fresh; int drawn; uint32_t used; } Target;   /* drawn: rendered to since its texture's caches were last invalidated */
typedef struct { uint32_t addr, w, h; Target *t; void *img; GX2Texture tex; GX2ColorBuffer cb; int copy_tex; uint32_t copy_scene; } TargetAlias;
typedef struct { uint32_t key, w, h; GX2DepthBuffer db; GX2Texture tex; uint32_t conv_scene; uint32_t used; } Depth;   /* tex: its depth as a texture (R = depth, X8U24's reading), made from db when a draw samples it */
#define NTARGETS 64
static Target targets[NTARGETS]; static int ntargets;
static Depth depths[NTARGETS]; static int ndepths;
/* NATIV_GX2_SCALE=<from>:<to>[,<from2>:<to2>...] (a game's pack): colour targets and depth buffers <from> pixels wide are made
 * <to> wide, their height in proportion, and the draws' viewport and scissor scaled to match. The game's sizes are kept as the
 * targets' own (t->w, t->h): lookups, texture matching and the copy to a larger texture go by them, and that copy stretches the
 * small picture back, so the game's texture coordinates still hold. For a 3D pass bound by pixels (Persona 4 Golden's 840x476,
 * 2026-12-07) or an oversized shadow map (1024:512). Programs reading the window position see the small target's pixels */
static uint32_t scaled(uint32_t w, uint32_t v) {   /* a dimension v of a target w wide, as made */
	static int n = -1, from[8], to[8];
	if (n < 0) {
		n = 0;
		const char *e = getenv("NATIV_GX2_SCALE");
		while (e && *e && n < 8) {
			char *x = 0;
			int f = (int)strtoul(e, &x, 10);
			int t = f && x && *x == ':' ? (int)strtoul(x + 1, &x, 10) : 0;
			if (f && t >= 64 && t < f) {
				from[n] = f; to[n] = t; n++;
				fprintf(stderr, "gx2: %d-wide targets drawn %d wide (NATIV_GX2_SCALE)\n", f, t);
			}
			while (x && *x && *x != ',') x++;
			e = x && *x == ',' ? x + 1 : 0;
		}
	}
	for (int i = 0; i < n; i++) if (w == (uint32_t)from[i]) return (v * (uint32_t)to[i] + (uint32_t)from[i] / 2u) / (uint32_t)from[i];
	return v;
}
/* (2026-12-09) targets and depth buffers neither drawn to nor sampled for TARGET_IDLE frames freed, their slots reused: a game that
 * makes its render targets at new sizes (Hotline Miami, at each respawn: 11 targets, then 33) filled the console's heap with
 * dead ones -- its largest block from 64 MB to 2 MB, then its textures drawn white. Ten seconds on, no queued command or GPU
 * read still holds one; one sampled again later is made again, cleared */
#define TARGET_IDLE 300u
static void targets_sweep(void) {
	static uint32_t last; if (frame_no - last < 30u) return; last = frame_no;
	uint32_t nt = 0, nd = 0;
	for (int i = 0; i < ntargets; i++) { Target *t = &targets[i];
		if (t->tex.surface.image && frame_no - t->used > TARGET_IDLE) { gpu_free(t->tex.surface.image); memset(t, 0, sizeof *t); nt++; } }
	for (int i = 0; i < ndepths; i++) { Depth *d = &depths[i];
		if (d->db.surface.image && frame_no - d->used > TARGET_IDLE) { gpu_free(d->db.surface.image); if (d->tex.surface.image) gpu_free(d->tex.surface.image); memset(d, 0, sizeof *d); nd++; } }
	if (nt || nd) fprintf(stderr, "gx2: %u targets and %u depth buffers unused for 10 s freed\n", nt, nd);
}
static Target *get_target(uint32_t addr, uint32_t w, uint32_t h) {
	for (int i = 0; i < ntargets; i++) if (targets[i].addr == addr && targets[i].w == w && targets[i].h == h && targets[i].tex.surface.image) { targets[i].used = frame_no; return &targets[i]; }
	targets_sweep();
	Target *t = 0;
	for (int i = 0; i < ntargets && !t; i++) if (!targets[i].tex.surface.image) t = &targets[i];   /* (a slot targets_sweep freed) */
	if (!t) { if (ntargets == NTARGETS) return 0; t = &targets[ntargets++]; }
	memset(t, 0, sizeof *t);
	GX2Surface *s = &t->tex.surface;
	s->dim = GX2_SURFACE_DIM_TEXTURE_2D; s->width = scaled(w, w); s->height = scaled(w, h); s->depth = 1; s->mipLevels = 1;
	s->format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; s->aa = GX2_AA_MODE1X;
	s->use = GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER; s->tileMode = GX2_TILE_MODE_DEFAULT;
	GX2CalcSurfaceSizeAndAlignment(s);
	s->image = gpu_alloc_big(s->imageSize, s->alignment);
	if (!s->image) { fprintf(stderr, "gx2: no memory for a %ux%u target\n", w, h); memset(t, 0, sizeof *t); return 0; }
	DCFlushRange(s->image, s->imageSize);
	t->tex.viewNumMips = 1; t->tex.viewNumSlices = 1;
	t->tex.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
	GX2InitTextureRegs(&t->tex);
	t->cb.surface = *s; t->cb.viewNumSlices = 1;
	GX2InitColorBufferRegs(&t->cb);
	t->addr = addr; t->w = w; t->h = h; t->fresh = 1; t->used = frame_no;
	if (log_on()) fprintf(stderr, "gx2: target %#x %ux%u\n", addr, w, h);
	return t;
}
static Depth *get_depth(uint32_t key, uint32_t w, uint32_t h) {
	for (int i = 0; i < ndepths; i++) if (depths[i].key == key && depths[i].w == w && depths[i].h == h && depths[i].db.surface.image) { depths[i].used = frame_no; return &depths[i]; }
	targets_sweep();
	Depth *d = 0;
	for (int i = 0; i < ndepths && !d; i++) if (!depths[i].db.surface.image) d = &depths[i];
	if (!d) { if (ndepths == NTARGETS) return 0; d = &depths[ndepths++]; }
	memset(d, 0, sizeof *d);
	GX2Surface *s = &d->db.surface;
	s->dim = GX2_SURFACE_DIM_TEXTURE_2D; s->width = scaled(w, w); s->height = scaled(w, h); s->depth = 1; s->mipLevels = 1;
	s->format = GX2_SURFACE_FORMAT_UNORM_R24_X8; s->aa = GX2_AA_MODE1X;   /* (0x011: D24S8 as a depth buffer, R24X8 as a texture) */
	s->use = GX2_SURFACE_USE_DEPTH_BUFFER | GX2_SURFACE_USE_TEXTURE; s->tileMode = GX2_TILE_MODE_DEFAULT;
	GX2CalcSurfaceSizeAndAlignment(s);
	s->image = gpu_alloc_big(s->imageSize, s->alignment);
	if (!s->image) { memset(d, 0, sizeof *d); return 0; }
	d->db.viewNumSlices = 1; d->db.depthClear = 1.0f;
	GX2InitDepthBufferRegs(&d->db);
	GX2InitDepthBufferHiZEnable(&d->db, FALSE);
	GX2Surface *ts = &d->tex.surface;
	*ts = *s; ts->use = GX2_SURFACE_USE_TEXTURE;
	ts->image = gpu_alloc_big(ts->imageSize, ts->alignment);
	d->tex.viewNumMips = 1; d->tex.viewNumSlices = 1;
	d->tex.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_R, GX2_SQ_SEL_R, GX2_SQ_SEL_1);
	GX2InitTextureRegs(&d->tex);
	d->key = key; d->w = w; d->h = h; d->used = frame_no;
	return d;
}

/* ---------------------------------------------------------------- textures (level 0, as RGBA8) */
typedef struct { uint32_t data, format, w, h, palette, sig; uint32_t checked; GX2Texture tex; uint32_t gen, inv_gen; GX2Texture tex_srgb; uint32_t srgb_gen; int r8; void *img[3]; int bc; int u16; uint32_t span, scan_at, scan_h[32]; uint8_t scan_ok; uint8_t half; uint8_t cube; uint32_t used_ms; GX2Surface stage; int cpu_tiled; } Tex;   /* stage: a BC texture's linear copy, the GPU copying it into the tiled one (C_TEXCOPY) */   /* bc: 8 or 16 -- a UBC1/2/3 texture kept as BC1/2/3, its blocks copied */   /* r8: a linear U8 texture kept as UNORM_R8, its rows copied as they are */   /* tex_srgb: tex seen as SRGB_R8_G8_B8_A8 (srgb_hw), made again when gen moves on */   /* gen: uploads (game thread); inv_gen: the main thread's last invalidation of it */
#define NTEX 1024
static Tex texs[NTEX]; static int ntex, tex_next;
static uint32_t gx_tex_leftout;   /* (textures that found no memory, all of them: note_once says only the first) */
static void tex_mem_report(void) {   /* the textures' share, and what's free in all: blocks taken largest first (16 MB down to 1 MB), counted, then freed */
		uint32_t n = 0, tb = 0, big4 = 0; for (int i = 0; i < ntex; i++) if (texs[i].data) { n++; const uint32_t sz = texs[i].tex.surface.imageSize; tb += texs[i].img[1] ? 3u * sz : sz; if (texs[i].stage.image) tb += texs[i].stage.imageSize; }
		static int on = -1; if (on < 0) on = getenv("NATIV_GX2_MEM_REPORT") != 0;   /* (the free count takes all the heap for a moment: asked for only) */
		if (!on) { fprintf(stderr, "  memory: %u textures, %u MB; textures without memory so far %u%s\n", n, tb >> 20, gx_tex_leftout, pb_base ? " (texture pool on)" : ""); return; }
		void *held[96]; int nh = 0; uint32_t freeb = 0;
		for (uint32_t sz = 16u << 20; sz >= (1u << 20) && nh < 96; ) { void *q = MEMAllocFromDefaultHeapEx(sz, 64); if (q) { held[nh++] = q; freeb += sz; if (sz >= (4u << 20)) big4++; } else sz >>= 1; }
		while (nh) MEMFreeToDefaultHeap(held[--nh]);
		fprintf(stderr, "  memory: %u textures, %u MB; free in 1 MB+ blocks %u MB (%u of them 4 MB+); textures without memory so far %u\n", n, tb >> 20, freeb >> 20, big4, gx_tex_leftout);
}
static GX2Texture dummy_tex;
static uint32_t tex_sig(const GfxTexture *t) {   /* 16 samples of 16 bytes over the texture's bytes, and its palette's first 64 */
	static uint32_t nsamp;
	if (!nsamp) { const char *e = getenv("NATIV_GX2_TEX_SAMPLES"); int v = e && *e ? atoi(e) : 16; nsamp = (uint32_t)(v < 4 ? 4 : v > 64 ? 64 : v); }
	uint32_t bpp = (uint32_t)gfx_texture_bpp(t), span = bpp ? bpp * t->width * t->height : (uint32_t)t->width * t->height;
	if (!span) span = 16;
	uint32_t h = 2166136261u;
	/* (2026-12-05) NATIV_GX2_TEX_FULL_PAL=1 (a game's pack: Persona 4 Golden's text): paletted and one-byte textures (P4, P8, U8 --
	 * font atlases the game writes glyphs into as it goes) hashed whole, a change anywhere seen; the samples below cover under 1 %
	 * of a page and a new glyph can fall between them, the old picture staying on the GPU */
	static int full = -1; if (full < 0) { const char *e = getenv("NATIV_GX2_TEX_FULL_PAL"); full = e && *e == '1'; fprintf(stderr, "gx2: paletted textures' change detection: %s\n", full ? "every byte (NATIV_GX2_TEX_FULL_PAL)" : "samples"); }
	const uint32_t base = t->format & 0xff000000u;
	if (base == 0x90000000u) return h ^ (uint32_t)frame_no;   /* video frame buffers update every frame: never skip on 16-sample collision */
	if (full && (base == 0x94000000u || base == 0x95000000u || base == 0x00000000u)) {
		uint32_t w = t->width, ht = t->height;
		if (((t->u_mode >> 4) & 3) == 1) { uint32_t p = 1; while (p < w) p <<= 1; w = p; p = 1; while (p < ht) p <<= 1; ht = p; }
		else w = (t->format & 0xfff) ? (t->format & 0xfff) : (w + 7) & ~7u;
		const uint32_t bytes = base == 0x94000000u ? w * ht / 2 : w * ht;
		for (uint32_t off = 0; off + 4 <= bytes; off += 4) h = (h ^ RD32(t->data + off)) * 16777619u;
		if (t->palette) for (int j = 0; j < (base == 0x95000000u ? 256 : 16); j++) h = (h ^ RD32(t->palette + 4 * j)) * 16777619u;
		return h;
	}
	for (uint32_t k = 0; k < nsamp; k++) {
		uint32_t off = (uint32_t)((uint64_t)span * k / nsamp) & ~3u;
		for (int j = 0; j < 4; j++) h = (h ^ RD32(t->data + off + 4 * j)) * 16777619u;
	}
	if (t->palette) for (int j = 0; j < 16; j++) h = (h ^ RD32(t->palette + 4 * j)) * 16777619u;
	return h;
}
static void vc_retire(void *buf, uint32_t bytes);   /* (below, with the vertex cache) */
/* the BC textures' tiling: 1D (TILED_1D_THIN1) -- with GX2's default (2D, its bank and pipe swizzle) the console showed the
 * textures in scattered black and misplaced blocks, Cemu didn't (2026-11-30). NATIV_GX2_BC_TILE=<GX2TileMode number> picks another */
static GX2TileMode bc_tile_mode(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_BC_TILE"); v = e && *e ? atoi(e) : (int)GX2_TILE_MODE_TILED_1D_THIN1; } return (GX2TileMode)v; }
static uint32_t scan_slice(const Tex *e, uint32_t k) {   /* (tex_scan's hash of a texture's 32nd part k) */
	const uint32_t sl = (e->span / 32u) & ~3u; const uint32_t *p = (const uint32_t *)G(e->data + k * sl); uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < sl / 4; i++) h = (h ^ p[i]) * 16777619u;
	return h;
}
static int32_t scan_budget(void) { static int32_t b = -1; if (b < 0) { const char *e = getenv("NATIV_GX2_TEX_SCAN_KB"); b = (e && *e ? atoi(e) : 0) << 10; } return b; }
static void scan_base(Tex *e) {   /* (after an upload: the bytes it took, which tex_scan compares with) */
	if (!scan_budget() || !e->span || e->span < 4096) return;
	for (uint32_t k = 0; k < 32; k++) e->scan_h[k] = scan_slice(e, k);
	e->scan_at = 0; e->scan_ok = 1;
}
/* PVRTC textures (no such GPU format: decoded to RGBA8, four or eight times their size) of at least NATIV_GX2_PVR_HALF texels wide
 * kept at half size, from their own second mip level -- nothing more decoded, a quarter of the memory. A game's pack turns it on: The
 * Walking Dead's 1024x1024 character textures ran the heap dry, drawn white, then a shader's translation found no memory, 2026-12-10 */
static uint32_t pvr_half_min(void) { static uint32_t v = 1; if (v == 1) { const char *e = getenv("NATIV_GX2_PVR_HALF"); v = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 0; } return v; }
/* NATIV_GX2_RGBA_TILE=1 (a game's pack): textures decoded to RGBA8 (PVRTC and the like, no GPU format of their own) kept tiled --
 * 1D thin, 8x8 texels a micro tile, as the BC ones -- instead of linear: the texture unit reads a linear one row by row, a cache miss
 * a texel going down. The Walking Dead's GPU took 57-102 ms a frame for ~450 draws, 2026-12-10. Video frames stay linear */
static int rgba_tile_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_RGBA_TILE"); v = e && *e == '1'; } return v; }
static void tile32(const GX2Surface *s, const uint32_t *src, uint32_t w, uint32_t h, uint32_t src_pitch) {   /* (linear RGBA8 rows into the
	 * 1D thin surface: micro tiles row by row at the surface's pitch, each tile's texels in AddrLib's 32-bit order x0 x1 y0 x2 y1 y2) */
	uint32_t *img = (uint32_t *)s->image; const uint32_t tpr = s->pitch / 8u, n = s->imageSize / 4u;
	for (uint32_t y = 0; y < h; y++) {
		const uint32_t y0 = y & 1, y1 = (y >> 1) & 1, y2 = (y >> 2) & 1, trow = (y >> 3) * tpr;
		const uint32_t *r = src + (size_t)y * src_pitch;
		for (uint32_t x = 0; x < w; x++) {
			const uint32_t pix = (x & 1) | ((x >> 1) & 1) << 1 | y0 << 2 | ((x >> 2) & 1) << 3 | y1 << 4 | y2 << 5;
			const uint32_t off = (trow + (x >> 3)) * 64u + pix;
			if (off < n) img[off] = r[x];
		}
	}
}
static uint8_t *lin_scratch; static size_t lin_cap;   /* (a tiled texture's linear RGBA8 before tile32: one buffer, kept) */
static uint8_t *lin_buf(size_t need) {
	if (need > lin_cap) { if (lin_scratch) gpu_free(lin_scratch); lin_scratch = (uint8_t *)gpu_alloc_big((uint32_t)need, 256); lin_cap = lin_scratch ? need : 0; }
	return lin_scratch;
}
static int u16_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_U16"); v = e && *e == '1'; } return v; }
static void tex_upload(Tex *e, const GfxTexture *t) {
	const uint64_t t0 = tnow();
	GX2Surface *s = &e->tex.surface;
	if (e->bc) {   /* UBC1/2/3: the guest's 4x4 blocks in row order (gfx_texture_blocks), each row at the surface's pitch -- in blocks */
		const uint32_t nbx = ((uint32_t)t->width + 3u) / 4u, nby = ((uint32_t)t->height + 3u) / 4u, rowb = nbx * (uint32_t)e->bc;
		uint8_t *tmp = (uint8_t *)malloc((size_t)rowb * nby);
		if (!tmp) return;
		gfx_texture_blocks(t, tmp);
		if (s->tileMode == GX2_TILE_MODE_TILED_1D_THIN1 && !getenv("NATIV_GX2_BC_GPUCOPY")) {
			/* tiled here, by the CPU: 1D thin tiling is 8x8 elements (blocks) a micro tile, the tiles row by row at the surface's pitch
			 * (in blocks), each tile's elements in the order of their coordinates' bits (AddrLib's ComputePixelIndexWithinMicroTile:
			 * 64-bit elements x0 y0 x1 x2 y1 y2, 128-bit y0 x0 x1 x2 y1 y2). GX2CopySurface from a linear staging surface left the
			 * console's BC textures with blocks missing and out of place, whatever the tiling (2026-11-30); NATIV_GX2_BC_GPUCOPY=1: that */
			const uint32_t eb = (uint32_t)e->bc, tpr = s->pitch / 8u;
			uint8_t *img = (uint8_t *)s->image;
			for (uint32_t by = 0; by < nby; by++)
				for (uint32_t bx = 0; bx < nbx; bx++) {
					const uint32_t x0 = bx & 1, x1 = (bx >> 1) & 1, x2 = (bx >> 2) & 1, y0 = by & 1, y1 = (by >> 1) & 1, y2 = (by >> 2) & 1;
					const uint32_t pix = eb == 8 ? (x0 | y0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5) : (y0 | x0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5);
					const size_t off = ((size_t)(by >> 3) * tpr + (bx >> 3)) * 64u * eb + (size_t)pix * eb;
					if (off + eb <= s->imageSize) memcpy(img + off, tmp + ((size_t)by * nbx + bx) * eb, eb);
				}
			free(tmp);
			GX2_DC_STORE(s->image, s->imageSize);
			e->cpu_tiled = 1;
			e->gen++;
			pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)rowb * nby;
			return;
		}
		/* into the LINEAR staging surface, then the GPU copies it into the tiled one: the console's GPU hung sampling a BC texture kept
		 * linear (Cemu didn't mind, 2026-11-30) */
		GX2Surface *st = &e->stage;
		st->image = gpu_alloc_big(st->imageSize, st->alignment);
		if (!st->image) { free(tmp); return; }
		for (uint32_t y = 0; y < nby; y++) memcpy((uint8_t *)st->image + (size_t)y * st->pitch * (uint32_t)e->bc, tmp + (size_t)y * rowb, rowb);
		free(tmp);
		GX2_DC_STORE(st->image, st->imageSize);
		TexCopyRec *cr = (TexCopyRec *)arena_alloc(sizeof *cr);
		if (cr) { cr->src = *st; cr->dst = s; push(C_TEXCOPY, cr); }
		vc_retire(st->image, 0); st->image = 0;   /* (freed VC_AGE frames on, once the GPU has copied it) */
		e->gen++;
		pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)rowb * nby;
		return;
	}
	if (e->cube) {   /* 6-face RGBA8 cube map (+X -X +Y -Y +Z -Z): tiled 1D thin1 via tile32 for real Wii U Latte hardware */
		const uint32_t fw = t->width, fh = t->height;
		const uint32_t slice_bytes = s->imageSize / 6u;
		uint8_t *buf = (uint8_t *)malloc((size_t)fw * fh * 4u);
		if (!buf) return;
		const int tiled = s->tileMode != GX2_TILE_MODE_LINEAR_ALIGNED;
		for (int f = 0; f < 6; f++) {
			GfxTexture ft; gfx_texture_face(t, f, &ft);
			gfx_decode_texture_rgba8(&ft, buf);
			uint8_t *dst = (uint8_t *)s->image + (size_t)f * slice_bytes;
			if (tiled) {
				GX2Surface fs = *s; fs.depth = 1; fs.image = dst; fs.imageSize = slice_bytes;
				tile32(&fs, (const uint32_t *)buf, fw, fh, fw);
			} else {
				for (uint32_t y = 0; y < fh; y++) memcpy(dst + (size_t)y * s->pitch * 4u, buf + (size_t)y * fw * 4u, (size_t)fw * 4u);
			}
		}
		free(buf);
		GX2_DC_STORE(s->image, s->imageSize);
		e->gen++;
		pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)fw * fh * 4u * 6u;
		return;
	}
	if (e->u16) {   /* the guest's 16-bit texels in row order straight into the surface (its component map places them) */
		gfx_texture_texels16(t, (uint16_t *)s->image, s->pitch);
		GX2_DC_STORE(s->image, s->imageSize);
		e->gen++;
		pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)t->width * t->height * 2;
		return;
	}
	if (e->r8) {   /* (a video's planes: Bink's 960x544 Y and its two chroma planes every frame -- 56 ms a frame through the RGBA8 decode on
		 * the console, 2026-11-30) the guest's rows straight into the R8 surface */
		const uint32_t stride = (t->format & 0xfffu) ? (t->format & 0xfffu) : ((uint32_t)t->width + 7u) & ~7u;
		/* three images in turn: the GPU may still be reading the last one or two frames' (the present doesn't wait for it) */
		if (!e->img[1]) { e->img[0] = s->image; e->img[1] = gpu_alloc_big(s->imageSize, s->alignment); e->img[2] = gpu_alloc_big(s->imageSize, s->alignment); }
		if (e->img[1] && e->img[2]) s->image = e->img[(e->gen + 1u) % 3u];
		for (uint32_t y = 0; y < t->height; y++) memcpy((uint8_t *)s->image + (size_t)y * s->pitch, G(t->data + y * stride), t->width);
		GX2_DC_STORE(s->image, s->imageSize);
		e->gen++;
		pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)t->width * t->height;
		return;
	}
	/* (three images only for textures up to 4 MB -- video frames and the like: Angry Birds Trilogy's 2048x2048 atlases, written
	 * again after their first upload while loading, took 48 MB each and left the menu white, 2026-12-10. With NATIV_GX2_TRIPLE_MAX_MB bigger ones are
	 * written in place: a draw still queued may see the new image a frame early) */
	static uint32_t tri_max = 1; if (tri_max == 1) { const char *v = getenv("NATIV_GX2_TRIPLE_MAX_MB"); tri_max = v && atoi(v) > 0 ? (uint32_t)atoi(v) << 20 : ~0u; }   /* (a game's pack: NATIV_GX2_TRIPLE_MAX_MB=4) */
	if (e->gen > 0 && e->tex.surface.format == GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8 && (e->img[1] || s->imageSize <= tri_max)) {
		if (!e->img[1]) { e->img[0] = s->image; e->img[1] = gpu_alloc_big(s->imageSize, s->alignment); e->img[2] = gpu_alloc_big(s->imageSize, s->alignment); }
		if (e->img[1] && e->img[2]) { s->image = e->img[(e->gen + 1u) % 3u]; GX2InitTextureRegs(&e->tex); }
	}
	if ((t->format & 0xff000000u) == 0x90000000u && s->tileMode == GX2_TILE_MODE_LINEAR_ALIGNED) {
		const uint32_t w = t->width ? t->width : 1, h = t->height ? t->height : 1;
		const uint32_t st = (t->format & 0xfffu) ? (t->format & 0xfffu) : ((w + 7u) & ~7u);
		const uint32_t sw = (t->format >> 12) & 7u;
		const uint8_t *Y = G(t->data), *C = G(t->data + st * h);
		const int uv_swap = !(sw & 1u), full = sw >= 2u;
		static int lut_init;
		static int32_t ly[2][256], lrv[2][256], lgu[2][256], lgv[2][256], lbu[2][256];
		if (!lut_init) {
			for (int m = 0; m < 2; m++) {
				int ky = m ? 256 : 298, oy = m ? 0 : 16;
				int rv = m ? 359 : 409, gu = m ? 88 : 100, gv = m ? 183 : 208, bu = m ? 454 : 516;
				for (int i = 0; i < 256; i++) {
					ly[m][i] = (i - oy) * ky + 128;
					lrv[m][i] = rv * (i - 128);
					lgu[m][i] = gu * (i - 128);
					lgv[m][i] = gv * (i - 128);
					lbu[m][i] = bu * (i - 128);
				}
			}
			lut_init = 1;
		}
		const int32_t *py = ly[full], *prv = lrv[full], *pgu = lgu[full], *pgv = lgv[full], *pbu = lbu[full];
		for (uint32_t y = 0; y < h; y++) {
			const uint8_t *yr = Y + (size_t)y * st, *cr = C + (size_t)(y >> 1) * st;
			uint32_t *dst = (uint32_t *)((uint8_t *)s->image + (size_t)y * s->pitch * 4u);
			uint32_t x = 0;
			for (; x + 1 < w; x += 2) {
				uint8_t a = cr[x], b = cr[x + 1];
				uint8_t u = uv_swap ? b : a, v = uv_swap ? a : b;
				int32_t crv = prv[v], cguv = pgu[u] + pgv[v], cbu = pbu[u];
				int32_t y0 = py[yr[x]];
				int32_t r0 = (y0 + crv) >> 8, g0 = (y0 - cguv) >> 8, b0 = (y0 + cbu) >> 8;
				if ((uint32_t)(r0 | g0 | b0) > 255u) {
					r0 = r0 < 0 ? 0 : r0 > 255 ? 255 : r0; g0 = g0 < 0 ? 0 : g0 > 255 ? 255 : g0; b0 = b0 < 0 ? 0 : b0 > 255 ? 255 : b0;
				}
				dst[x] = ((uint32_t)r0 << 24) | ((uint32_t)g0 << 16) | ((uint32_t)b0 << 8) | 0xffu;
				int32_t y1 = py[yr[x + 1]];
				int32_t r1 = (y1 + crv) >> 8, g1 = (y1 - cguv) >> 8, b1 = (y1 + cbu) >> 8;
				if ((uint32_t)(r1 | g1 | b1) > 255u) {
					r1 = r1 < 0 ? 0 : r1 > 255 ? 255 : r1; g1 = g1 < 0 ? 0 : g1 > 255 ? 255 : g1; b1 = b1 < 0 ? 0 : b1 > 255 ? 255 : b1;
				}
				dst[x + 1] = ((uint32_t)r1 << 24) | ((uint32_t)g1 << 16) | ((uint32_t)b1 << 8) | 0xffu;
			}
			if (x < w) {
				uint8_t a = cr[x & ~1u], b = cr[(x & ~1u) + 1];
				uint8_t u = uv_swap ? b : a, v = uv_swap ? a : b;
				int32_t yy = py[yr[x]];
				int32_t r = (yy + prv[v]) >> 8, g = (yy - pgu[u] - pgv[v]) >> 8, bl = (yy + pbu[u]) >> 8;
				r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; bl = bl < 0 ? 0 : bl > 255 ? 255 : bl;
				dst[x] = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)bl << 8) | 0xffu;
			}
		}
		GX2_DC_STORE(s->image, s->imageSize);
		e->gen++;
		pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)w * h * 4;
		return;
	}
	/* (rows at the surface's pitch already: decoded in place -- a temporary the texture's size, 16 MB for a 2048x2048 one, broke the
	 * heap up a little more at every upload; Angry Birds Trilogy ran out of large blocks over a few levels, 2026-12-10) */
	if (e->half == 2) {   /* (NATIV_GX2_PVR_HALF, no mip levels: decoded whole into one buffer kept for these -- a temporary the size of
		 * each would break the heap up again -- then each 2x2 averaged into the half-size surface) */
		static uint8_t *pvr_scratch; static size_t pvr_cap;
		const size_t need = (size_t)t->width * t->height * 4u;
		if (need > pvr_cap) { if (pvr_scratch) gpu_free(pvr_scratch); pvr_scratch = (uint8_t *)gpu_alloc_big((uint32_t)need, 256); pvr_cap = pvr_scratch ? need : 0; }
		if (!pvr_scratch) return;
		gfx_decode_texture_rgba8(t, pvr_scratch);
		const uint32_t sw = t->width, hw = s->width, hh = s->height;
		const int tiled = s->tileMode != GX2_TILE_MODE_LINEAR_ALIGNED;
		uint8_t *lin = tiled ? lin_buf((size_t)hw * hh * 4u) : 0;
		if (tiled && !lin) return;
		for (uint32_t y = 0; y < hh; y++) {
			const uint8_t *r0 = pvr_scratch + (size_t)(2u * y) * sw * 4u, *r1 = r0 + (size_t)sw * 4u;
			uint8_t *d = tiled ? lin + (size_t)y * hw * 4u : (uint8_t *)s->image + (size_t)y * s->pitch * 4u;
			for (uint32_t x = 0; x < hw; x++, r0 += 8, r1 += 8, d += 4)
				for (int k = 0; k < 4; k++) d[k] = (uint8_t)((r0[k] + r0[k + 4] + r1[k] + r1[k + 4] + 2u) >> 2);
		}
		if (tiled) tile32(s, (const uint32_t *)lin, hw, hh, hw);
		GX2_DC_STORE(s->image, s->imageSize);
		e->gen++;
		pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)hw * hh * 4;
		return;
	}
	GfxTexture lv; if (e->half) { gfx_texture_level(t, 1, &lv); t = &lv; }   /* (its half-size level: NATIV_GX2_PVR_HALF) */
	if (s->tileMode != GX2_TILE_MODE_LINEAR_ALIGNED) {   /* (NATIV_GX2_RGBA_TILE) */
		uint8_t *lin = lin_buf((size_t)t->width * t->height * 4u);
		if (!lin) return;
		gfx_decode_texture_rgba8(t, lin);
		tile32(s, (const uint32_t *)lin, t->width, t->height, t->width);
		GX2_DC_STORE(s->image, s->imageSize);
		e->gen++;
		pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)t->width * t->height * 4;
		return;
	}
	const int direct = s->pitch == t->width;
	uint8_t *buf = direct ? (uint8_t *)s->image : (uint8_t *)malloc((size_t)t->width * t->height * 4);
	if (!buf) return;
	gfx_decode_texture_rgba8(t, buf);
	{	/* (diagnosis, temporary) NATIV_TEX_DUMP=1: 32x32 P4 textures (Persona 4 Golden's glyphs) written out, decoded and raw */
		static int on = -1, n; if (on < 0) { const char *e = getenv("NATIV_TEX_DUMP"); on = e && *e == '1'; }
		if (on && n < 40 && t->width == 32 && t->height == 32 && (t->format >> 24) == 0x94) {
			char p[128]; snprintf(p, sizeof p, "fs:/vol/external01/nativ/texdump_%02d.bin", n++);
			FILE *f = fopen(p, "wb");
			if (f) { uint32_t h[6] = { t->data, t->format, t->palette, (uint32_t)(t->u_mode) | (uint32_t)t->mag_filter << 8, s->pitch, 0 }; fwrite(h, 4, 6, f);
				fwrite(G(t->data), 1, 1024, f); fwrite(G(t->palette), 1, 64, f); fwrite(buf, 1, 4096, f); fclose(f); }
		}
	}
	if (!direct) { for (uint32_t y = 0; y < t->height; y++) memcpy((uint8_t *)s->image + (size_t)y * s->pitch * 4, buf + (size_t)y * t->width * 4, (size_t)t->width * 4); free(buf); }
	GX2_DC_STORE(s->image, s->imageSize);
	e->gen++;
	pg.tex_up += tnow() - t0; pg.tex_ups++; pg.tex_up_bytes += (uint64_t)t->width * t->height * 4;
}
static void tex_free(Tex *e) {   /* (its memory back; the slot empty, data 0) */
	if (e->img[1]) { for (int k = 0; k < 3; k++) if (e->img[k]) gpu_free(e->img[k]); } else if (e->tex.surface.image) gpu_free(e->tex.surface.image);
	if (e->stage.image) gpu_free(e->stage.image);
	memset(e, 0, sizeof *e);
}
/* textures not sampled for `age` frames freed (the heap running low): they never went before, and over a long play the console's
 * heap filled with ~540 of them -- a 2 MB largest block, the console hung (2026-11-30). A draw queued that long ago is long done */
static uint32_t tex_evict(uint32_t age) {
	static int off = -1; if (off < 0) { const char *e = getenv("NATIV_GX2_EVICT"); off = e && *e == '0'; if (off) fprintf(stderr, "gx2: NATIV_GX2_EVICT=0: textures are never freed\n"); }   /* (2026-12-02: a test: three freezes came right after 150+ textures were freed at once) */
	if (off) return 0;
	uint32_t n = 0;
	for (int i = 0; i < ntex; i++) if (texs[i].data && frame_no - texs[i].checked > age) { tex_free(&texs[i]); n++; }
	return n;
}
/* NATIV_GX2_EVICT_MS (a game's pack; 0, the default: off): a new texture the full pool can't take first frees those unused for that
 * many milliseconds, and tries the pool again. The every-15-frames sweep counts presents, and a game loading a scene presents none:
 * The Walking Dead's old scene stayed, the pool full, the new one went to the heap and ran it dry -- drawn white, 2026-12-10 */
static uint32_t evict_ms_on(void) { static uint32_t v = 1; if (v == 1) { const char *e = getenv("NATIV_GX2_EVICT_MS"); v = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 0; } return v; }
static uint32_t ms_now(void) { return (uint32_t)(tnow() / 1000u); }
static uint32_t tex_evict_ms(uint32_t ms) {
	const uint32_t now = ms_now(); uint32_t n = 0;
	for (int i = 0; i < ntex; i++) if (texs[i].data && now - texs[i].used_ms > ms) { tex_free(&texs[i]); n++; }
	return n;
}
static Tex *get_tex_(const GfxTexture *t);
static Tex *get_tex(const GfxTexture *t) {
	Tex *e = get_tex_(t);
	if (e && evict_ms_on()) e->used_ms = ms_now();
	return e;
}
static Tex *get_tex_(const GfxTexture *t) {
	if (!t->data || !t->width || !t->height) return 0;
	const int is_cube = ((t->u_mode >> 4) & 3) == 3;
	Tex *e = 0;
	static int16_t tex_fast[256];
	const uint32_t th = (((t->data >> 4) ^ (t->format * 2654435761u) ^ ((uint32_t)t->width << 16) ^ (uint32_t)t->height ^ t->palette ^ (uint32_t)(is_cube << 20)) * 2654435761u) >> 24;
	const int tf = tex_fast[th] - 1;
	if (tf >= 0 && tf < ntex && texs[tf].data == t->data && texs[tf].format == t->format && texs[tf].w == t->width && texs[tf].h == t->height && texs[tf].palette == t->palette && texs[tf].cube == (uint8_t)is_cube) e = &texs[tf];
	else for (int i = 0; i < ntex; i++) if (texs[i].data == t->data && texs[i].format == t->format && texs[i].w == t->width && texs[i].h == t->height && texs[i].palette == t->palette && texs[i].cube == (uint8_t)is_cube) { e = &texs[i]; tex_fast[th] = (int16_t)(i + 1); break; }
	if (e) {
		if (e->checked != frame_no) { e->checked = frame_no; const uint64_t t0 = tnow(); uint32_t sg = tex_sig(t); pg.tex_sig += tnow() - t0; if (sg != e->sig) { e->sig = sg; tex_upload(e, t); scan_base(e); } }
		return e;
	}
	for (int i = 0; i < ntex && !e; i++) if (!texs[i].data) e = &texs[i];   /* (a slot freed by tex_evict) */
	if (!e && ntex < NTEX) e = &texs[ntex++];
	else if (!e) { e = &texs[tex_next++ % NTEX]; if (e->img[1]) { for (int k = 0; k < 3; k++) if (e->img[k]) gpu_free(e->img[k]); } else if (e->tex.surface.image) gpu_free(e->tex.surface.image); if (e->stage.image) gpu_free(e->stage.image); }   /* (full: the oldest goes -- a draw still queued may read it: rare) */
	memset(e, 0, sizeof *e);
	e->cube = (uint8_t)is_cube;
	GX2Surface *s = &e->tex.surface;
	s->dim = is_cube ? GX2_SURFACE_DIM_TEXTURE_CUBE : GX2_SURFACE_DIM_TEXTURE_2D; s->width = t->width; s->height = t->height; s->depth = is_cube ? 6 : 1; s->mipLevels = 1;
	{ const uint32_t b = t->format >> 24, mn = pvr_half_min();
	  if (!is_cube && mn && b >= 0x80 && b <= 0x83 && t->width >= mn && t->height >= 2) {   /* (any layout but a cube: PVRTC textures are swizzled) */
		GfxTexture lv; if (gfx_texture_levels(t) > 1) gfx_texture_level(t, 1, &lv); else lv.width = lv.height = 0;
		if (lv.width && lv.height && lv.width * 2u >= t->width && lv.height * 2u >= t->height) { e->half = 1; s->width = lv.width; s->height = lv.height; }   /* (its own level 1) */
		else { e->half = 2; s->width = t->width / 2u; s->height = t->height / 2u; } } }   /* (no mips: decoded whole into pvr_scratch, each 2x2 averaged) */
	/* U8, linear, no gamma: an R8 surface, the SWIZZLE1 mode as its component map (gfx_soft.c's table: the byte, 0 or 1 a channel) */
	e->r8 = !is_cube && (t->format & 0xff000000u) == 0 && ((t->u_mode >> 4) & 3) == 0 && !t->palette && !GFX_TEX_GAMMA(t->format) && !getenv("NATIV_GX2_NO_R8");
	/* UBC1/2/3 (DXT1/3/5) in the natural component order: BC1/2/3 surfaces the texture unit decodes -- decoded to RGBA8 they took 4-8x
	 * the memory, and GoW II's gameplay ran the host's heap dry (a calloc returned 0 in usse_get: a DSI, 2026-11-30). NATIV_GX2_NO_BC=1: decoded */
	{ const uint32_t base = t->format >> 24; e->bc = !is_cube && !e->r8 && base >= 0x85 && base <= 0x87 && !((t->format >> 12) & 7) && !getenv("NATIV_GX2_NO_BC") ? (base == 0x85 ? 8 : 16) : 0; }
	/* U4U4U4U4 kept as a 16-bit R4_G4_B4_A4 surface, its texels copied as they are and placed by the component map: decoded to
	 * RGBA8 it took twice the memory, and Angry Birds Trilogy's 2048x2048 atlases (16 MB each so) ran the heap dry -- its menu
	 * drawn white, 2026-12-10. A game's pack turns it on: NATIV_GX2_U16=1; otherwise decoded to RGBA8 as before */
	e->u16 = !is_cube && !e->r8 && !e->bc && (t->format & 0xff000000u) == 0x02000000u && !t->palette && !GFX_TEX_GAMMA(t->format) && u16_on();
	s->format = e->u16 ? GX2_SURFACE_FORMAT_UNORM_R4_G4_B4_A4 : e->r8 ? GX2_SURFACE_FORMAT_UNORM_R8 : e->bc ? (GX2SurfaceFormat)(GX2_SURFACE_FORMAT_UNORM_BC1 + ((t->format >> 24) - 0x85)) : GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; s->aa = GX2_AA_MODE1X;
	s->use = GX2_SURFACE_USE_TEXTURE; s->tileMode = e->bc ? bc_tile_mode() : (is_cube && s->width >= 8 && s->height >= 8) ? GX2_TILE_MODE_TILED_1D_THIN1 : GX2_TILE_MODE_LINEAR_ALIGNED;
	if (!is_cube && !e->bc && !e->r8 && !e->u16 && rgba_tile_on() && (t->format & 0xff000000u) != 0x90000000u && s->width >= 8 && s->height >= 8) { s->tileMode = GX2_TILE_MODE_TILED_1D_THIN1; e->cpu_tiled = 1; }   /* (NATIV_GX2_RGBA_TILE) */
	GX2CalcSurfaceSizeAndAlignment(s);
	if (evict_ms_on() && pb_base && s->alignment <= (1u << 16) && s->imageSize >= pb_unit) {   /* (NATIV_GX2_EVICT_MS: the pool, room made in it first) */
		s->image = pb_alloc(s->imageSize);
		if (!s->image) { const uint32_t nf = tex_evict_ms(evict_ms_on()); if (nf) { static int nl; if (nl < 20) { nl++; fprintf(stderr, "gx2: texture pool full: %u textures unused for %u ms freed\n", nf, evict_ms_on()); } } s->image = pb_alloc(s->imageSize); }
		if (s->image) memset(s->image, 0, s->imageSize);
	}
	if (!s->image) s->image = gpu_alloc_big(s->imageSize, s->alignment);
	if (!s->image) { gx_tex_leftout++; e->data = 0; note_once("texture left out (no memory for it: drawn white)", t->format, "format %#x %ux%u at %#x, %u bytes", t->format, t->width, t->height, t->data, s->imageSize); return 0; }
	if (e->bc) {   /* (its linear staging copy: tex_upload) */
		e->stage = *s; e->stage.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED; e->stage.image = 0; e->stage.swizzle = 0;
		GX2CalcSurfaceSizeAndAlignment(&e->stage);
		/* (its image is made for each upload and retired after the copy: kept, it doubled every BC texture's memory) */
	}
	e->tex.viewNumMips = 1; e->tex.viewNumSlices = is_cube ? 6 : 1;
	e->tex.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
	if (e->r8) {
		static const int k[8][4] = {{-1, 0, 0, 1}, {-1, 0, 0, 0}, {-1, 1, 1, 1}, {-1, -1, -1, -1}, {-1, -1, -1, 0}, {-1, -1, -1, 1}, {0, 0, 0, -1}, {1, 1, 1, -1}};
		const int sw = (int)((t->format >> 12) & 7); uint32_t sel[4];
		for (int i = 0; i < 4; i++) sel[i] = k[sw][i] < 0 ? GX2_SQ_SEL_R : k[sw][i] > 0 ? GX2_SQ_SEL_1 : GX2_SQ_SEL_0;
		e->tex.compMap = GX2_COMP_MAP(sel[0], sel[1], sel[2], sel[3]);
	}
	if (e->u16) {   /* the SWIZZLE4 mode as a component map: nibble k (R lowest, ABGR) is the surface's component k ^ 2 -- the console's
		 * R4_G4_B4_A4 sees the value's two bytes the other way round (k and k ^ 1 gave wrong colours; k ^ 2 Angry Birds Trilogy's
		 * menu as it should be, 2026-12-10). NATIV_GX2_U16_XOR=0..3: another order (diagnosis) */
		static const int8_t m[8][4] = {{0, 1, 2, 3}, {2, 1, 0, 3}, {3, 2, 1, 0}, {1, 2, 3, 0}, {0, 1, 2, -1}, {2, 1, 0, -1}, {3, 2, 1, -1}, {1, 2, 3, -1}};
		static int x = -1; if (x < 0) { const char *f = getenv("NATIV_GX2_U16_XOR"); x = f && *f >= '0' && *f <= '3' ? *f - '0' : 2; }
		const int sw = (int)((t->format >> 12) & 7); uint32_t sel[4];
		for (int i = 0; i < 4; i++) sel[i] = m[sw][i] < 0 ? GX2_SQ_SEL_1 : (uint32_t)(GX2_SQ_SEL_R + (m[sw][i] ^ x));
		e->tex.compMap = GX2_COMP_MAP(sel[0], sel[1], sel[2], sel[3]);
	}
	GX2InitTextureRegs(&e->tex);
	e->data = t->data; e->format = t->format; e->w = t->width; e->h = t->height; e->palette = t->palette;
	e->checked = frame_no; e->sig = tex_sig(t);
	{ const uint32_t bpp = (uint32_t)gfx_texture_bpp(t); e->span = !is_cube && bpp && !t->palette && (t->format & 0xff000000u) != 0x90000000u ? bpp * t->width * t->height : 0; }
	if (is_cube) note_once("cube map texture (6 faces RGBA8)", t->format, "format %#x %ux%u at %#x (pitch %u, imageSize %u)", t->format, t->width, t->height, t->data, s->pitch, s->imageSize);
	else note_once("texture format", t->format & 0xffff0000u, "%#x first at %ux%u, %s, %u mip levels (level 0 only)", t->format, t->width, t->height,
	          ((t->u_mode >> 4) & 3) == 0 ? "linear" : ((t->u_mode >> 4) & 3) == 1 ? "swizzled" : "tiled", (unsigned)(t->v_mode >> 4) ? (unsigned)(t->v_mode >> 4) : 1u);
	tex_upload(e, t); scan_base(e);
	return e;
}
/* (each present) the textures' whole bytes looked over, a few slices a frame: tex_sig's 16 samples miss a change between them, and
 * Angry Birds Trilogy fills its 2048x2048 atlases after their first upload -- the caged birds stayed missing, 2026-12-10. A slice
 * (1/32 of a texture) whose hash moved makes the texture upload again at its next use. A game's pack turns it on: NATIV_GX2_TEX_SCAN_KB=<KB a frame> (default 0: off) */
static void tex_scan(void) {
	static int at; const int32_t budget = scan_budget();
	if (!budget || !ntex) return;
	int32_t left = budget;
	for (int tries = 0; tries < ntex && left > 0; tries++, at = (at + 1) % ntex) {
		Tex *e = &texs[at % ntex];
		if (!e->data || !e->span || e->span < 4096) continue;
		const uint32_t sl = (e->span / 32u) & ~3u;
		while (e->scan_at < 32 && left > 0) {
			const uint32_t h = scan_slice(e, e->scan_at);
			if (e->scan_ok && e->scan_h[e->scan_at] != h) { e->sig ^= 0x5a5a5a5au; static int nlog; if (nlog < 40) { nlog++; fprintf(stderr, "gx2: texture %#x %ux%u format %#x changed where its samples didn't see (part %u): uploaded again\n", e->data, e->w, e->h, e->format, e->scan_at); } }   /* (a change since the last pass: uploaded again at its next use; the first pass only records) */
			e->scan_h[e->scan_at++] = h; left -= (int32_t)sl;
		}
		if (e->scan_at < 32) return;   /* (the rest of it next frame) */
		e->scan_at = 0; e->scan_ok = 1;
	}
}
static GX2TexClampMode clamp_mode(int m) { switch (m & 15) { case 0: case 4: return GX2_TEX_CLAMP_MODE_WRAP; case 1: return GX2_TEX_CLAMP_MODE_MIRROR; default: return GX2_TEX_CLAMP_MODE_CLAMP; } }

/* ---------------------------------------------------------------- shaders */
typedef struct Shader {
	uint32_t hash, cube_mask; int is_frag;
	uint32_t read[8]; uint8_t unit_of[256]; uint8_t read_idx[256]; uint16_t nread;   /* the SA entries the translation read (usse_spirv_sa_read), and their low bytes then */
	int ok;
	GX2VertexShader *vs; GX2PixelShader *ps; GX2FetchShader fs;
	int nain, nsmp, smp_units[16], fetch, nldst, ldst_sa[8];
	uint32_t vf_hash; int nvst, vst_loc[USSE_VF_TEX];   /* a vertex shader fetching its draw's raw streams from textures (vfetch_on): the plan's hash, the streams' sampler locations */
	int cpu_pos;   /* NATIV_GX2_VPOS=3: its last attribute is the position the CPU interpreter computed */
	int sa_loc, win_loc; uint32_t sa_size;   /* win_loc: the LDST windows' texture's sampler location (win_ubo: their uniform block's) */
	int win_ubo;
	int smp_loc[24];
	int invalidated;   /* (main thread) its programs' GPU caches invalidated */
	struct Shader *next;
} Shader;
#define SHASH 512
static Shader *shaders[SHASH];
static int nshaders, nshader_fail;
static int cafe_up;

char *ns_to_glsl(const uint32_t *words, uint32_t nwords);   /* shaders_glsl.c (or the RPL's, through shaders_stub.c) */
#define to_glsl ns_to_glsl
/* SPIRV-Cross and CafeGLSL run on a thread of their own with a deep stack (NATIV_GX2_STACK_MB, default 16): SPIRV-Cross
 * keeps a 4 KB string buffer in many of its recursive frames, more than a guest thread's 2 MB may hold for a big shader
 * (no guard page on the Wii U). (The "umat1x4" vectors once blamed on it were Cemu's: see tools/build_spirv_cross.sh) */
typedef struct { const uint32_t *words; uint32_t nwords; int is_frag; uint32_t addr; int cpu_pos_loc; char *glsl; GX2VertexShader *vs; GX2PixelShader *ps; GX2ShaderMode mode; char info[1024]; } CompileJob;
/* NATIV_GX2_FLAT=a,b,...: those fragment programs write magenta and nothing else (diagnosis: geometry against colour) */
static int flat_wanted(uint32_t addr) {
	static uint32_t list[32]; static int n = -1;
	if (n < 0) { n = 0; const char *e = getenv("NATIV_GX2_FLAT"); while (e && *e && n < 32) { char *x; list[n++] = (uint32_t)strtoul(e, &x, 16); e = *x ? x + 1 : x; } }
	for (int i = 0; i < n; i++) if (list[i] == addr || list[i] == 1) return 1;
	return 0;
}
static void compile_job(CompileJob *j) {
	if (!cafe_up) { InitGLSLCompiler(); cafe_up = 1; fprintf(stderr, "gx2: CafeGLSL %s\n", GetGLSLCompilerVersion()); }
	j->glsl = to_glsl(j->words, j->nwords);
	static int vpos = -1; if (vpos < 0) { const char *e = getenv("NATIV_GX2_VPOS"); vpos = e ? atoi(e) : 0; }   /* (diagnosis) 1: skinned vertex shaders put each vertex at a fixed spot; 2: at its record's first word pair as a position */
	if (j->glsl && !j->is_frag && j->cpu_pos_loc >= 0) {   /* NATIV_GX2_VPOS=3: gl_Position from one more attribute, the CPU interpreter's (gfx_gpu_draw) */
		char *nl = strchr(j->glsl, '\n'), *end = strrchr(j->glsl, '}');
		if (nl && end) {
			char decl[64], tail[64]; snprintf(decl, sizeof decl, "layout(location = %d) in uvec4 a%d;\n", j->cpu_pos_loc, j->cpu_pos_loc);
			snprintf(tail, sizeof tail, "    if (a%d.w != 0u) gl_Position = uintBitsToFloat(a%d);\n}\n", j->cpu_pos_loc, j->cpu_pos_loc);   /* (w 0: no CPU position this frame) */
			size_t a = (size_t)(nl + 1 - j->glsl), e = (size_t)(end - j->glsl);
			char *g = (char *)malloc(e + strlen(decl) + strlen(tail) + 1);
			memcpy(g, j->glsl, a); strcpy(g + a, decl); memcpy(g + a + strlen(decl), j->glsl + a, e - a); strcpy(g + strlen(decl) + e, tail);
			free(j->glsl); j->glsl = g;
		}
	} else if (j->glsl && !j->is_frag && vpos && strstr(j->glsl, "usampler2D")) {
		char *end = strrchr(j->glsl, '}');
		const char *add = vpos == 1 ? "    gl_Position = vec4(float(gl_VertexID % 3) * 0.4 - 0.4, float((gl_VertexID / 3) % 5) * 0.3 - 0.6, 0.5, 1.0);\n}\n"
		                            : "    gl_Position = vec4(gl_Position.xy / max(abs(gl_Position.w), 1e-6) * 0.25, 0.5, 1.0);\n}\n";
		if (end) { size_t at = (size_t)(end - j->glsl), n = strlen(add) + 1; char *g = (char *)malloc(at + n); memcpy(g, j->glsl, at); memcpy(g + at, add, n); free(j->glsl); j->glsl = g; }
	}
	{	static int nokill = -1; if (nokill < 0) nokill = getenv("NATIV_GX2_NOKILL") != 0;   /* (diagnosis) every discard left out */
		if (j->glsl && j->is_frag && nokill) for (char *k = strstr(j->glsl, "discard;"); k; k = strstr(k, "discard;")) memcpy(k, "        ", 8);
	}
	if (j->glsl && j->is_frag && flat_wanted(j->addr)) {
		char *end = strrchr(j->glsl, '}'); static const char add[] = "    o0 = vec4(1.0, 0.0, 1.0, 1.0);\n}\n";
		if (end) { size_t at = (size_t)(end - j->glsl); char *g = (char *)malloc(at + sizeof add); memcpy(g, j->glsl, at); memcpy(g + at, add, sizeof add); free(j->glsl); j->glsl = g; }
	}
	j->info[0] = 0; j->mode = GLSL_SHADER_MODE_ERROR;
	static uint32_t dis[16]; static int ndis = -1;   /* NATIV_GX2_DISASM=a,b,...: CafeGLSL prints those programs' Latte code to stderr */
	if (ndis < 0) { ndis = 0; const char *e = getenv("NATIV_GX2_DISASM"); while (e && *e && ndis < 16) { char *x; dis[ndis++] = (uint32_t)strtoul(e, &x, 16); e = *x ? x + 1 : x; } }
	GLSL_COMPILER_FLAG fl = GLSL_COMPILER_FLAG_NONE;
	for (int i = 0; i < ndis; i++) if (dis[i] == j->addr) fl = GLSL_COMPILER_FLAG_PRINT_DISASSEMBLY_TO_STDERR;
	if (fl != GLSL_COMPILER_FLAG_NONE) fprintf(stderr, "gx2: disassembly of %#x follows\n", j->addr);
	if (j->glsl) j->mode = j->is_frag ? CompilePixelShader(j->glsl, GLSL_COMPILE_BLOCK, &j->ps, j->info, sizeof j->info, fl)
	                                  : CompileVertexShader(j->glsl, GLSL_COMPILE_BLOCK, &j->vs, j->info, sizeof j->info, fl);
	if (fl != GLSL_COMPILER_FLAG_NONE) fprintf(stderr, "gx2: disassembly of %#x done\n", j->addr);
}
static pthread_mutex_t cj_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cj_cv = PTHREAD_COND_INITIALIZER, cj_done = PTHREAD_COND_INITIALIZER;
static CompileJob *cj_job; static int cj_up;
static void *compile_thread(void *a) {
	(void)a;
	pthread_mutex_lock(&cj_m);
	for (;;) {
		while (!cj_job) pthread_cond_wait(&cj_cv, &cj_m);
		CompileJob *j = cj_job;
		pthread_mutex_unlock(&cj_m);
		compile_job(j);
		pthread_mutex_lock(&cj_m);
		cj_job = 0; pthread_cond_broadcast(&cj_done);
	}
	return 0;
}
static void compile_run(CompileJob *j) {   /* (the caller waits: shaders are built when a draw needs them) */
	pthread_mutex_lock(&cj_m);
	if (!cj_up) {
		const char *e = getenv("NATIV_GX2_STACK_MB"); size_t mb = e && atoi(e) > 0 ? (size_t)atoi(e) : 16;
		pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, mb << 20);
		pthread_t th; cj_up = pthread_create(&th, &at, compile_thread, 0) == 0 ? 1 : -1;
		if (cj_up < 0) fprintf(stderr, "gx2: no compiler thread: compiling on the game's\n");
	}
	if (cj_up < 0) { pthread_mutex_unlock(&cj_m); compile_job(j); return; }
	cj_job = j; pthread_cond_signal(&cj_cv);
	while (cj_job) pthread_cond_wait(&cj_done, &cj_m);
	pthread_mutex_unlock(&cj_m);
}
/* ---- the shader cache: each compiled module as a .gsh (GFD) file on the SD card, named by a hash of its SPIR-V words and
 * stage. NATIV_GX2_CACHE=<dir> (default fs:/vol/external01/nativ/cache/<RECOMP_TITLE>); =0 off. A module the diagnosis
 * switches change (NATIV_GX2_FLAT, _VPOS, _DISASM, _DUMP) is neither read nor written. Delete the folder after updating
 * CafeGLSL or the translator's output format changes in a way the SPIR-V doesn't show (CACHE_TAG). */
#define CACHE_TAG 0x67783263u   /* "gx2c", version 1 */
int gx2_write_gsh(const GX2VertexShader *vs, const GX2PixelShader *ps, const char *path);   /* (gfx_gx2_gfd.cpp) */
static uint32_t n_cache_hits, n_compiled; static uint64_t t_cache_us, t_compile_us;
static int mkdirs(const char *path) {
	char tmp[256]; snprintf(tmp, sizeof tmp, "%s", path);
	for (char *p = strchr(tmp, '/'); p; p = strchr(p + 1, '/')) { if (p > tmp && p[-1] == ':') continue; *p = 0; mkdir(tmp, 0777); *p = '/'; }
	return mkdir(tmp, 0777) == 0 || errno == EEXIST;
}
static const char *cache_dir(void) {
	static char dir[200]; static int state = -1;   /* -1 not decided, 0 off, 1 on */
	if (state < 0) {
		const char *e = getenv("NATIV_GX2_CACHE"), *t = getenv("RECOMP_TITLE");
		if (e && !strcmp(e, "0")) state = 0;
		else {
			if (e && *e) snprintf(dir, sizeof dir, "%s", e); else snprintf(dir, sizeof dir, "fs:/vol/external01/nativ/cache/%s", t && *t ? t : "game");
			mkdirs(dir); state = 1;
			fprintf(stderr, "gx2: shader cache in %s\n", dir);
		}
	}
	return state ? dir : 0;
}
static int cache_path(char *out, size_t n, const SpirvModule *m, int is_frag, uint32_t addr) {
	const char *dir = cache_dir();
	if (!dir || flat_wanted(addr)) return 0;
	static int dbg = -1; if (dbg < 0) dbg = getenv("NATIV_GX2_VPOS") || getenv("NATIV_GX2_DISASM") || getenv("NATIV_GX2_DUMP") || getenv("NATIV_GX2_NOKILL");
	if (dbg) return 0;
	uint64_t h = 1469598103934665603ull ^ CACHE_TAG ^ (uint64_t)is_frag << 40;
	for (uint32_t i = 0; i < m->nwords; i++) h = (h ^ m->words[i]) * 1099511628211ull;
	snprintf(out, n, "%s/%016llx.gsh", dir, (unsigned long long)h);
	return 1;
}
static int cache_load(const char *path, int is_frag, GX2VertexShader **vs, GX2PixelShader **ps) {
	STAGE("shader cache file read");
	FILE *f = fopen(path, "rb");
	if (!f) return 0;
	fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
	void *buf = sz > 0 ? malloc((size_t)sz) : 0;
	int ok = buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz;
	fclose(f);
	if (ok && is_frag && GFDGetPixelShaderCount(buf) >= 1) {
		GX2PixelShader *h = (GX2PixelShader *)malloc(GFDGetPixelShaderHeaderSize(0, buf));
		void *prog = MEMAllocFromDefaultHeapEx(GFDGetPixelShaderProgramSize(0, buf), GX2_SHADER_PROGRAM_ALIGNMENT);
		ok = h && prog && GFDGetPixelShader(h, prog, 0, buf);
		if (ok) *ps = h; else { free(h); if (prog) MEMFreeToDefaultHeap(prog); }
	} else if (ok && !is_frag && GFDGetVertexShaderCount(buf) >= 1) {
		GX2VertexShader *h = (GX2VertexShader *)malloc(GFDGetVertexShaderHeaderSize(0, buf));
		void *prog = MEMAllocFromDefaultHeapEx(GFDGetVertexShaderProgramSize(0, buf), GX2_SHADER_PROGRAM_ALIGNMENT);
		ok = h && prog && GFDGetVertexShader(h, prog, 0, buf);
		if (ok) *vs = h; else { free(h); if (prog) MEMFreeToDefaultHeap(prog); }
	} else ok = 0;
	free(buf);
	if (!ok) fprintf(stderr, "gx2: shader cache: %s unreadable, compiling again\n", path);
	return ok;
}
static int find_block(GX2UniformBlock *b, uint32_t n, const char *a, const char *c, uint32_t *size) {
	for (uint32_t i = 0; i < n; i++) if (b[i].name && (!strcasecmp(b[i].name, a) || !strcasecmp(b[i].name, c))) { *size = b[i].size; return (int)b[i].offset; }
	return -1;
}
static int find_sampler(GX2SamplerVar *v, uint32_t n, int binding) {
	char nm[16]; snprintf(nm, sizeof nm, "NS%d", binding);
	for (uint32_t i = 0; i < n; i++) if (v[i].name && !strcmp(v[i].name, nm)) return (int)v[i].location;
	return -1;
}
static Shader *get_shader(uint32_t addr, const UsseProgram *p, int is_frag, const UsseVertexLayout *vl, const UsseFragLayout *fl, const UsseDraw *draw, uint32_t cube_mask, const UsseVfLayout *vf, uint32_t vf_hash) {
	uint32_t hash = usse_program_hash(p);
	static Shader *sfast[2][64];
	const uint32_t fslot = ((hash ^ cube_mask * 31u ^ vf_hash * 2654435761u) >> 2) & 63u;
	Shader *sf = sfast[is_frag][fslot];
	if (sf && sf->hash == hash && sf->is_frag == is_frag && sf->cube_mask == cube_mask && sf->vf_hash == vf_hash) {
		int same = 1;
		for (uint32_t k = 0; k < sf->nread; k++) {
			const uint32_t i = sf->read_idx[k];
			const uint8_t u = (uint8_t)(draw->sa_unit[i] ? draw->sa_unit[i] - 1u : draw->sa[i].u);
			if (sf->unit_of[i] != u) { same = 0; break; }
		}
		if (same) return sf;
	}
	Shader **slot = &shaders[(hash ^ cube_mask * 31u ^ (uint32_t)is_frag ^ vf_hash * 2654435761u) % SHASH];
	for (Shader *s = *slot; s; s = s->next) {
		if (s->hash != hash || s->is_frag != is_frag || s->cube_mask != cube_mask || s->vf_hash != vf_hash) continue;
		int same = 1;
		for (uint32_t k = 0; k < s->nread; k++) {
			const uint32_t i = s->read_idx[k];
			const uint8_t u = (uint8_t)(draw->sa_unit[i] ? draw->sa_unit[i] - 1u : draw->sa[i].u);
			if (s->unit_of[i] != u) { same = 0; break; }
		}
		if (same) { sfast[is_frag][fslot] = s; return s; }
	}
	uint32_t sa_units[256];
	for (int i = 0; i < 256; i++) sa_units[i] = draw->sa_unit[i] ? draw->sa_unit[i] - 1u : draw->sa[i].u;
	Shader *s = (Shader *)calloc(1, sizeof *s);
	s->hash = hash; s->is_frag = is_frag; s->cube_mask = cube_mask; s->vf_hash = vf_hash; s->next = *slot; *slot = s;
	uint64_t t0 = plat_now_us();
	int units[16] = {0}, nsmp = 0;
	SpirvModule m = usse_spirv_translate(p, vl, fl, sa_units, 16, units, &nsmp, 0, cube_mask, 0, vf_hash ? vf : 0);
	usse_spirv_sa_read(s->read);
	s->nread = 0;
	for (int i = 0; i < 256; i++) {
		s->unit_of[i] = (uint8_t)sa_units[i];
		if (s->read[i / 32] >> (i % 32) & 1) s->read_idx[s->nread++] = (uint8_t)i;
	}
	if (!m.ok) { fprintf(stderr, "gx2: %s program %#x: not translated: %s\n", is_frag ? "fragment" : "vertex", addr, m.err); usse_spirv_free(&m); nshader_fail++; return s; }
	s->nsmp = nsmp; memcpy(s->smp_units, units, sizeof units); s->fetch = m.frag_fetch; s->nldst = m.nldst_sa; memcpy(s->ldst_sa, m.ldst_sa, sizeof s->ldst_sa);
	if (!is_frag) s->nain = (m.pa_words + 3) / 4;
	if (!is_frag && vf_hash) {   /* (no vertex attributes: the program reads its streams' textures) */
		s->nain = 0; int seen[16] = {0};
		for (int i = 0; i < vf->n; i++) { const int st = vf->a[i].stream & 15; if (!seen[st]) { seen[st] = 1; s->nvst++; } }
	}
	{ static int v3 = -1; if (v3 < 0) { const char *e = getenv("NATIV_GX2_VPOS"); v3 = e && atoi(e) == 3; } if (v3 && !is_frag && s->nldst && !vf_hash) { s->cpu_pos = 1; s->nain++; } }
	static CompileJob job; memset(&job, 0, sizeof job);
	job.words = m.words; job.nwords = m.nwords; job.is_frag = is_frag; job.addr = addr; job.cpu_pos_loc = s->cpu_pos ? s->nain - 1 : -1;
	char cpath[256]; const int cacheable = cache_path(cpath, sizeof cpath, &m, is_frag, addr);
	{	/* NATIV_GX2_DUMPSPV=a,b,... (default: GoW II's sky bloom programs): those modules' SPIR-V to the SD card even when the cache
		 * serves them -- read on the PC with SPIRV-Cross, nothing compiled again on the console */
		static uint32_t want[16]; static int nwant = -1;
		if (nwant < 0) { nwant = 0; const char *e = getenv("NATIV_GX2_DUMPSPV"); if (!e) e = "";   /* (none by default) */
			while (*e && nwant < 16) { char *x; want[nwant++] = (uint32_t)strtoul(e, &x, 16); e = *x ? x + 1 : x; } }
		for (int i = 0; i < nwant; i++) if (want[i] == addr) {
			mkdirs("fs:/vol/external01/nativ/dump");
			char path[128]; snprintf(path, sizeof path, "fs:/vol/external01/nativ/dump/%08x_%s.spv", addr, is_frag ? "frag" : "vert");
			FILE *f = fopen(path, "wb");
			if (f) { for (uint32_t k = 0; k < m.nwords; k++) { uint32_t w = m.words[k]; uint8_t b4[4] = { (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16), (uint8_t)(w >> 24) }; fwrite(b4, 1, 4, f); } fclose(f); fprintf(stderr, "gx2: %s saved (%u words)\n", path, m.nwords); }
		}
	}
	if (cacheable && cache_load(cpath, is_frag, &s->vs, &s->ps)) {   /* (the SD card's: no SPIRV-Cross, no CafeGLSL) */
		usse_spirv_free(&m);
		n_cache_hits++; t_cache_us += plat_now_us() - t0;
		goto compiled;
	}
	compile_run(&job);
	char *glsl = job.glsl;
	{	/* NATIV_GX2_DUMP=<dir>: each module's SPIR-V and GLSL there (the failures' always, when set) */
		static const char *dir = (const char *)1; if (dir == (const char *)1) dir = getenv("NATIV_GX2_DUMP");
		if (dir && *dir) {
			char path[256]; snprintf(path, sizeof path, "%s/%08x_%s%s.spv", dir, addr, is_frag ? "frag" : "vert", vf_hash ? "_vf" : "");
			FILE *f = fopen(path, "wb"); if (f) { for (uint32_t i = 0; i < m.nwords; i++) { uint32_t w = m.words[i]; uint8_t b4[4] = { (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16), (uint8_t)(w >> 24) }; fwrite(b4, 1, 4, f); } fclose(f); }
			snprintf(path, sizeof path, "%s/%08x_%s%s.glsl", dir, addr, is_frag ? "frag" : "vert", vf_hash ? "_vf" : "");
			if (glsl && (f = fopen(path, "w"))) { fputs(glsl, f); fclose(f); }
		}
	}
	usse_spirv_free(&m);
	if (!glsl) { nshader_fail++; return s; }
	const char *info = job.info; GX2ShaderMode mode = job.mode; s->ps = job.ps; s->vs = job.vs;
	if (mode == GLSL_SHADER_MODE_ERROR || (is_frag ? !s->ps : !s->vs)) {
		fprintf(stderr, "gx2: %s program %#x: CafeGLSL failed: %s\n", is_frag ? "fragment" : "vertex", addr, info);
		static int dumped; if (dumped++ < 2) fprintf(stderr, "%s\n", glsl);
		free(glsl); nshader_fail++; return s;
	}
	free(glsl);
	if (cacheable && !gx2_write_gsh(s->vs, s->ps, cpath)) { static int said; if (!said++) fprintf(stderr, "gx2: shader cache: can't write %s\n", cpath); }
	else if (cacheable && getenv("NATIV_GX2_CACHE_VERIFY")) {   /* (diagnosis) read the file back and compare it with the compiled shader */
		GX2VertexShader *lv = 0; GX2PixelShader *lp = 0;
		if (cache_load(cpath, is_frag, &lv, &lp)) {
			const void *ra = is_frag ? (const void *)&s->ps->regs : (const void *)&s->vs->regs, *rb = is_frag ? (const void *)&lp->regs : (const void *)&lv->regs;
			const uint32_t rn = is_frag ? sizeof s->ps->regs : sizeof s->vs->regs;
			const uint32_t sa = is_frag ? s->ps->size : s->vs->size, sb = is_frag ? lp->size : lv->size;
			const void *pa = is_frag ? s->ps->program : s->vs->program, *pb = is_frag ? lp->program : lv->program;
			int dr = -1; for (uint32_t i = 0; i < rn / 4; i++) if (((const uint32_t *)ra)[i] != ((const uint32_t *)rb)[i]) { dr = (int)i; break; }
			int dp = -1; for (uint32_t i = 0; sa == sb && i < sa / 4; i++) if (((const uint32_t *)pa)[i] != ((const uint32_t *)pb)[i]) { dp = (int)i; break; }
			fprintf(stderr, "gx2: cache verify %#x %s: regs %s%d, program %u/%u bytes %s%d, mode %d/%d, samplers %u/%u, attribs %u/%u, blocks %u/%u, ring %u/%u\n", addr, is_frag ? "frag" : "vert",
			        dr < 0 ? "same" : "differ at word ", dr, sa, sb, dp < 0 ? "same" : "differ at word ", dp,
			        (int)(is_frag ? s->ps->mode : s->vs->mode), (int)(is_frag ? lp->mode : lv->mode),
			        is_frag ? s->ps->samplerVarCount : s->vs->samplerVarCount, is_frag ? lp->samplerVarCount : lv->samplerVarCount,
			        is_frag ? 0 : s->vs->attribVarCount, is_frag ? 0 : lv->attribVarCount,
			        is_frag ? s->ps->uniformBlockCount : s->vs->uniformBlockCount, is_frag ? lp->uniformBlockCount : lv->uniformBlockCount,
			        is_frag ? 0 : s->vs->ringItemsize, is_frag ? 0 : lv->ringItemsize);
			if (!is_frag) for (uint32_t i = 0; i < lv->samplerVarCount && i < s->vs->samplerVarCount; i++) fprintf(stderr, "    sampler %u: type %d/%d location %u/%u\n", i, (int)s->vs->samplerVars[i].type, (int)lv->samplerVars[i].type, s->vs->samplerVars[i].location, lv->samplerVars[i].location);
		}
	}
	n_compiled++; t_compile_us += plat_now_us() - t0;
compiled:
	for (int i = 0; i < 24; i++) s->smp_loc[i] = -1;
	if (is_frag) {
		GX2PixelShader *ps = s->ps;
		if (log_on()) { const uint32_t r = ps->regs.sq_pgm_resources_ps; fprintf(stderr, "gx2: fragment %#x: %u GPRs, stack %u, %u bytes, %u samplers, %u blocks\n", addr, r & 0xff, (r >> 8) & 0xff, ps->size, ps->samplerVarCount, ps->uniformBlockCount);
			fprintf(stderr, "    ps in_control_0 %08x, %u inputs:", ps->regs.spi_ps_in_control_0, ps->regs.num_spi_ps_input_cntl);
			for (uint32_t i = 0; i < ps->regs.num_spi_ps_input_cntl && i < 32; i++) fprintf(stderr, " %08x", ps->regs.spi_ps_input_cntls[i]);
			fprintf(stderr, "\n"); }
		s->sa_loc = find_block(ps->uniformBlocks, ps->uniformBlockCount, "NSA", "nsa", &s->sa_size);
		for (int i = 0; i < nsmp + (s->fetch ? 1 : 0) && i < 24; i++) s->smp_loc[i] = find_sampler(ps->samplerVars, ps->samplerVarCount, i);
		DCFlushRange(ps->program, ps->size);
	} else {
		GX2VertexShader *vs = s->vs;
		if (log_on()) { const uint32_t r = vs->regs.sq_pgm_resources_vs; fprintf(stderr, "gx2: vertex %#x: %u GPRs, stack %u, %u bytes\n", addr, r & 0xff, (r >> 8) & 0xff, vs->size);
			fprintf(stderr, "    vs out_config %08x, %u out ids:", vs->regs.spi_vs_out_config, vs->regs.num_spi_vs_out_id);
			for (uint32_t i = 0; i < vs->regs.num_spi_vs_out_id && i < 10; i++) fprintf(stderr, " %08x", vs->regs.spi_vs_out_id[i]);
			fprintf(stderr, "\n"); }
		s->sa_loc = find_block(vs->uniformBlocks, vs->uniformBlockCount, "NSA", "nsa", &s->sa_size);
		for (int i = 0; i < nsmp && i < 24; i++) s->smp_loc[i] = find_sampler(vs->samplerVars, vs->samplerVarCount, i);
		s->win_loc = -1;
		if (s->nldst) {   /* (the LDST windows: the NWIN uniform block, or the texture at the binding after the program's samplers) */
			uint32_t wsz; s->win_loc = find_block(vs->uniformBlocks, vs->uniformBlockCount, "NWIN", "nwin", &wsz); s->win_ubo = s->win_loc >= 0;
			if (!s->win_ubo) s->win_loc = find_sampler(vs->samplerVars, vs->samplerVarCount, nsmp);
		}
		if (s->nvst) {   /* the streams' textures: the bindings after the samplers and the windows' texture (usse_spirv.c) */
			const int b0 = nsmp + (s->nldst && !s->win_ubo ? 1 : 0);
			for (int k = 0; k < s->nvst; k++) s->vst_loc[k] = find_sampler(vs->samplerVars, vs->samplerVarCount, b0 + k);   /* (-1: a stream the program never reads, compiled away -- left unbound) */
		}
		GX2AttribStream st[48];
		for (int k = 0; k < s->nain; k++) {
			char nm[16]; snprintf(nm, sizeof nm, "a%d", k); uint32_t loc = (uint32_t)k;
			for (uint32_t i = 0; i < vs->attribVarCount; i++) if (vs->attribVars[i].name && !strcmp(vs->attribVars[i].name, nm)) loc = vs->attribVars[i].location;
			memset(&st[k], 0, sizeof st[k]);
			st[k].location = loc; st[k].buffer = 0; st[k].offset = 16u * k; st[k].format = (GX2AttribFormat)(GX2_ATTRIB_FLAG_INTEGER | GX2_ATTRIB_TYPE_32_32_32_32);   /* (uint4, as the words are) */
			st[k].type = GX2_ATTRIB_INDEX_PER_VERTEX; st[k].mask = GX2_COMP_MAP(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_Z, GX2_SQ_SEL_W); st[k].endianSwap = GX2_ENDIAN_SWAP_DEFAULT;
		}
		s->fs.size = GX2CalcFetchShaderSizeEx((uint32_t)s->nain, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
		s->fs.program = gpu_alloc(s->fs.size, GX2_SHADER_PROGRAM_ALIGNMENT);
		GX2InitFetchShaderEx(&s->fs, (uint8_t *)s->fs.program, (uint32_t)s->nain, st, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
		DCFlushRange(s->fs.program, s->fs.size); DCFlushRange(vs->program, vs->size);
	}
	s->ok = s->sa_loc >= 0 || (is_frag ? s->ps->uniformBlockCount == 0 : 0);
	if (s->nvst < 0) { s->ok = 0; static int said; if (!said++) fprintf(stderr, "gx2: vertex %#x: a stream texture's binding not found (fetching on the CPU)\n", addr); }
	nshaders++;
	if (log_on() || !s->ok) {
		fprintf(stderr, "gx2: frame %u: %s %#x: %u us, mode %d, NSA @%d (%u bytes)", frame_no, is_frag ? "fragment" : "vertex", addr, (unsigned)(plat_now_us() - t0), (int)(is_frag ? s->ps->mode : s->vs->mode), s->sa_loc, s->sa_size);
		if (!is_frag) fprintf(stderr, ", windows %s@%d, %d attribs", s->win_ubo ? "block " : "", s->win_loc, s->nain);
		for (int i = 0; i < nsmp; i++) fprintf(stderr, ", NS%d unit %d @%d", i, units[i], s->smp_loc[i]);
		fprintf(stderr, "%s\n", s->ok ? "" : " -- no NSA block found: off");
		if (!is_frag) for (uint32_t i = 0; i < s->vs->attribVarCount; i++) fprintf(stderr, "    attrib %u: %s @%u (type %d, count %u)\n", i, s->vs->attribVars[i].name ? s->vs->attribVars[i].name : "?", s->vs->attribVars[i].location, (int)s->vs->attribVars[i].type, s->vs->attribVars[i].count);
		{	GX2SamplerVar *sv = is_frag ? s->ps->samplerVars : s->vs->samplerVars; uint32_t n = is_frag ? s->ps->samplerVarCount : s->vs->samplerVarCount;
			for (uint32_t i = 0; i < n; i++) fprintf(stderr, "    sampler %u: %s @%u\n", i, sv[i].name ? sv[i].name : "?", sv[i].location); }
		if (!s->ok) {
			GX2UniformBlock *b = is_frag ? s->ps->uniformBlocks : s->vs->uniformBlocks; uint32_t n = is_frag ? s->ps->uniformBlockCount : s->vs->uniformBlockCount;
			for (uint32_t i = 0; i < n; i++) fprintf(stderr, "    block %u: %s @%u size %u\n", i, b[i].name ? b[i].name : "?", b[i].offset, b[i].size);
		}
	}
	return s;
}

/* ---------------------------------------------------------------- the commands' records */
typedef struct { Target *t; Depth *d; int clear_color, clear_depth; float depth; uint8_t stencil; } SceneRec;
typedef struct {
	Shader *vs, *fs;
	void *data; uint32_t data_size;   /* everything below that points into the arena: one range to invalidate */
	void *vbuf; uint32_t vbytes, stride;
	void *ibuf; uint32_t nidx;
	void *vub, *fub, *wub; uint32_t wused; uint8_t vnew, inew, gcull;   /* gcull: the draw's own cull mode (GfxDraw.cull), for the debug keys */   /* vnew: vbuf is a vertex cache buffer just packed (else the arena's, or one the GPU has seen) */   /* wused: the window texture's bytes written (from its start) */
	GX2Texture wtex; GX2Sampler wsamp;   /* the LDST windows' texture (its image: wub), when the vertex program has them */
	GX2Texture vst[USSE_VF_TEX]; uint32_t vst_src[USSE_VF_TEX], vst_bytes[USSE_VF_TEX]; uint8_t nvst;   /* the raw streams' textures over the guest's memory (vfetch_on), and the bytes the draw reads of each */
	GX2Texture *ftex[24]; GX2Sampler fsamp[24]; uint32_t ftex_gen_dummy;
	GX2Texture *vtex[16]; GX2Sampler vsamp[16];
	Tex *ftex_e[24], *vtex_e[16];
	float vp[4]; uint32_t sc[4];
	uint8_t depth_test, depth_write, depth_func, stencil_test, sfunc, sfail, zfail, zpass, scmask, swmask, sref;
	uint8_t blend, csrc, cdst, cop, asrc, adst, aop, mask, cull_front, cull_back;
} DrawRec;
typedef struct { Target *t; uint32_t w, h; int freeze; uint32_t fno, f_in, f_out, f_skin, f_tris, f_skinv, f_scenes; uint32_t sc[12][3]; } PresentRec;   /* sc: each scene's target, draws, skinned vertices */
/* (diagnosis) the frame's summary, carried to its present: draws the game sent, draws sent to the GPU, those with LDST windows
 * (skinned), triangles, skinned vertices, scenes -- printed with each captured frame (L+R+minus) */
static uint32_t f_in, f_out, f_skin, f_tris, f_skinv, f_scenes, f_sc[12][3];
static int capture_n(void) { const char *e = getenv("NATIV_DEBUG_CAPTURE_N"); int n = e ? atoi(e) : 0; return n > 0 && n <= 60 ? n : 12; }   /* frames L+R+minus saves (default 12) */   /* freeze: 1 keep a copy of this frame, 2 show that copy instead */

static Target *scene_t; static Depth *scene_d; static GfxTarget scene;
static uint32_t scene_serial;
static int presents_queued;
static uint32_t n_draws, n_skipped;

/* ---------------------------------------------------------------- gfx_gpu_* (game thread, under gfx_dispatch.c's lock) */
static void w_begin_scene(const GfxTarget *t) {
	scene = *t;
	uint32_t w = t->width, h = t->height;
	if (!w || !h || w > 4096 || h > 4096) { scene_t = 0; note_once("scene of an unusable size (left out)", w << 16 | h, "%ux%u at %#x", w, h, t->data); return; }
	note_once("render target format (drawn as RGBA8)", t->format, "%#x, first %ux%u at %#x%s, ms %ux%u", t->format, w, h, t->data, t->depth ? " with depth" : "", t->ms_x, t->ms_y);
	scene_t = get_target(t->data ? t->data : t->ds_data, w, h);
	/* (a scene with depth but no depth/stencil surface of its own: a scratch buffer keyed by the colour address with bit 0 set --
	 * keyed by the address itself, bind_tex took every texture of that colour target for "a depth buffer sampled" and gave the
	 * converted depth (1.0 far away): God of War II's sky bloom opens such a scene on its 720x408 colour target, and from then on
	 * the final copy and the downsample read white, a white screen, 2026-11-30) */
	scene_d = t->depth ? get_depth(t->ds_data ? t->ds_data : (t->data | 1u), w, h) : 0;
	if (trace_on()) fprintf(stderr, "gx2 trace %u: scene %#x %ux%u fmt %#x depth %d ds %#x fmt %#x bg %g load %d -> target %p\n", frame_no, t->data, w, h, t->format, t->depth, t->ds_data, t->ds_format, t->ds_background_depth, t->ds_force_load, (void *)scene_t);
	if (!scene_t) return;
	SceneRec *r = (SceneRec *)arena_alloc(sizeof *r);
	if (!r) { scene_t = 0; return; }
	r->t = scene_t; r->d = scene_d; r->clear_color = scene_t->fresh; scene_t->fresh = 0;
	r->clear_depth = scene_d && !(t->ds_data && t->ds_force_load);
	r->depth = t->ds_background_depth; r->stencil = t->ds_background_stencil;
	scene_serial++; if (f_scenes < 12) { f_sc[f_scenes][0] = t->data; f_sc[f_scenes][1] = 0; f_sc[f_scenes][2] = 0; } f_scenes++;
	push(C_SCENE, r);
}
/* the scene's visibility counters (GfxDraw.vis_addr: sceGxmSetVisibilityBuffer and the front visibility test). Not measured
 * yet (GX2 occlusion queries: later): every tested draw the scene sends counts as visible -- a SET test 1, a counting one its
 * index count -- written when the scene ends, as gfx_soft.c's vis_report does. Left unwritten, the counters read whatever was
 * there: God of War II's menu took Kratos's head and body for hidden and stopped drawing them (the background pillar behind
 * showed where his face was, his fist floating in front: the "deformed Kratos" of frames past ~1600) */
static uint32_t vis_addr[512], vis_cnt[512]; static int vis_n;
static void vis_note(const GfxDraw *d, uint32_t n) {
	if (!d->vis_addr) return;
	int k; for (k = 0; k < vis_n && vis_addr[k] != d->vis_addr; k++) {}
	if (k == vis_n) { if (vis_n == 512) return; vis_addr[k] = d->vis_addr; vis_cnt[k] = 0; vis_n++; }
	const uint32_t was = vis_cnt[k];
	vis_cnt[k] = d->vis_set ? (n || vis_cnt[k] ? 1u : 0u) : vis_cnt[k] + n;
	/* written as soon as it counts something, not only when the scene ends: on the console the scene's draws take ~40 ms to
	 * send (Cemu ~8), and a guest thread reading the counter meanwhile saw the 0 the game cleared it to -- Kratos's head and body
	 * taken for hidden every few frames (the pillar behind him showing: the console's "flicker", 2026-11-30) */
	if (!was && vis_cnt[k]) WR32(vis_addr[k], vis_cnt[k]);
}
static void w_end_scene(void) {
	if (scene_t) push(C_END, scene_t);
	scene_t = 0;
	for (int k = 0; k < vis_n; k++) WR32(vis_addr[k], vis_cnt[k]);
	vis_n = 0;
}

/* the LDST windows' texture: USSE_LDST_TEX_W x (USSE_LDST_UBO_WORDS / 4 / USSE_LDST_TEX_W) uvec4 texels, linear (one row: see
 * usse_spirv.h) */
static uint32_t win_bytes_max(void) { static uint32_t v; if (!v) { const char *e = getenv("NATIV_GX2_WIN_KB"); v = (e && atoi(e) > 0 ? (uint32_t)atoi(e) : 2u) << 10;   /* (2 KB, 2026-12-01: GoW II reads ~0.75 KB past a pointer; 4 KB copied ~3.5 MB a frame) */ if (v > (USSE_LDST_UBO_WORDS - 4u) * 4u) v = (USSE_LDST_UBO_WORDS - 4u) * 4u; } return v; }
static const GX2Texture *win_template(void) {
	static GX2Texture t; static int up;
	if (!up) {
		GX2Surface *s = &t.surface;
		/* as wide as eight windows of NATIV_GX2_WIN_KB reach (the shader's texel x is t % USSE_LDST_TEX_W: anything narrower holds the
		 * same texels), not the whole USSE_LDST_TEX_W: every draw allocates it in the arena and flushes what it wrote */
		uint32_t tw = (16u + 8u * win_bytes_max() + 4u * USSE_LDST_TEXEL_WORDS - 1u) / (4u * USSE_LDST_TEXEL_WORDS); tw = (tw + 63u) & ~63u; if (tw > USSE_LDST_TEX_W) tw = USSE_LDST_TEX_W;
		s->dim = GX2_SURFACE_DIM_TEXTURE_2D; s->width = tw; s->height = 1; s->depth = 1; s->mipLevels = 1;
		s->format = USSE_LDST_TEXEL_WORDS == 1 ? GX2_SURFACE_FORMAT_UINT_R32 : GX2_SURFACE_FORMAT_UINT_R32_G32_B32_A32; s->aa = GX2_AA_MODE1X; s->use = GX2_SURFACE_USE_TEXTURE; s->tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
		GX2CalcSurfaceSizeAndAlignment(s);
		t.viewNumMips = 1; t.viewNumSlices = 1;
		t.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
		GX2InitTextureRegs(&t);
		up = 1;
		if (log_on()) fprintf(stderr, "gx2: LDST window texture %ux%u, pitch %u, %u bytes, alignment %u\n", s->width, s->height, s->pitch, s->imageSize, s->alignment);
	}
	return &t;
}
/* n guest words from addr into the texture from word w0 on. How the GPU reads a 128-bit texel's bytes differs: the Wii U's swaps
 * them 8 in 64 -- the guest's little-endian bytes as they are, the two words of each half exchanged (found on the console with
 * the debug keys: L+R+ZL, then ZR once) -- and Cemu 8 in 32 -- each word's value in host order. Cemu is told apart by its title
 * ID (a homebrew RPX gets ffffffff-xxxxxxxx there); NATIV_GX2_WIN_LAYOUT=hw|cemu says which. NATIV_GX2_WIN_LE / _XOR (and the
 * debug keys) set the byte order and the component order by hand */
#include <coreinit/title.h>
static int win_le = -1, win_perm;   /* (the window's byte order and component order: NATIV_GX2_WIN_LE / _XOR, L+R+ZL / ZR) */
static int on_cemu(void) { return (OSGetTitleID() >> 32) == 0xFFFFFFFFull; }
/* the windows a texture (the default) or a uniform block (NATIV_GX2_WIN_UBO=1: the console reads it right, Cemu can't translate a
 * block read at a computed index). The console's GPU reads either with each word's bytes as the guest has them (win_selftest
 * measured it, 2026-11-30: every word right; the 8in64 pair swap used before broke Kratos) -- Cemu wants host values */
static int win_ubo_forced = -1;   /* (the self-test's pick) */
static int win_ubo_mode(void) { if (win_ubo_forced >= 0) return win_ubo_forced; static int m = -1; if (m < 0) { const char *e = getenv("NATIV_GX2_WIN_UBO"); m = e && *e ? atoi(e) != 0 : 0; } return m; }
static void win_layout_init(void) {
	const char *l = getenv("NATIV_GX2_WIN_LAYOUT");
	const int cemu = l && *l ? !strcmp(l, "cemu") : on_cemu();
	win_le = cemu ? 0 : 1; win_perm = 0;
	if (getenv("NATIV_GX2_WIN_LE")) win_le = atoi(getenv("NATIV_GX2_WIN_LE")) != 0;
	if (getenv("NATIV_GX2_WIN_XOR")) win_perm = atoi(getenv("NATIV_GX2_WIN_XOR")) & 3;
	fprintf(stderr, "gx2: LDST windows in a %s, layout for %s (bytes %s, components xor %d)\n", win_ubo_mode() ? "uniform block" : "texture", cemu ? "Cemu" : "the console", win_le ? "as the guest's" : "swapped", win_perm);
}
static void win_copy_src(GX2Texture *t, uint32_t w0, const uint32_t *gsrc, uint32_t n) {   /* (gsrc: the guest's words, its bytes) */
	if (win_le < 0) win_layout_init();
	const int le = win_le, perm = win_perm;
	uint32_t *img = (uint32_t *)t->surface.image; const uint32_t pitch = t->surface.pitch;
	if (!perm && !le && w0 + n <= USSE_LDST_TEXEL_WORDS * t->surface.width) {   /* Cemu's: one row, the words in a run -- copied, then
		 * swapped in place (the guest's little-endian words as values) */
		uint32_t *dst = img + w0; memcpy(dst, gsrc, (size_t)n * 4);
		for (uint32_t i = 0; i < n; i++) dst[i] = LE32(dst[i]);
		return;
	}
	if (!perm && le && w0 + n <= USSE_LDST_TEXEL_WORDS * t->surface.width) { memcpy(img + w0, gsrc, (size_t)n * 4); return; }   /* the console's (win_selftest): the guest's words as they are */
	if (perm == 1 && le && USSE_LDST_TEXEL_WORDS == 4 && !(w0 & 1) && w0 + n + 1 <= 4u * t->surface.width) {   /* the console's: the guest's
		 * words as they are, each pair exchanged */
		uint32_t *dst = img + w0; const uint32_t *src = gsrc;
		uint32_t i = 0;
		for (; i + 3 < n; i += 4) {
			const uint32_t a = src[i], b = src[i + 1], c = src[i + 2], d = src[i + 3];
			dst[i] = b; dst[i + 1] = a; dst[i + 2] = d; dst[i + 3] = c;
		}
		for (; i + 1 < n; i += 2) { dst[i] = src[i + 1]; dst[i + 1] = src[i]; }
		if (i < n) { uint32_t v; memcpy(&v, src + i, 4); dst[i + 1] = v; dst[i] = 0; }
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		uint32_t w = w0 + i, tx = w / USSE_LDST_TEXEL_WORDS, x = tx % USSE_LDST_TEX_W, y = tx / USSE_LDST_TEX_W;
		uint32_t v; memcpy(&v, gsrc + i, 4);   /* (the guest's bytes) */
		img[((size_t)y * pitch + x) * USSE_LDST_TEXEL_WORDS + (USSE_LDST_TEXEL_WORDS == 4 ? (w % 4u) ^ (uint32_t)perm : 0u)] = le ? v : LE32(v);
	}
}
static void win_copy(GX2Texture *t, uint32_t w0, uint32_t addr, uint32_t n) { win_copy_src(t, w0, (const uint32_t *)G(addr), n); }
static uint32_t index_at(const GfxDraw *d, uint32_t i) { return d->index_format ? RD32(d->indices + 4 * i) : RD16(d->indices + 2 * i); }
static const uint8_t gx2_factor[10] = { GX2_BLEND_MODE_ZERO, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_SRC_COLOR, GX2_BLEND_MODE_INV_SRC_COLOR, GX2_BLEND_MODE_SRC_ALPHA,
	GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_MODE_DST_COLOR, GX2_BLEND_MODE_INV_DST_COLOR, GX2_BLEND_MODE_DST_ALPHA, GX2_BLEND_MODE_INV_DST_ALPHA };
static const uint8_t gx2_combine[6] = { GX2_BLEND_COMBINE_MODE_ADD, GX2_BLEND_COMBINE_MODE_ADD, GX2_BLEND_COMBINE_MODE_SUB, GX2_BLEND_COMBINE_MODE_REV_SUB, GX2_BLEND_COMBINE_MODE_MIN, GX2_BLEND_COMBINE_MODE_MAX };
static void sampler_for(const GfxTexture *t, GX2Sampler *s) {
	if (!t) { GX2InitSampler(s, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT); return; }
	static struct { uint32_t key; uint8_t valid; GX2Sampler s; } scache[64];
	const uint32_t key = ((uint32_t)(t->u_mode & 0xffu) << 16) | ((uint32_t)(t->v_mode & 0xffu) << 8) | ((uint32_t)(t->mag_filter ? 1u : 0u) << 1) | (uint32_t)(t->min_filter ? 1u : 0u);
	const uint32_t slot = (key * 2654435761u) >> 26;
	if (scache[slot].valid && scache[slot].key == key) { *s = scache[slot].s; return; }
	GX2InitSampler(s, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
	GX2InitSamplerClamping(s, clamp_mode(t->u_mode), clamp_mode(t->v_mode), GX2_TEX_CLAMP_MODE_CLAMP);
	GX2InitSamplerXYFilter(s, t->mag_filter ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT, t->min_filter ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT, GX2_TEX_ANISO_RATIO_NONE);
	scache[slot].key = key; scache[slot].s = *s; scache[slot].valid = 1;
}

static int dbg_invbatch = 1;   /* (L+R+ZL) the arena's GPU caches invalidated once for every command run, not before every draw: each
                                * GX2Invalidate is a surface sync that drains the GPU's pipeline (NATIV_GX2_INV_BATCH=0: per draw) */
static uint64_t inv_pos, inv_snap;   /* (main thread) arena position the GPU's caches are invalidated up to; the newest pushed command's */
static int gx2_cpu_inv(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_CPU_INV"); v = e && *e ? atoi(e) != 0 : -2; } return v >= 0 ? v : (win_le == 0); }
static void inv_upto(uint64_t to) {   /* the arena from inv_pos to `to` (all of it flushed by the game thread before its commands were pushed) */
	if (to <= inv_pos) return;
	const GX2InvalidateMode m = (GX2InvalidateMode)((gx2_cpu_inv() ? GX2_INVALIDATE_MODE_CPU : 0) | GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER | GX2_INVALIDATE_MODE_UNIFORM_BLOCK | GX2_INVALIDATE_MODE_TEXTURE);
	if (to - inv_pos >= ARENA_SIZE) GX2Invalidate(m, arena, ARENA_SIZE);
	else {
		const uint32_t a = (uint32_t)(inv_pos % ARENA_SIZE), b = (uint32_t)(to % ARENA_SIZE);
		if (a < b) GX2Invalidate(m, arena + a, b - a);
		else { GX2Invalidate(m, arena + a, ARENA_SIZE - a); if (b) GX2Invalidate(m, arena, b); }
	}
	inv_pos = to;
}
static int dbg_nodepthtex;   /* (L+R+right: a sampled depth buffer reads as white, no conversion) */
/* NATIV_GX2_SRGB_HW (default 1): sRGB textures decoded by the texture unit (an SRGB view of the RGBA8 texture), the shaders'
 * sRGB fixup left out (usse_spirv_set_srgb_hw) -- decoded before filtering, as hardware does, where the Vita's path decodes after */
static int srgb_hw(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_SRGB_HW"); v = !(e && !strcmp(e, "0")); } return v; }
static GX2Texture *bind_tex(const GfxTexture *t, Tex **e, uint32_t *gamma) {   /* a render target the texture is exactly, else the decoded texture */
	*e = 0;
	if (!t || !t->data) return &dummy_tex;
	for (int i = 0; i < ndepths; i++) if (depths[i].key == t->data && depths[i].w == t->width && depths[i].h == t->height && depths[i].tex.surface.image) {
		/* a depth buffer sampled (X8U24): its GPU depth into its texture, once a scene */
		if (dbg_nodepthtex) return &dummy_tex;
		depths[i].used = frame_no;
		if (depths[i].conv_scene != scene_serial) { depths[i].conv_scene = scene_serial; push(C_DEPTHTEX, &depths[i]); }
		return &depths[i].tex;
	}
	for (int i = 0; i < ntargets; i++) if (targets[i].addr == t->data && targets[i].w == t->width && targets[i].h == t->height && targets[i].tex.surface.image) { targets[i].used = frame_no; return &targets[i].tex; }
	/* a texture that starts at a target but is sampled at another size (a power-of-two texture over a 192x128 target, say):
	 * a view of the target's surface at the texture's size, the target's own pitch -- not guest memory, which the console's
	 * GPU never writes (it read as garbage: the bloom added it over the whole frame, a white screen, 2026-11-30) */
	for (int i = 0; i < ntargets; i++) if (targets[i].addr == t->data && targets[i].tex.surface.image) {
		Target *tg = &targets[i]; tg->used = frame_no;
		static TargetAlias al[32]; static int nal;
		for (int k = 0; k < nal; k++) if (al[k].addr == t->data && al[k].w == t->width && al[k].h == t->height && al[k].t == tg && al[k].img == tg->tex.surface.image) {
			if (al[k].copy_tex && al[k].copy_scene != scene_serial) { al[k].copy_scene = scene_serial; push(C_TARGCOPY, &al[k]); }
			return &al[k].tex;
		}
		if (getenv("NATIV_GX2_NO_TALIAS")) {
			note_once("talias", t->data ^ t->width ^ (t->height << 16), "texture %#x fmt %#x %ux%u over target %ux%u (pitch %u): left to guest memory", t->data, t->format, t->width, t->height, tg->w, tg->h, tg->tex.surface.pitch);
			break;
		}
		int k = nal < 32 ? nal++ : (int)(t->data % 32u);
		al[k].addr = t->data; al[k].w = t->width; al[k].h = t->height; al[k].t = tg; al[k].img = tg->tex.surface.image;
		if (scaled(tg->w, t->width) <= tg->tex.surface.pitch && t->height <= tg->h) {
			al[k].tex = tg->tex; al[k].tex.surface.width = scaled(tg->w, t->width); al[k].tex.surface.height = scaled(tg->w, t->height);
			al[k].copy_tex = 0;
			GX2InitTextureRegs(&al[k].tex);
			note_once("talias", t->data ^ t->width ^ (t->height << 16), "texture %#x fmt %#x %ux%u read from target %ux%u (pitch %u)", t->data, t->format, t->width, t->height, tg->w, tg->h, tg->tex.surface.pitch);
		} else {
			memset(&al[k].tex, 0, sizeof al[k].tex);
			GX2Surface *s = &al[k].tex.surface;
			s->dim = GX2_SURFACE_DIM_TEXTURE_2D; s->width = t->width; s->height = t->height; s->depth = 1; s->mipLevels = 1;
			s->format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; s->aa = GX2_AA_MODE1X;
			s->use = GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER; s->tileMode = GX2_TILE_MODE_DEFAULT;
			GX2CalcSurfaceSizeAndAlignment(s);
			s->image = gpu_alloc_big(s->imageSize, s->alignment);
			if (!s->image) { al[k].addr = 0; break; }
			memset(s->image, 0, s->imageSize); DCFlushRange(s->image, s->imageSize);
			al[k].tex.viewNumMips = 1; al[k].tex.viewNumSlices = 1;
			al[k].tex.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
			GX2InitTextureRegs(&al[k].tex);
			memset(&al[k].cb, 0, sizeof al[k].cb);
			al[k].cb.surface = *s; al[k].cb.viewNumSlices = 1;
			GX2InitColorBufferRegs(&al[k].cb);
			al[k].copy_tex = 1; al[k].copy_scene = scene_serial;
			push(C_TARGCOPY, &al[k]);
			note_once("talias", t->data ^ t->width ^ (t->height << 16), "texture %#x fmt %#x %ux%u copied from target %ux%u (pitch %u)", t->data, t->format, t->width, t->height, tg->w, tg->h, tg->tex.surface.pitch);
		}
		return &al[k].tex;
	}
	if (trace_on()) for (int i = 0; i < ntargets; i++) { const Target *tg = &targets[i];
		if (t->data > tg->addr && t->data < tg->addr + tg->w * tg->h * 4u) fprintf(stderr, "gx2 trace %u: texture %#x fmt %#x %ux%u inside target %#x %ux%u: guest memory\n", frame_no, t->data, t->format, t->width, t->height, tg->addr, tg->w, tg->h); }
	Tex *x = get_tex(t);
	if (!x) return &dummy_tex;
	*e = x; *gamma = GFX_TEX_GAMMA(t->format) != 0;
	if (*gamma && srgb_hw()) {   /* the texture unit decodes sRGB itself: the shader's fixup (LOG/EXP a channel, every pixel) is left out */
		if (x->srgb_gen != x->gen + 1u) { x->tex_srgb = x->tex; x->tex_srgb.surface.format = x->bc ? (GX2SurfaceFormat)(x->tex.surface.format | 0x400) : GX2_SURFACE_FORMAT_SRGB_R8_G8_B8_A8; GX2InitTextureRegs(&x->tex_srgb); x->srgb_gen = x->gen + 1u; }
		*gamma = 0; return &x->tex_srgb;
	}
	return &x->tex;
}
/* ---------------------------------------------------------------- packed vertex records kept across frames
 * A mesh's vertices are the same frame after frame (God of War II's characters move by their bones, in the LDST windows): packing
 * them again every frame cost the console 64 ms. A draw of VC_MIN vertices or more keeps its records in a buffer of their own,
 * keyed by the packing plan (each attribute's address, stride, register, format) and the index range, and checked each frame by
 * a signature of the game's bytes (64 samples an attribute, first and last vertex among them): changed, the records are packed
 * into a new buffer -- the old one may still be read by a draw the GPU hasn't run, so it goes only VC_AGE frames later.
 * NATIV_GX2_VCACHE=0: off; NATIV_GX2_VCACHE_MB: its budget (default 48) */
#define VC_N 8192
#define VC_MIN 32   /* (gameplay: hundreds of small draws a frame -- 256 left ~90,000 vertices a frame packed anew on the console) */
#define VC_AGE 6
typedef struct { uint64_t key; uint32_t sig, bytes, used; void *buf; uint32_t repacked; uint8_t dyn; } VEntry;   /* dyn: repacked two frames in a row -- packed into the arena instead from then on */
static VEntry vc[VC_N];
#define IC_N 8192   /* (the index cache's: below, at ic_key) */
#define IC_MIN 24
typedef struct { uint64_t key; uint32_t sig, bytes, used, lo, hi; void *buf; } IEntry;
static IEntry ic[IC_N];
static struct { void *buf; uint32_t bytes, frame; } vc_dead[1024]; static int vc_ndead;
/* the caches' entries found by key through a hash of their own (open addressing: 0 empty, -1 a removed one, else the slot + 1) and
 * free slots kept on a stack -- every draw scanning both 1024-entry arrays was ~30-45 ms a frame of the console's gameplay (900
 * draws a frame, 2026-11-30) */
#define KM_N 32768
typedef struct { int16_t m[KM_N]; int tomb; int16_t freev[8192]; int nfree, init; } KMap;
static KMap vmap, imap;
static uint32_t km_h(uint64_t k) { k ^= k >> 29; k *= 0xbf58476d1ce4e5b9ull; k ^= k >> 32; return (uint32_t)k & (KM_N - 1); }
#define KM_FUNCS(NAME, ARR, NMAX) \
static int NAME##_find(uint64_t key) {   /* the live entry's slot, or -1 */ \
	for (uint32_t h = km_h(key), n = 0; n < KM_N; h = (h + 1) & (KM_N - 1), n++) { \
		const int v = NAME##map.m[h]; if (!v) return -1; \
		if (v > 0 && ARR[v - 1].buf && ARR[v - 1].key == key) return v - 1; } \
	return -1; } \
static void NAME##_put(uint64_t key, int slot) { \
	for (uint32_t h = km_h(key);; h = (h + 1) & (KM_N - 1)) { const int v = NAME##map.m[h]; if (v <= 0) { if (v < 0) NAME##map.tomb--; NAME##map.m[h] = (int16_t)(slot + 1); return; } } } \
static void NAME##_rebuild(void) { memset(NAME##map.m, 0, sizeof NAME##map.m); NAME##map.tomb = 0; for (int i = 0; i < NMAX; i++) if (ARR[i].buf) NAME##_put(ARR[i].key, i); } \
static void NAME##_drop(int slot) {   /* (before the entry is cleared) out of the hash, its slot free again */ \
	const uint64_t key = ARR[slot].key; \
	for (uint32_t h = km_h(key), n = 0; n < KM_N; h = (h + 1) & (KM_N - 1), n++) { const int v = NAME##map.m[h]; if (!v) break; if (v == slot + 1) { NAME##map.m[h] = -1; NAME##map.tomb++; break; } } \
	NAME##map.freev[NAME##map.nfree++] = (int16_t)slot; \
	if (NAME##map.tomb > KM_N / 4) { memset(&ARR[slot], 0, sizeof ARR[slot]); NAME##_rebuild(); } } \
static int NAME##_alloc(void) {   /* a free slot, or -1 */ \
	if (!NAME##map.init) { NAME##map.init = 1; for (int i = NMAX - 1; i >= 0; i--) NAME##map.freev[NAME##map.nfree++] = (int16_t)i; } \
	return NAME##map.nfree ? NAME##map.freev[--NAME##map.nfree] : -1; }
#define vcmmap vmap
#define icmmap imap
KM_FUNCS(vcm, vc, VC_N)
KM_FUNCS(icm, ic, IC_N)
static int vc_state = -1;   /* (L+R+left switches it) */
static int dbg_sync;   /* NATIV_GX2_SYNC=0..3 sets it from the start (2026-12-02: freezes of the whole console, the GPU the first suspect); (L+R+plus) 0: as usual; 1: GX2DrawDone after every draw; 2: each draw's whole data flushed from the CPU's cache; 3: every GPU cache invalidated over all memory before every draw */
static int vc_on(void) { if (vc_state < 0) { const char *e = getenv("NATIV_GX2_VCACHE"); vc_state = !(e && *e == '0'); } return vc_state; }
static uint32_t vc_budget(void) { static uint32_t v; if (!v) { const char *e = getenv("NATIV_GX2_VCACHE_MB"); v = (e && atoi(e) > 0 ? (uint32_t)atoi(e) : 24u) << 20; } return v; }   /* (24 MB: at 48 the console's gameplay left the host's heap a 512 KB block, 2026-11-30) */
static uint32_t vc_eff;   /* effective budget after any low-memory shrink; checked before fresh allocs so cache never overshoots */
static int vc_full;       /* set when a new vertex cache entry was rejected because vc_bytes + vbytes > vc_eff */
static void vc_retire(void *buf, uint32_t bytes) {   /* (freed VC_AGE frames on: a queued draw may still read it) */
	if (vc_ndead == 1024) { MEMFreeToDefaultHeap(vc_dead[0].buf); vc_bytes -= vc_dead[0].bytes; memmove(vc_dead, vc_dead + 1, sizeof vc_dead[0] * 1023); vc_ndead--; }
	vc_dead[vc_ndead].buf = buf; vc_dead[vc_ndead].bytes = bytes; vc_dead[vc_ndead].frame = frame_no; vc_ndead++;
}
static void vc_sweep(void) {   /* (each present) the retired buffers old enough, and over budget the least recently used */
	int k = 0;
	for (int i = 0; i < vc_ndead; i++) {
		if (frame_no - vc_dead[i].frame >= VC_AGE) { MEMFreeToDefaultHeap(vc_dead[i].buf); vc_bytes -= vc_dead[i].bytes; }
		else vc_dead[k++] = vc_dead[i];
	}
	vc_ndead = k;
	/* the heap's headroom, every 15 frames: the vertex/index caches give way when a 16 MB block can't be had any more -- CafeGLSL
	 * compiling a shader mid-game and new textures need room, and the console crashed at a 2 MB largest block (2026-11-30). The
	 * budget shrinks 4 MB at a time (to 6 MB at least) and stays shrunk */
	if (!vc_eff) vc_eff = vc_budget();
	/* (2026-12-01) and the textures before the heap runs short, not after: every 15 frames those unused for 30 s go; with no 32 MB
	 * block, those unused for 2 s. Only at 16 MB (as before) the textures piled up level after level -- 55 to ~500, the largest
	 * block 64 -> 8 MB -- and after 12 minutes of play the console hung */
	if (frame_no % 15 == 0) {
		{ const uint32_t nf = tex_evict(900); if (nf && log_on()) fprintf(stderr, "gx2: %u textures unused for 30 s freed\n", nf); }
		/* (with the texture pool the heap keeps the rest: 8 and 4 MB asked for instead; a texture the full pool sent to the heap
		 * frees the 2 s unused ones too) */
		const uint32_t hi_mb = pb_base ? 8u : 32u, lo_mb = pb_base ? 4u : 16u;
		if (pb_full) { pb_full = 0; const uint32_t nf = tex_evict(60); if (nf) fprintf(stderr, "gx2: texture pool full: %u textures unused for 2 s freed\n", nf); }
		void *t32 = MEMAllocFromDefaultHeapEx(hi_mb << 20, 64);
		if (t32) MEMFreeToDefaultHeap(t32);
		else { const uint32_t nf = tex_evict(60); if (nf) fprintf(stderr, "gx2: memory getting low (no %u MB block): %u textures unused for 2 s freed\n", hi_mb, nf); }
		void *t = MEMAllocFromDefaultHeapEx(lo_mb << 20, 64);
		if (t) MEMFreeToDefaultHeap(t);
		else { const uint32_t nf = tex_evict(15); if (nf) fprintf(stderr, "gx2: memory low (no %u MB block): %u textures unused for 0.5 s freed\n", lo_mb, nf); }
		if (!t && vc_eff > (6u << 20)) {
			const uint32_t was = vc_eff; vc_eff = (vc_bytes > (4u << 20) ? vc_bytes - (4u << 20) : 0); if (vc_eff > was - (4u << 20)) vc_eff = was - (4u << 20); if (vc_eff < (6u << 20)) vc_eff = 6u << 20;
			fprintf(stderr, "gx2: memory low (no 16 MB block): vertex/index caches %u MB, budget %u -> %u MB\n", vc_bytes >> 20, was >> 20, vc_eff >> 20);
		}
	}
	while (vc_bytes > vc_eff) {
		int lru = -1;
		for (int i = 0; i < VC_N; i++) if (vc[i].buf && frame_no - vc[i].used >= VC_AGE && (lru < 0 || vc[i].used < vc[lru].used)) lru = i;
		int ilru = -1;
		for (int i = 0; i < IC_N; i++) if (ic[i].buf && frame_no - ic[i].used >= VC_AGE && (ilru < 0 || ic[i].used < ic[ilru].used)) ilru = i;
		if (lru < 0 && ilru < 0) break;
		if (ilru >= 0 && (lru < 0 || ic[ilru].used < vc[lru].used)) { MEMFreeToDefaultHeap(ic[ilru].buf); vc_bytes -= ic[ilru].bytes; icm_drop(ilru); memset(&ic[ilru], 0, sizeof ic[ilru]); continue; }
		if (!vc[lru].dyn) MEMFreeToDefaultHeap(vc[lru].buf); vc_bytes -= vc[lru].bytes; vcm_drop(lru); memset(&vc[lru], 0, sizeof vc[lru]);
	}
	/* when a new mesh was rejected at the byte cap, evict stale entries from previous rooms so live meshes can enter */
	if (vc_full) {
		vc_full = 0;
		uint32_t freed = 0, nvd_b = 0, nid_b = 0;
		const uint32_t target = vc_eff / 4;
		for (uint32_t age = 60; freed < target && age >= 15; age = age > 15 ? 15 : 0) {
			for (int i = 0; i < VC_N && freed < target; i++) if (vc[i].buf && frame_no - vc[i].used >= age) {
				if (!vc[i].dyn) MEMFreeToDefaultHeap(vc[i].buf);
				vc_bytes -= vc[i].bytes; freed += vc[i].bytes; vcm_drop(i); memset(&vc[i], 0, sizeof vc[i]); nvd_b++;
			}
			for (int i = 0; i < IC_N && freed < target; i++) if (ic[i].buf && frame_no - ic[i].used >= age) {
				MEMFreeToDefaultHeap(ic[i].buf);
				vc_bytes -= ic[i].bytes; freed += ic[i].bytes; icm_drop(i); memset(&ic[i], 0, sizeof ic[i]); nid_b++;
			}
		}
		if (nvd_b || nid_b) { static int said; if (said++ < 100) fprintf(stderr, "gx2: cache budget full (frame %u): %u vertex and %u index stale entries dropped (%u KB freed), %u MB held\n", frame_no, nvd_b, nid_b, freed >> 10, vc_bytes >> 20); }
	}
	/* (2026-12-07) and by slots: small entries filled all of them before the bytes reached the budget, so nothing was ever
	 * dropped and no new mesh got in -- GoW II after a few minutes, a fight: 143,000 vertices packed anew every frame (55 ms).
	 * Few left: those unused for 4 s go, and if that is not enough, every one the GPU is done with */
	uint32_t nvd = 0, nid = 0;
	for (uint32_t age = 120; vmap.init && vmap.nfree < VC_N / 16 && age >= VC_AGE; age = age > VC_AGE ? VC_AGE : 0)
		for (int i = 0; i < VC_N; i++) if (vc[i].buf && frame_no - vc[i].used >= age) { if (!vc[i].dyn) MEMFreeToDefaultHeap(vc[i].buf); vc_bytes -= vc[i].bytes; vcm_drop(i); memset(&vc[i], 0, sizeof vc[i]); nvd++; }
	for (uint32_t age = 120; imap.init && imap.nfree < IC_N / 16 && age >= VC_AGE; age = age > VC_AGE ? VC_AGE : 0)
		for (int i = 0; i < IC_N; i++) if (ic[i].buf && frame_no - ic[i].used >= age) { MEMFreeToDefaultHeap(ic[i].buf); vc_bytes -= ic[i].bytes; icm_drop(i); memset(&ic[i], 0, sizeof ic[i]); nid++; }
	if (nvd || nid) { static int said; if (said++ < 100) fprintf(stderr, "gx2: cache slots low (frame %u): %u vertex and %u index entries dropped, %u MB held\n", frame_no, nvd, nid, vc_bytes >> 20); }
}
/* the index cache (gfx_gpu_draw): a draw's triangles as U32 indices rebased to their range, with the range; the same budget,
 * retirement and NATIV_GX2_VCACHE switch as the vertex cache */
static uint64_t ic_key(const GfxDraw *d) {
	uint64_t h = 1469598103934665603ull;
	h = (h ^ d->indices) * 1099511628211ull; h = (h ^ d->count) * 1099511628211ull;
	h = (h ^ ((uint64_t)d->index_format << 8 | (uint64_t)d->prim)) * 1099511628211ull;
	return h;
}
static uint32_t ic_sig(const GfxDraw *d) {   /* 64 indices spread over the draw's, the first and last among them */
	uint32_t h = 2166136261u;
	const uint32_t c1 = d->count - 1u; for (uint32_t k = 0; k < 16; k++) h = (h ^ index_at(d, c1 * k / 15u)) * 16777619u;   /* (16 samples: each a cache miss) */   /* (32-bit: d->count < 2^26) */
	return h;
}
static uint64_t vc_key(const GfxVertexPacker *pk, uint32_t vprog, uint32_t lo, uint32_t nv, uint32_t stride) {
	uint64_t h = 1469598103934665603ull;
	#define VC_MIX(x) (h = (h ^ (uint64_t)(x)) * 1099511628211ull)
	VC_MIX(vprog); VC_MIX(lo); VC_MIX(nv); VC_MIX(stride); VC_MIX(pk->npa); VC_MIX(pk->n); VC_MIX(pk->index_reg); VC_MIX(pk->instance_reg);
	for (int i = 0; i < pk->n; i++) { const GfxPackAttr *a = &pk->a[i]; VC_MIX(a->base); VC_MIX(a->stride); VC_MIX((uint32_t)a->reg << 16 | (uint32_t)a->fmt << 8 | a->comps); VC_MIX((uint32_t)a->dcomps << 16 | (uint32_t)a->kind << 8 | a->rawlen); }
	#undef VC_MIX
	return h;
}
static uint32_t vc_sig(const GfxVertexPacker *pk, uint32_t lo, uint32_t nv) {
	static uint32_t nsamp;
	if (!nsamp) { const char *e = getenv("NATIV_GX2_VC_SAMPLES"); int v = e && *e ? atoi(e) : 8; nsamp = (uint32_t)(v < 2 ? 2 : v > 16 ? 16 : v); }
	uint32_t h = 2166136261u;
	uint32_t idx[16];
	if (nv > 1) { const uint32_t d = nsamp - 1u; for (uint32_t k = 0; k < nsamp; k++) idx[k] = lo + (nv - 1u) * k / d; }
	else { for (uint32_t k = 0; k < nsamp; k++) idx[k] = lo; }
	/* (2026-12-08) the samples asked from memory ahead (dcbt), so their misses overlap instead of queueing one by one: this
	 * check was 8.6 ms a frame at MGS3's ~2200 draws */
	for (int i = 0; i < pk->n; i++) { const GfxPackAttr *a = &pk->a[i]; for (uint32_t k = 0; k < nsamp; k++) __builtin_prefetch(G(a->base + idx[k] * a->stride)); }
	for (int i = 0; i < pk->n; i++) {
		const GfxPackAttr *a = &pk->a[i];
		const uint32_t base = a->base, stride = a->stride;
		for (uint32_t k = 0; k < nsamp; k++)
			h = (h ^ RD32(base + idx[k] * stride)) * 16777619u;
	}
	return h;
}

/* a secondary program's result remembered by its inputs: it computes SA words from SA words (uniforms, literals) only, unless it
 * reads memory (LDST) -- the same program over the same uniforms, draw after draw and frame after frame, gave the same words, and
 * interpreting it on the CPU was part of the console's ~7 ms a frame of draw setup (2026-11-30). NATIV_GX2_SECCACHE=1: on */
#define SEC_N 256
typedef struct { const UsseProgram *p; uint32_t h; UsseDraw out; } SecEntry;
static SecEntry *sec_cache;
static uint32_t sec_hits, sec_runs;
uint32_t sec_hits_get(void) { return sec_hits; }
uint32_t sec_runs_get(void) { return sec_runs; }
static uint32_t sec_hash(const UsseDraw *d) {
	const uint32_t *w = (const uint32_t *)d; uint32_t h = 2166136261u;
	for (size_t i = 0; i < sizeof *d / 4; i++) h = (h ^ w[i]) * 16777619u;
	return h;
}
static void sec_run_inner(const UsseProgram *p, UsseDraw *d, UsseInst *scratch);
static void sec_run(const UsseProgram *p, UsseDraw *d, UsseInst *scratch) {
	/* (2026-12-01) the interpreter's F32 fast paths (usse.c) checked against its generic path: the first 3000 runs twice, the SA words
	 * compared -- a difference is logged (and the generic result kept) */
	static int left = 3000, bad; static uint32_t nrun;
	if (left > 0 || (++nrun & 255) == 0) {   /* (then one run in 256, the game's own scenes as well) */
		extern void usse_set_fast(int on);
		if (left > 0) left--;
		static UsseDraw ref; ref = *d;
		usse_set_fast(0); sec_run_inner(p, &ref, scratch); usse_set_fast(1);
		const uint64_t t = tnow(); sec_run_inner(p, d, scratch); sec_us += tnow() - t;
		if (memcmp(ref.sa, d->sa, sizeof d->sa)) { int w = 0; while (w < 256 && ref.sa[w].u == d->sa[w].u) w++; if (bad++ < 10) fprintf(stderr, "usse: fast path differs on secondary %p: SA%d %08x, generic %08x\n", (const void *)p, w, d->sa[w].u, ref.sa[w].u); *d = ref; }
		static int said; if (!left && !said++) { extern uint32_t usse_plan_runs, usse_plan_interp; fprintf(stderr, "usse: fast path checked on 3000 secondary programs: %d differ (%u prepared runs, %u instructions of them interpreted)\n", bad, usse_plan_runs, usse_plan_interp); }
		return;
	}
	const uint64_t t = tnow(); sec_run_inner(p, d, scratch); sec_us += tnow() - t;
}
static void sec_run_inner(const UsseProgram *p, UsseDraw *d, UsseInst *scratch) {
	static int on = -1; if (on < 0) { const char *e = getenv("NATIV_GX2_SECCACHE"); on = e && atoi(e) != 0;   /* (off by default: GoW II hit 1.7 of 142 a frame -- each draw its own matrices) */ if (on) sec_cache = (SecEntry *)calloc(SEC_N, sizeof(SecEntry)); if (!sec_cache) on = 0; }
	if (!on || usse_secondary_reads_memory(p)) { memset(scratch->r, 0, sizeof scratch->r); memset(scratch->i, 0, sizeof scratch->i); scratch->p[0] = scratch->p[1] = scratch->p[2] = scratch->p[3] = 0; scratch->idx[0] = scratch->idx[1] = 0; usse_run_secondary(p, scratch, d); sec_runs++; return; }
	const uint32_t h = sec_hash(d);
	SecEntry *e = &sec_cache[(h ^ (uint32_t)(uintptr_t)p * 2654435761u) % SEC_N];
	if (e->p == p && e->h == h) { *d = e->out; sec_hits++; return; }
	memset(scratch->r, 0, sizeof scratch->r); memset(scratch->i, 0, sizeof scratch->i); scratch->p[0] = scratch->p[1] = scratch->p[2] = scratch->p[3] = 0; scratch->idx[0] = scratch->idx[1] = 0; usse_run_secondary(p, scratch, d); sec_runs++;
	e->p = p; e->h = h; e->out = *d;
}
/* L+R+X (dbg_keys): draws of NATIV_GX2_SKIPK's programs left out, one at a time and then all (default: GoW II's sky bloom --
 * its Upsample COLORMOD add, its SkyboxBloom alpha pass, the downsample into it), to find which one paints the frame white */
static int dbg_skipk, nskipk = -1; static uint32_t skipk[8];
static void skipk_init(void) {
	if (nskipk >= 0) return; nskipk = 0;
	const char *e = getenv("NATIV_GX2_SKIPK"); if (!e || !*e) e = "8fc58760,8fc53a10,8f2a1f60";
	while (*e && nskipk < 8) { char *x; skipk[nskipk++] = (uint32_t)strtoul(e, &x, 16); e = *x ? x + 1 : x; }
}
/* ---------------------------------------------------------------- the GPU-side vertex fetch (2026-12-01)
 * The vertex program's prologue reads the draw's raw vertex streams and converts each attribute itself (usse_spirv.c
 * emit_vertex_fetch, the PC backend's plan): here each stream is a 2D texture of uvec4 texels over the guest's own memory
 * (no copy), from its draw's lowest vertex, USSE_LDST_TEX_W texels a row. The worker only flushes the bytes from the CPU's
 * cache: no packing, no vertex cache -- 20-25 ms a frame of packing and 8 of vertex-cache signatures in busy scenes on the
 * console. A layout the packer calls slow, more than USSE_VF_TEX streams, a stream not 4-byte aligned at the draw's first
 * vertex or longer than the texture's rows reach: the records, as before. NATIV_GX2_VFETCH=0: the records always */
static int vf_state = -1;   /* (L+R+right stick click switches it) */
static int vfetch_on(void) {
	int v = vf_state;
	if (v < 0) {
		const char *e = getenv("NATIV_GX2_VFETCH"); v = !(e && *e == '0');
		if (win_le < 0) win_layout_init();
		/* 32-bit texels: NATIV_GX2_VFETCH_BSWAP=1 reverses each word's bytes in the shader, should a GPU read the guest's words swapped */
		const char *b = getenv("NATIV_GX2_VFETCH_BSWAP"); const int bswap = b && *b == '1';   /* (Cemu, 2026-12-01: 32-bit texels give the guest's words right as they are) */
		extern void usse_spirv_set_vf_bswap(int on); usse_spirv_set_vf_bswap(bswap);
		extern void usse_spirv_set_vf_rebased(int on); usse_spirv_set_vf_rebased(1);   /* (w_draw's indices are rebased to lo) */
		vf_state = v;
		fprintf(stderr, "gx2: vertex fetch %s%s\n", v ? "on the GPU" : "on the CPU (records)", v && bswap ? " (words byte-swapped in the shader)" : "");
	}
	return v;
}
static uint32_t vf_hash32(const void *p, size_t n) { const uint8_t *b = (const uint8_t *)p; uint32_t h = 2166136261u; for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; } return h; }
/* the packer's plan as the translator's layout (gfx_gpu.c vf_plan's): its hash | 1, 0 when the draw keeps the records */
uint32_t vf_why[8];   /* (NATIV_PROF) why draws kept the records: 0 not triangles, 1 packer slow, 2 streams/plan, 3 shader, 4 range */
static uint32_t vf_layout(const GfxDraw *d, const UsseProgram *vp, const UsseVertexLayout *vl, int npa, const GfxVertexPacker *pk, UsseVfLayout *vf) {
	if (gfx_prim_kind(d->prim) != GFX_PRIM_TRIANGLES) { vf_why[0]++; return 0; }
	/* (not a program reading bones through LDST windows: their texture and the streams' together left CafeGLSL's R600 backend
	 * without registers -- and a skinned mesh's vertices don't change, the vertex cache keeps them) */
	if (usse_primary_reads_memory(vp)) { vf_why[5]++; return 0; }
	STAGE("draw: vertex cache");
	if (pk->slow) { vf_why[1]++; return 0; }
	int j = 0, nst = 0, seen[16] = {0};
	for (int i = 0; i < d->nattr && j < pk->n; i++) {
		const GfxAttr *a = &d->attr[i];
		const GfxPackAttr *q = &pk->a[j];
		if (a->stream >= 16 || q->base != d->stream[a->stream] + a->offset || q->stride != d->stride[a->stream]) continue;
		if (!seen[a->stream]) { seen[a->stream] = 1; if (++nst > USSE_VF_TEX) { vf_why[2]++; return 0; } }
		/* (a stride not a multiple of 4 -- the byte-addressed fetch -- or a half widened to a float -- findMSB: the three programs
		 * with either, in GoW II's menu, CafeGLSL's R600 backend refused) */
		if ((d->stride[a->stream] & 3u) || (q->kind == 2 && q->fmt == 8)) { vf_why[2]++; return 0; }
		vf->a[j] = (UsseVfAttr){ a->stream, a->offset, d->stride[a->stream], q->reg, q->fmt, q->comps, q->kind, q->dcomps, q->rawlen };
		j++;
	}
	if (j != pk->n || !j) { vf_why[2]++; return 0; }
	vf->n = pk->n; vf->npa = npa; vf->index_reg = pk->index_reg; vf->instance_reg = pk->instance_reg;
	uint32_t h = vf_hash32(vf->a, (size_t)pk->n * sizeof(UsseVfAttr));
	const int hdr[4] = { pk->n, npa, pk->index_reg, pk->instance_reg };
	h = (h ^ vf_hash32(hdr, sizeof hdr)) | 1u;
	return h;
}
typedef struct { int n; uint32_t base[USSE_VF_TEX], src[USSE_VF_TEX], bytes[USSE_VF_TEX], rows[USSE_VF_TEX], width[USSE_VF_TEX], tex_bytes[USSE_VF_TEX], woff[16]; } VstPlan;
static void vst_texture(GX2Texture *t, uint32_t width, uint32_t rows, void *image);
static uint32_t vf_attr_bytes(uint8_t fmt) { switch (fmt) { case 9: case 10: return 4; case 6: case 3: case 7: case 2: case 8: return 2; default: return 1; } }
/* each stream's texture for vertices lo..hi (in the plan's first-named order, as the translator binds them): 0 when one can't be had */
static int vst_plan(const GfxDraw *d, const UsseVfLayout *vf, uint32_t lo, uint32_t hi, VstPlan *p) {
	memset(p, 0, sizeof *p);
	int slot[16]; for (int k = 0; k < 16; k++) slot[k] = -1;
	uint32_t ext[USSE_VF_TEX] = {0}; int sst[USSE_VF_TEX];
	for (int i = 0; i < vf->n; i++) {
		const int st = vf->a[i].stream & 15;
		if (slot[st] < 0) { if (p->n >= USSE_VF_TEX) return 0; slot[st] = p->n; sst[p->n] = st; p->n++; }
		const uint32_t e = vf->a[i].offset + (vf->a[i].kind == 1 ? vf->a[i].rawlen : vf->a[i].comps * vf_attr_bytes(vf->a[i].fmt));
		if (e > ext[slot[st]]) ext[slot[st]] = e;
	}
	for (int k = 0; k < p->n; k++) {
		const int st = sst[k]; const uint32_t stride = d->stride[st];
		const uint64_t src = (uint64_t)d->stream[st] + (uint64_t)lo * stride, bytes = (uint64_t)(hi - lo) * stride + ext[k] + 4u;   /* (+4: a value straddling the last word) */
		if ((src & 3u) || src + bytes > 0xFFFFFFFFull || bytes > (8u << 20)) return 0;
		/* the texture no larger than the room the record keeps for it: one row as wide as the words (64-texel steps), else whole
		 * USSE_VF_TEX_W rows, every one inside the record. A 4096-texel row over a 64-byte copy reached 16 KB past it: at the
		 * arena's end, past the memory the GPU may touch -- the console hung at the same frame of GoW II's intro movie */
		const uint32_t words = (uint32_t)((bytes + 3u) / 4u);
		const uint32_t rows = words <= USSE_VF_TEX_W ? 1u : (words + USSE_VF_TEX_W - 1u) / USSE_VF_TEX_W;
		if (rows > 8192u) return 0;
		const uint32_t width = rows == 1u ? ((words + 63u) & ~63u) : USSE_VF_TEX_W;
		p->base[k] = 0; p->src[k] = (uint32_t)src; p->bytes[k] = (uint32_t)bytes; p->rows[k] = rows; p->width[k] = width; p->tex_bytes[k] = width * rows * 4u; p->woff[st] = 0;
		{ GX2Texture t; vst_texture(&t, width, rows, 0); if (t.surface.imageSize > p->tex_bytes[k]) p->tex_bytes[k] = t.surface.imageSize; }   /* (the GPU's own size for it, padding and all) */   /* (the copy in the record starts the texture) */
	}
	return 1;
}
/* a stream's texture: USSE_VF_TEX_W 32-bit texels a row (the shader's addressing), `rows` rows, at image (256-aligned) */
static void vst_texture(GX2Texture *t, uint32_t width, uint32_t rows, void *image) {
	static GX2Texture cache[32]; static uint32_t ckey[32]; static int cn;
	const uint32_t key = width << 14 | rows;
	for (int i = 0; i < cn; i++) if (ckey[i] == key) { *t = cache[i]; t->surface.image = image; return; }
	memset(t, 0, sizeof *t);
	GX2Surface *s = &t->surface;
	s->dim = GX2_SURFACE_DIM_TEXTURE_2D; s->width = width; s->height = rows; s->depth = 1; s->mipLevels = 1;
	s->format = GX2_SURFACE_FORMAT_UINT_R32; s->aa = GX2_AA_MODE1X; s->use = GX2_SURFACE_USE_TEXTURE; s->tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
	GX2CalcSurfaceSizeAndAlignment(s);
	t->viewNumMips = 1; t->viewNumSlices = 1;
	t->compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_0, GX2_SQ_SEL_0, GX2_SQ_SEL_1);
	GX2InitTextureRegs(t);
	{ static int said; if (!said++ && s->pitch != width) fprintf(stderr, "gx2: vertex fetch: texture pitch %u, not %u -- the shader's rows are off\n", s->pitch, width); }
	if (s->imageSize > width * rows * 4u) { static int said; if (!said++) fprintf(stderr, "gx2: vertex fetch: a %ux%u texture needs %u bytes\n", width, rows, s->imageSize); }
	const int i = cn < 32 ? cn++ : (int)(key % 32u); cache[i] = *t; ckey[i] = key;
	t->surface.image = image;
}
static void w_draw(const GfxDraw *d) {
	f_in++;
	if (!scene_t) return;
	vis_note(d, d->clip_mode == 0x40000000u ? 0u : d->count ? d->count : 1u);   /* (a draw the region clip removes counts 0) */
	if (d->clip_mode == 0x40000000u) { pg.skip[SKIP_CLIP]++; return; }
	const int kind = gfx_prim_kind(d->prim);
	if (kind == GFX_PRIM_POINTS || kind == GFX_PRIM_LINES) { n_skipped++; pg.skip[SKIP_PRIM]++; note_once("point/line draw (not supported: left out)", d->vprog, "vertex program %#x, fragment %#x, %u indices", d->vprog, d->fprog, d->count); return; }
	uint64_t t0 = tnow(), t1;
	gx_stage_v = d->vprog; gx_stage_f = d->fprog; gx_stage_n = d->count; STAGE("draw: programs");
	{ static int st = -1; if (st < 0) { const char *e = getenv("NATIV_STALL_TEST"); st = e ? atoi(e) : 0; } if (st > 0 && (int)frame_no >= st) for (volatile int spin = 1; spin;) {} }   /* (diagnosis: the stall report's own test) */
	{	/* NATIV_GX2_SKIP=a,b,...: draws whose vertex or fragment program is at one of these addresses are left out (diagnosis) */
		static uint32_t skip[16]; static int nskip = -1;
		if (nskip < 0) { nskip = 0; const char *e = getenv("NATIV_GX2_SKIP"); while (e && *e && nskip < 16) { char *x; skip[nskip++] = (uint32_t)strtoul(e, &x, 16); e = *x ? x + 1 : x; } }
		for (int i = 0; i < nskip; i++) if (skip[i] == d->fprog || skip[i] == d->vprog) { pg.skip[SKIP_DIAG]++; return; }
		if (dbg_skipk) for (int i = 0; i < nskipk; i++) if ((dbg_skipk == i + 1 || dbg_skipk == nskipk + 1) && (skipk[i] == d->fprog || skipk[i] == d->vprog)) { pg.skip[SKIP_DIAG]++; return; }
	}
	const UsseProgram *vp = usse_get(d->vprog), *fp = usse_get(d->fprog);
	if (!vp || !fp) { n_skipped++; pg.skip[SKIP_PROG]++; return; }
	const UsseVertexLayout *vl = usse_vertex_layout(vp);
	const UsseFragLayout *fl = usse_fragment_layout(fp);
	static UsseDraw vdraw, fdraw; static UsseInst scratch;
	usse_setup_registers(vp, &vdraw, d->vuniforms, d->vubuf);
	usse_setup_registers(fp, &fdraw, d->funiforms, d->fubuf);
	STAGE("draw: secondary programs");
	if (usse_has_secondary(vp)) sec_run(vp, &vdraw, &scratch);
	if (usse_has_secondary(fp)) sec_run(fp, &fdraw, &scratch);
	uint32_t cube = 0, vcube = 0;
	for (int i = 0; i < 16; i++) { if (d->tex[i].data && ((d->tex[i].u_mode >> 4) & 3) == 3) cube |= 1u << i; if (d->vtex[i].data && ((d->vtex[i].u_mode >> 4) & 3) == 3) vcube |= 1u << i; }
	t1 = tnow(); pg.setup += t1 - t0; t0 = t1;
	/* the vertex records of the index range, and the triangles' indices rebased to it */
	const uint32_t ntri = gfx_prim_tris(d->prim, d->count), nidx = 3 * ntri;
	if (!ntri) return;
	uint32_t lo = ~0u, hi = 0;
	STAGE("draw: index cache");
	/* the index cache: a draw's triangles, rebased, kept from an earlier frame with their range (lo..hi), as the vertex cache keeps
	 * records -- scanning and rebuilding ~190,000 indices a frame cost the console ~17 ms */
	IEntry *ie = 0; int ifill = 0; uint64_t ikey = 0; uint32_t isig = 0;
	const uint32_t ibytes = (nidx * 4 + 63) & ~63u;
	if (vc_on() && d->count >= IC_MIN) {
		ikey = ic_key(d); isig = ic_sig(d);
		{ const int i = icm_find(ikey); if (i >= 0) ie = &ic[i]; }
		if (ie && ie->sig == isig && ie->bytes == ibytes) { lo = ie->lo; hi = ie->hi; ie->used = frame_no; ic_hits++; }
		else ie = 0;
	}
	if (!ie) for (uint32_t i = 0; i < d->count; i++) { uint32_t ix = index_at(d, i); if (ix < lo) lo = ix; if (ix > hi) hi = ix; }
	if (!ie && ikey) {   /* (new or changed: a buffer of its own, the old one retired) */
		IEntry *old = 0; int free_i = -1;
		{ const int i = icm_find(ikey); if (i >= 0) old = &ic[i]; else free_i = icm_alloc(); }
		void *nb = MEMAllocFromDefaultHeapEx(ibytes, 256);
		if (nb) {
			if (old) { vc_retire(old->buf, old->bytes); ie = old; } else if (free_i >= 0) ie = &ic[free_i];
			if (ie) { const int fresh = ie != old; ie->key = ikey; ie->sig = isig; ie->bytes = ibytes; ie->buf = nb; ie->lo = lo; ie->hi = hi; ie->used = frame_no; vc_bytes += ibytes; ifill = 1; ic_misses++; if (fresh) icm_put(ikey, (int)(ie - ic)); }
			else MEMFreeToDefaultHeap(nb);
		} else if (free_i >= 0) imap.freev[imap.nfree++] = (int16_t)free_i;   /* (no memory: the slot back) */
	}
	{ const uint64_t tx = tnow(); pg.ix_ic += tx - t0; }
	STAGE("draw: shaders");
	/* (2026-12-07) small meshes keep the records: check range BEFORE vf_layout()/get_shader(vfh) so small draws never pay the double lookup */
	static int vf_min = -1; if (vf_min < 0) { const char *e = getenv("NATIV_GX2_VF_MIN"); vf_min = e && *e ? atoi(e) : 64; }
	const uint32_t npa = (uint32_t)usse_program_pa_words(vp);
	GfxVertexPacker pk; gfx_vertex_packer_init(&pk, d, vl, (int)npa);
	VstPlan vst; vst.n = 0;
	static UsseVfLayout vfl; uint32_t vfh = 0;
	const int vf_range_ok = (hi - lo + 1) >= (uint32_t)vf_min;
	if (vfetch_on()) {
		if (!vf_range_ok) vf_why[4]++;
		else { vfh = vf_layout(d, vp, vl, (int)npa, &pk, &vfl); if (vfh && !vst_plan(d, &vfl, lo, hi, &vst)) { vf_why[4]++; vfh = 0; } }
	}
	Shader *vs = get_shader(d->vprog, vp, 0, vl, 0, &vdraw, vcube, vfh ? &vfl : 0, vfh);
	if (vfh && !vs->ok) { vf_why[3]++; vs = get_shader(d->vprog, vp, 0, vl, 0, &vdraw, vcube, 0, 0); }   /* (that variant failed: the records, as before) */
	Shader *fs = get_shader(d->fprog, fp, 1, vl, fl, &fdraw, cube, 0, 0);
	t1 = tnow(); pg.shader += t1 - t0; t0 = t1;
	if (!vs->ok || !fs->ok) { n_skipped++; pg.skip[SKIP_SHADER]++; note_once("draw with a failed shader (left out)", vs->ok ? d->fprog : d->vprog, "vertex %#x %s, fragment %#x %s", d->vprog, vs->ok ? "ok" : "FAILED", d->fprog, fs->ok ? "ok" : "FAILED"); return; }
	if (fs->nldst) { n_skipped++; pg.skip[SKIP_FLDST]++; note_once("fragment program reading a render target by LDST (not supported: left out)", d->fprog, "fragment %#x", d->fprog); return; }
	const uint32_t nv = hi - lo + 1, stride = 4u * (uint32_t)vs->nain * 4u;
	if (nv > 1u << 20) { n_skipped++; pg.skip[SKIP_BIG]++; return; }
	const uint32_t vbytes = nv * stride, ub = (uint32_t)sizeof(UsseDrawUniforms), ub_al = (ub + 255) & ~255u;
	const GX2Texture *wt = vs->nldst ? win_template() : 0;
	const uint32_t wbytes = wt ? (wt->surface.imageSize + wt->surface.alignment + 255) & ~255u : 0;   /* (room to align the image) */
	/* the records kept from an earlier frame (vertex cache), or to be packed into one of its buffers, or into the arena */
	VEntry *ve = 0; int vfill = 0;
	if (vc_on() && nv >= VC_MIN && !pk.slow && !vs->cpu_pos && !vs->vf_hash) {
		const uint64_t key = vc_key(&pk, d->vprog, lo, nv, stride);
		int free_i = -1;
		{ const int i = vcm_find(key); if (i >= 0) ve = &vc[i]; }
		if (ve && ve->dyn) { ve->used = frame_no; ve = 0; }   /* (changes every frame: skip vc_sig, use the arena) */
		else {
			const uint32_t sig = vc_sig(&pk, lo, nv);
			if (ve && ve->sig == sig && ve->bytes == vbytes) { vc_hits++; ve->used = frame_no; }
			else if (ve && ve->repacked + 1u >= frame_no && ve->repacked) { ve->dyn = 1; ve->used = frame_no; vc_retire(ve->buf, ve->bytes); ve->buf = (void *)1; ve->bytes = 0; ve = 0; }   /* (buf 1: kept as a marker, nothing to free) */
			else {
				if (!vc_eff) vc_eff = vc_budget();
				if (!ve && vc_bytes + vbytes > vc_eff) { vc_full = 1; ve = 0; }
				else {
					void *nb = MEMAllocFromDefaultHeapEx(vbytes, 256);
					if (!nb) ve = 0;
					else {
						int fresh = 0;
						if (ve) { vc_retire(ve->buf, ve->bytes); vc_repacks++; ve->repacked = frame_no; }
						else if ((free_i = vcm_alloc()) >= 0) { ve = &vc[free_i]; fresh = 1; }
						if (!ve) { MEMFreeToDefaultHeap(nb); }
						else { if (fresh) { ve->repacked = 0; ve->dyn = 0; } ve->key = key; ve->sig = sig; ve->bytes = vbytes; ve->buf = nb; ve->used = frame_no; vc_bytes += vbytes; vfill = 1; vc_misses++; if (fresh) vcm_put(key, free_i); }
					}
				}
			}
		}
	}
	const uint64_t t_vc = tnow(); pg.ix_vc += t_vc - t0;
	uint32_t vroom = ve ? 0u : (vbytes + 255) & ~255u;
	/* (vfetch) the streams' bytes copied as they are into the record: the GPU reading the guest's own memory hung the console
	 * (2026-12-01, GoW II's intro movie: its quad's vertices rewritten by the game while a frame in flight still read them) --
	 * a copy the game can't touch, kept until the GPU is done (the arena's fences); no conversion, the shader does that */
	if (vs->vf_hash) for (int k = 0; k < vst.n; k++) vroom += (vst.tex_bytes[k] + 255u) & ~255u;
	const uint32_t iroom = ie ? 0u : (ibytes + 255) & ~255u;
	const uint32_t total = ((sizeof(DrawRec) + 255) & ~255u) + vroom + iroom + 2 * ub_al + wbytes;
	STAGE("draw: arena");
	uint8_t *mem = (uint8_t *)arena_alloc(total);
	STAGE("draw: pack vertices");
	pg.ix_arena += tnow() - t_vc;
	if (!mem) { n_skipped++; pg.skip[SKIP_ARENA]++; return; }
	/* every byte of it is about to be written: its cache lines zeroed in the cache first (dcbz), not read from memory -- an
	 * Espresso store to a line it hasn't got fetches the line (PPSSPP's Wii U port does the same for its ring buffers). The arena is
	 * 256-aligned and handed back only once the GPU is done with it (fences) */
	/* (not the LDST window texture's room, last in the record: ~35 KB a skinned draw of which 4-8 KB are written -- zeroing it all was
	 * ~10 MB a frame of lines zeroed and written back, most of the "indices" time on the console, 2026-11-30) */
	for (uint32_t o = 0; o < total - wbytes; o += 32) __asm__ volatile("dcbz 0,%0" :: "r"(mem + o) : "memory");
	t1 = tnow(); pg.index += t1 - t0; t0 = t1;
	DrawRec *r = (DrawRec *)mem;   /* (already zeroed by dcbz above) */
	uint8_t *p = mem + ((sizeof(DrawRec) + 255) & ~255u);
	r->data = p; r->data_size = total - (uint32_t)(p - mem);
	uint8_t *vcopy = 0;
	if (ve) { r->vbuf = ve->buf; r->vnew = (uint8_t)vfill; } else { r->vbuf = p; vcopy = p; p += vroom; }
	r->vbytes = vbytes; r->stride = stride;
	if (ie) { r->ibuf = ie->buf; r->inew = (uint8_t)ifill; } else { r->ibuf = p; p += iroom; }
	r->nidx = nidx;
	r->vub = p; p += ub_al; r->fub = p; p += ub_al;
	if (wbytes) {
		const uint32_t al = wt->surface.alignment > 256 ? wt->surface.alignment : 256;
		r->wub = (void *)(((uintptr_t)p + al - 1) & ~(uintptr_t)(al - 1)); p += wbytes;
		r->wtex = *wt; r->wtex.surface.image = r->wub;
		{	/* (diagnosis) NATIV_GX2_WIN_VARY=1: each draw's window texture a little narrower than the last (16 sizes): no two
			 * draws in a row share a texture's shape, so an emulator's texture cache can't hand one draw another's */
			static int vary = -1; static uint32_t n; if (vary < 0) vary = getenv("NATIV_GX2_WIN_VARY") != 0;
			if (vary) { r->wtex.surface.width = USSE_LDST_TEX_W - 64u * (n++ % 16u); GX2InitTextureRegs(&r->wtex); }
		}
		GX2InitSampler(&r->wsamp, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
	}
	{	uint32_t *out = (uint32_t *)r->vbuf, wps = stride / 4;
		if (vs->vf_hash) {   /* the streams' bytes the GPU reads, out of the CPU's cache; their textures */
			r->nvst = (uint8_t)vst.n;
			for (int k = 0; k < vst.n; k++) {   /* (flushed with the record, below) */
				memcpy(vcopy, G(vst.src[k]), vst.bytes[k]);
				if (vst.tex_bytes[k] > vst.bytes[k]) memset(vcopy + vst.bytes[k], 0, vst.tex_bytes[k] - vst.bytes[k]);
				vst_texture(&r->vst[k], vst.width[k], vst.rows[k], vcopy); r->vst_src[k] = 0; r->vst_bytes[k] = vst.tex_bytes[k];
				vcopy += (vst.tex_bytes[k] + 255u) & ~255u;
			}
			pg.vfd++;
			{	/* each program's first fetched draw in the log: which ones a wrong picture can come from */
				static uint32_t seen[64]; static int nseen; int k = 0; while (k < nseen && seen[k] != d->vprog) k++;
				if (k == nseen && nseen < 64) { seen[nseen++] = d->vprog; fprintf(stderr, "gx2: vertex fetch: program %#x/%#x, %u vertices, %u triangles, %d streams\n", d->vprog, d->fprog, nv, ntri, vst.n); }
			}
		} else if (!ve || vfill) {
			gfx_vertex_pack_range(&pk, lo, nv, out, wps, !ve);
			if (ve) GX2_DC_STORE(out, vbytes);
			pg.verts += nv;
		}
		static int cpu_from = -1; if (cpu_from < 0) { const char *e = getenv("NATIV_GX2_VPOS_FROM"); cpu_from = e ? atoi(e) : 0; }   /* (from that frame on: the interpreter is slow) */
		if (vs->cpu_pos && (int)frame_no >= cpu_from) {   /* (NATIV_GX2_VPOS=3) each vertex's position by the interpreter, in the last attribute */
			static UsseDraw lvd;
			for (uint32_t v = 0; v < nv; v++) {
				float pos[4] = {0, 0, 0, 1}; lvd = vdraw;
				uint32_t *rec = out + (size_t)v * wps;
				if (!gfx_vertex_position(vp, &lvd, d->vtex, rec, (int)npa, pos)) { static int said; if (!said++) fprintf(stderr, "gx2: VPOS=3: the interpreter can't run vertex program %#x\n", d->vprog); }
				memcpy(rec + (vs->nain - 1) * 4, pos, 16);
			}
		}
		if (!ie || ifill) {
			uint32_t *ip = (uint32_t *)r->ibuf, pos[3];
			for (uint32_t t = 0; t < ntri; t++) { gfx_prim_tri(d->prim, t, pos); for (int k = 0; k < 3; k++) *ip++ = index_at(d, pos[k]) - lo; }
			if (ie) GX2_DC_STORE(r->ibuf, ibytes);
		}
	}
	t1 = tnow(); pg.pack += t1 - t0; t0 = t1; pg.tris += ntri;
	/* the viewport (sceGxmSetViewport: screen = offset + scale * ndc; GX2's like SDL_GPU's: y from the top) and the region clip */
	const uint32_t vw = scene.width, vh = scene.height;
	if (d->viewport_set && !d->viewport_disabled) { r->vp[0] = d->vp_xoff - d->vp_xscale; r->vp[1] = d->vp_yoff + d->vp_yscale; r->vp[2] = 2.0f * d->vp_xscale; r->vp[3] = -2.0f * d->vp_yscale; }
	else { r->vp[0] = 0; r->vp[1] = 0; r->vp[2] = (float)vw; r->vp[3] = (float)vh; }
	int sx0 = 0, sy0 = 0, sx1 = (int)vw, sy1 = (int)vh;
	if (d->clip_mode == 0x80000000u) {
		if ((int)d->clip_xmin > sx0) sx0 = (int)d->clip_xmin;
		if ((int)d->clip_ymin > sy0) sy0 = (int)d->clip_ymin;
		if ((int)d->clip_xmax + 1 < sx1) sx1 = (int)d->clip_xmax + 1;
		if ((int)d->clip_ymax + 1 < sy1) sy1 = (int)d->clip_ymax + 1;
		if (sx1 < sx0) sx1 = sx0; if (sy1 < sy0) sy1 = sy0;
	}
	r->sc[0] = (uint32_t)sx0; r->sc[1] = (uint32_t)sy0; r->sc[2] = (uint32_t)(sx1 - sx0); r->sc[3] = (uint32_t)(sy1 - sy0);
	STAGE("draw: textures");
	/* textures */
	uint32_t srgb = 0, vsrgb = 0;
	for (int i = 0; i < fs->nsmp && i < 16; i++) {
		int u = fs->smp_units[i]; const GfxTexture *t = u >= 0 && u < 16 ? &d->tex[u] : 0; uint32_t g = 0;
		r->ftex[i] = bind_tex(t, &r->ftex_e[i], &g); sampler_for(t, &r->fsamp[i]);
		if (trace_on()) { const char *k = r->ftex[i] == &dummy_tex ? "DUMMY (white)" : r->ftex_e[i] ? "decoded from memory" : "target/depth";
			fprintf(stderr, "    ftex %d (unit %d): %#x fmt %#x %ux%u u%#x -> %s\n", i, u, t ? t->data : 0, t ? t->format : 0, t ? (uint32_t)t->width : 0u, t ? (uint32_t)t->height : 0u, t ? (uint32_t)t->u_mode : 0u, k); }
		if (g && u >= 0) srgb |= 1u << u;
	}
	if (fs->fetch && fs->nsmp < 24) { r->ftex[fs->nsmp] = &scene_t->tex; sampler_for(0, &r->fsamp[fs->nsmp]); }   /* (FRAGCOLOR: the target itself, read while drawn -- no copy yet) */
	for (int i = 0; i < vs->nsmp && i < 16; i++) {
		int u = vs->smp_units[i]; const GfxTexture *t = u >= 0 && u < 16 ? &d->vtex[u] : 0; uint32_t g = 0;
		r->vtex[i] = bind_tex(t, &r->vtex_e[i], &g); sampler_for(t, &r->vsamp[i]);
		if (g && u >= 0) vsrgb |= 1u << u;
	}
	t1 = tnow(); pg.tex += t1 - t0; t0 = t1;
	STAGE("draw: uniforms");
	/* the uniform blocks: built directly into the already-dcbz-zeroed arena blocks, stored little-endian */
	{	uint32_t *va = (uint32_t *)r->vub, *fa = (uint32_t *)r->fub;
		#define UB_U(dst, fld, val) ((dst)[offsetof(UsseDrawUniforms, fld) / 4] = bswap((uint32_t)(val)))
		#define UB_F(dst, fld, val) do { uint32_t _u; float _f = (val); memcpy(&_u, &_f, 4); (dst)[offsetof(UsseDrawUniforms, fld) / 4] = bswap(_u); } while (0)
		for (uint32_t i = 0; i < 256; i += 2) {
			uint32_t a = vdraw.sa[i].u, b = vdraw.sa[i + 1].u;
			if (a) va[i] = bswap(a);
			if (b) va[i + 1] = bswap(b);
		}
		for (uint32_t i = 0; i < 256; i += 2) {
			uint32_t a = fdraw.sa[i].u, b = fdraw.sa[i + 1].u;
			if (a) fa[i] = bswap(a);
			if (b) fa[i + 1] = bswap(b);
		}
		const int vz = d->viewport_set && !d->viewport_disabled;
		const float vz0 = vz ? d->vp_zoff : 0.0f, vz1 = vz ? d->vp_zscale : 1.0f;
		UB_F(va, viewport_z[0], vz0); UB_F(fa, viewport_z[0], vz0);
		UB_F(va, viewport_z[1], vz1); UB_F(fa, viewport_z[1], vz1);
		if (d->viewport_set && d->viewport_disabled) { UB_F(va, viewport_z[2], 2.0f / (float)vw); UB_F(va, viewport_z[3], 2.0f / (float)vh); }
		UB_U(va, vfetch[3], 0x3f800000u);
		if (vs->vf_hash) UB_U(va, vfetch[1], lo);
		if (vs->vf_hash) { for (int st = 0; st < 16; st++) if (vst.woff[st]) UB_U(va, stream[st][0], vst.woff[st]); }
		UB_U(fa, vfetch[2], usse_spirv_vary_ncomp(vl, 0)); UB_U(fa, vfetch[3], usse_spirv_vary_ncomp(vl, 1));
		if (srgb) UB_U(fa, tex_srgb[0], srgb);
		if (vsrgb) UB_U(va, tex_srgb[0], vsrgb);
		for (int u = 0; u < 16; u++) {
			if (d->tex[u].data) { const float b = GFX_TEX_LOD_BIAS(d->tex[u].format); if (b != 0.0f) UB_F(fa, lod_bias[u], b); }
			if (d->vtex[u].data) { const float b = GFX_TEX_LOD_BIAS(d->vtex[u].format); if (b != 0.0f) UB_F(va, lod_bias[u], b); }
		}
		uint32_t win_base0 = 0, win_len0 = 0;
		if (vs->nldst) {   /* the LDST windows: an equal share of the texture each, word w at texel w / 4 (row-major, the surface's pitch), component w % 4.
			 * Texel 0 is a stamp, new every draw: Cemu tells a texture's new bytes from its old by a hash of the first word of every 16
			 * bytes, checked once a frame (LatteTC_HasTextureChanged) -- bones that moved only in a texel's other three words came out of
			 * its cache stale at an arena address used before.
			 * One hashed word that always changes makes it reload the whole texture. (Not shown to fix the close-up: see docs/fase3.md) */
			uint32_t bases[8]; int nwin = 0;
			for (int k = 0; k < vs->nldst && k < 8; k++) { uint32_t b = vdraw.sa[vs->ldst_sa[k] & 255].u; int j = 0; for (; j < nwin && bases[j] != b; j++) {} if (j == nwin && b) bases[nwin++] = b; }
			/* each window's bytes: the texture's room shared out, at most NATIV_GX2_WIN_KB (default 4): God of War II's programs read at most
			 * ~0.75 KB past a pointer (NATIV_GX2_LDSTRANGE), and copying 64 KB a draw cost the console 60 ms a frame */
			const uint32_t room = (r->wtex.surface.width * USSE_LDST_TEXEL_WORDS - 4u) * 4u;   /* (the texture's bytes after the stamp) */
			uint32_t share = nwin ? (room / (uint32_t)nwin) & ~15u : 0;
			if (share > win_bytes_max()) share = win_bytes_max();
			r->wused = 16u + (uint32_t)nwin * share;
			/* the bytes about to be written (the stamp and the windows) zeroed in the cache first (dcbz): left out of the record's
			 * zeroing they cost a read of each line from memory (LDST windows 5 -> 22 ms a frame on the console); zeroed whole, the
			 * texture's ~35 KB, ~10 MB a frame written back for nothing */
			{ uint8_t *wi = (uint8_t *)r->wtex.surface.image; for (uint32_t o = 0; o < r->wused; o += 32) __asm__ volatile("dcbz 0,%0" :: "r"(wi + o) : "memory"); }
			{ static uint32_t stamp; uint32_t *img = (uint32_t *)r->wtex.surface.image; img[0] = ++stamp; img[1] = img[2] = img[3] = 0; }
			for (int k = 0; k < nwin; k++) {
				uint32_t len = bases[k] > 0xFFFFFFFFu - share ? 0 : share;
				const uint32_t woff = 4u + (uint32_t)k * (share / 4);
				UB_U(va, win[k][0], bases[k]); UB_U(va, win[k][1], len); UB_U(va, win[k][2], woff);
				if (k == 0) { win_base0 = bases[k]; win_len0 = len; }
				if (len) { const uint64_t tw = tnow(); win_copy(&r->wtex, woff, bases[k], len / 4); pg.win += tnow() - tw; pg.win_bytes += len; }
				if (trace_on()) { fprintf(stderr, "    SA:"); for (int q = 0; q < 80; q++) if (vdraw.sa[q].u) fprintf(stderr, " %d=%#x", q, vdraw.sa[q].u); fprintf(stderr, "\n"); }
				if (trace_on()) fprintf(stderr, "    window %d: SA%d = %#x, %u bytes at word %u (texture @%d): %08x %08x %08x %08x\n", k, vs->ldst_sa[k], bases[k], len, woff, vs->win_loc, RD32(bases[k]), RD32(bases[k] + 4), RD32(bases[k] + 8), RD32(bases[k] + 12));
			}
		}
		#undef UB_U
		#undef UB_F
		{	/* (diagnosis) NATIV_GX2_LDSTRANGE=n: every n frames, each windowed draw's load addresses (the interpreter, on up to 64 of its
			 * vertices) against its windows -- a load outside reads 0 on the GPU */
			static int every = -1; if (every < 0) { const char *e = getenv("NATIV_GX2_LDSTRANGE"); every = e ? atoi(e) : 0; }
			if (every > 0 && vs->nldst && frame_no % (uint32_t)every == 0) {
				extern uint32_t usse_ldst_lo, usse_ldst_hi; static UsseDraw lvd; const uint32_t wps = stride / 4, step = nv > 64 ? nv / 64 : 1;
				usse_ldst_lo = 0xFFFFFFFFu; usse_ldst_hi = 0;
				for (uint32_t v = 0; v < nv; v += step) { float pos[4]; lvd = vdraw; gfx_vertex_position(vp, &lvd, d->vtex, (const uint32_t *)r->vbuf + (size_t)v * wps, (int)npa, pos); }
				int in = 0; for (int k = 0; k < 8; k++) { const uint32_t wb = bswap(va[offsetof(UsseDrawUniforms, win[k][0]) / 4]), wl = bswap(va[offsetof(UsseDrawUniforms, win[k][1]) / 4]); if (wl && usse_ldst_lo >= wb && usse_ldst_hi <= wb + wl) in = 1; }
				fprintf(stderr, "gx2 ldst %u: v %#x verts %u reads %#x..%#x, window %#x +%u%s\n", frame_no, d->vprog, nv, usse_ldst_lo, usse_ldst_hi, win_base0, win_len0, in ? "" : "  <-- OUTSIDE");
			}
		}
		{	/* (diagnosis) NATIV_GX2_DUMPDRAW=<vprog hex>:<frame>: that program's draws of that frame to <NATIV_GX2_DUMP or the SD>/draw_*.bin --
			 * its uniform block (host order), the window texture's first 256 texels, the vertex records, and the interpreter's positions:
			 * enough to run the GLSL Cemu got on a PC and compare (nativ-wiiu/tools/replay_draw) */
			static uint32_t dp = 1, df; if (dp == 1) { const char *e = getenv("NATIV_GX2_DUMPDRAW"); dp = 0; if (e) { dp = (uint32_t)strtoul(e, 0, 16); const char *c = strchr(e, ':'); df = c ? (uint32_t)atoi(c + 1) : 0; } }
			static int nd;
			static uint32_t dframe; static int dlarge = -1; if (dlarge < 0) dlarge = getenv("NATIV_GX2_DUMPDRAW_MIN") ? atoi(getenv("NATIV_GX2_DUMPDRAW_MIN")) : 0;
			if (dp && d->vprog == dp && frame_no >= df && nd < 8 && nv >= (uint32_t)dlarge && (!dframe || dframe == frame_no)) {   /* (NATIV_GX2_DUMPDRAW_MIN=n: only draws of n vertices or more, from the first frame that has one) */
				dframe = frame_no;
				char path[256]; snprintf(path, sizeof path, "fs:/vol/external01/nativ/dump/draw_%08x_%u_%d.bin", d->vprog, frame_no, nd++);
				FILE *f = fopen(path, "wb");
				if (f) {
					const uint32_t wps = stride / 4, hdr[6] = { 0x4e445257u, ub / 4, 256, nv, wps, (uint32_t)vs->nain };
					static uint32_t vu_tmp[sizeof(UsseDrawUniforms) / 4];
					for (uint32_t i = 0; i < ub / 4; i++) vu_tmp[i] = bswap(va[i]);
					fwrite(hdr, 4, 6, f); fwrite(vu_tmp, 4, ub / 4, f);
					const uint32_t *img = (const uint32_t *)r->wub; uint32_t tw[1024]; for (int i = 0; i < 1024; i++) tw[i] = img ? img[i] : 0;
					fwrite(tw, 4, 1024, f);
					fwrite(r->vbuf, 4, (size_t)nv * wps, f);
					static UsseDraw lvd;
					for (uint32_t v = 0; v < nv; v++) { float pos[4] = {0, 0, 0, 1}; lvd = vdraw; if (v < 256) gfx_vertex_position(vp, &lvd, d->vtex, (const uint32_t *)r->vbuf + (size_t)v * wps, (int)npa, pos); fwrite(pos, 4, 4, f); }   /* (the first 256: the interpreter is slow) */
					fclose(f);
					fprintf(stderr, "gx2: dumped draw %s (%u vertices)\n", path, nv);
				}
			}
		}
	}
	t1 = tnow(); pg.unif += t1 - t0; t0 = t1;
	STAGE("draw: state and flush");
	/* depth, stencil, blend, mask, cull */
	const int has_depth = scene_d != 0;
	const int ds_depth_ok = !scene.ds_data || (scene.ds_format & 0x00044000u) != 0, ds_stencil_ok = !scene.ds_data || (scene.ds_format & 0x00022000u) != 0;
	r->depth_test = has_depth && ds_depth_ok; r->depth_write = r->depth_test && d->depth_write; r->depth_func = (uint8_t)(d->depth_func & 7);
	r->stencil_test = has_depth && ds_stencil_ok && (d->stencil_func != 7 || d->stencil_fail || d->depth_fail || d->depth_pass);
	r->sfunc = d->stencil_func & 7; r->sfail = d->stencil_fail & 7; r->zfail = d->depth_fail & 7; r->zpass = d->depth_pass & 7;
	r->scmask = d->stencil_cmask; r->swmask = d->stencil_wmask; r->sref = d->stencil_ref;
	{	static int nods = -1; if (nods < 0) { const char *e = getenv("NATIV_GX2_NODS"); nods = e ? atoi(e) : 0; }   /* (diagnosis) 1: no depth test, 2: no stencil test, 3: neither */
		if (nods & 1) r->depth_test = r->depth_write = 0;
		if (nods & 2) r->stencil_test = 0; }
	const int cf = d->blend.color_func, af = d->blend.alpha_func;
	if (d->blend.present && (cf || af)) {
		r->blend = 1;
		r->csrc = cf == 0 || cf >= 4 ? GX2_BLEND_MODE_ONE : d->blend.color_src < 10 ? gx2_factor[d->blend.color_src] : GX2_BLEND_MODE_ONE;
		r->cdst = cf == 0 ? GX2_BLEND_MODE_ZERO : cf >= 4 ? GX2_BLEND_MODE_ONE : d->blend.color_dst < 10 ? gx2_factor[d->blend.color_dst] : GX2_BLEND_MODE_ONE;
		r->cop = gx2_combine[cf < 6 ? cf : 1];
		r->asrc = af == 0 || af >= 4 ? GX2_BLEND_MODE_ONE : d->blend.alpha_src < 10 ? gx2_factor[d->blend.alpha_src] : GX2_BLEND_MODE_ONE;
		r->adst = af == 0 ? GX2_BLEND_MODE_ZERO : af >= 4 ? GX2_BLEND_MODE_ONE : d->blend.alpha_dst < 10 ? gx2_factor[d->blend.alpha_dst] : GX2_BLEND_MODE_ONE;
		r->aop = gx2_combine[af < 6 ? af : 1];
	}
	r->mask = 0xf;
	if (d->fp_disabled) r->mask = 0;
	else if (d->blend.present) r->mask = (uint8_t)((d->blend.mask & 2 ? 1 : 0) | (d->blend.mask & 4 ? 2 : 0) | (d->blend.mask & 8 ? 4 : 0) | (d->blend.mask & 1 ? 8 : 0));
	static int cull = -1; if (cull < 0) { const char *e = getenv("NATIV_GX2_CULL"); cull = e ? atoi(e) : 0; }
	if (cull && d->cull) { const int back = (d->cull == 1) == (cull == 1); r->cull_back = back; r->cull_front = !back; }
	r->vs = vs; r->fs = fs; r->gcull = (uint8_t)d->cull;
	{	/* (diagnosis) NATIV_GX2_BONES=<vprog hex>: that program's bone indices (record words 12 and 13, floats) against its window */
		static uint32_t bp = 1; if (bp == 1) { const char *e = getenv("NATIV_GX2_BONES"); bp = e ? (uint32_t)strtoul(e, 0, 16) : 0; }
		if (bp && d->vprog == bp && frame_no % 30 == 0) {
			const uint32_t wps = stride / 4, *out = (const uint32_t *)r->vbuf; float mn = 1e9f, mx = -1e9f; int nonint = 0;
			for (uint32_t v = 0; v < nv; v++) for (int k = 12; k < 14; k++) { float f; memcpy(&f, &out[(size_t)v * wps + k], 4); if (f < mn) mn = f; if (f > mx) mx = f; if (f != (float)(int)f) nonint++; }
			const uint32_t s16 = vdraw.sa[16].u, s20 = vdraw.sa[20].u;
			fprintf(stderr, "gx2 bones %u: v %#x verts %u bone idx %g..%g (%d not whole) SA16 %#x SA20 %#x -> bytes %d..%d of the window\n", frame_no, d->vprog, nv, mn, mx, nonint, s16, s20,
			        (int)mn * (int16_t)s20 + 4, (int)mx * (int16_t)s20 + 4 + 124);
		}
	}
	if (trace_on()) {
		fprintf(stderr, "gx2 trace %u: draw v %#x f %#x prim %u n %u (verts %u..%u, %u words) vp %g,%g %gx%g z %g/%g%s sc %u,%u %ux%u depth %d/%d f%u stencil %d blend %d %u/%u mask %x cull %d nwin %d\n",
		        frame_no, d->vprog, d->fprog, kind, d->count, lo, hi, npa, r->vp[0], r->vp[1], r->vp[2], r->vp[3], d->vp_zoff, d->vp_zscale, d->viewport_disabled ? " (off)" : "",
		        r->sc[0], r->sc[1], r->sc[2], r->sc[3], r->depth_test, r->depth_write, r->depth_func, r->stencil_test, r->blend, r->csrc, r->cdst, r->mask, d->cull, vs->nldst);
		for (int i = 0; i < fs->nsmp && i < 16; i++) { int u = fs->smp_units[i]; const GfxTexture *t = u >= 0 && u < 16 ? &d->tex[u] : 0;
			fprintf(stderr, "    tex %d unit %d: %#x %ux%u fmt %#x u%#x -> %s\n", i, u, t ? t->data : 0, t ? t->width : 0, t ? t->height : 0, t ? t->format : 0, t ? t->u_mode : 0,
			        r->ftex[i] == &dummy_tex ? "dummy" : r->ftex_e[i] ? "texture" : "target"); }
		const float *pf = (const float *)r->vbuf;
		fprintf(stderr, "    v0 words %08x %08x %08x %08x | %g %g %g %g\n", ((uint32_t *)r->vbuf)[0], ((uint32_t *)r->vbuf)[1], ((uint32_t *)r->vbuf)[2], ((uint32_t *)r->vbuf)[3], pf[0], pf[1], pf[2], pf[3]);
		if (nv <= 4) for (uint32_t v = 0; v < nv; v++) { const float *q = pf + (size_t)v * (stride / 4); fprintf(stderr, "    v%u (%u words):", v, stride / 4); for (uint32_t k = 0; k < stride / 4 && k < 16; k++) fprintf(stderr, " %g", q[k]); fprintf(stderr, "\n"); }
		fprintf(stderr, "    vSA:"); for (int q = 0; q < 16; q++) fprintf(stderr, " %g", vdraw.sa[q].f); fprintf(stderr, "\n");
		fprintf(stderr, "    fSA:"); for (int q = 0; q < 16; q++) fprintf(stderr, " %08x", fdraw.sa[q].u); fprintf(stderr, "\n");
	}
	if (dbg_sync == 2) { DCFlushRange(r->data, r->data_size); if (r->wub) DCFlushRange(r->wub, r->wtex.surface.imageSize); }
	else if (r->wub) {   /* single flush from r->data through used window bytes; push() issues the sync fence */
		const uint32_t flen = (uint32_t)((uint8_t *)r->wub - (uint8_t *)r->data) + (r->wused ? r->wused : 16u);
		GX2_DC_STORE_NOSYNC(r->data, flen);
	} else GX2_DC_STORE_NOSYNC(r->data, r->data_size);
	n_draws++; pg.draws++; f_out++; f_tris += ntri; if (vs->nldst) { f_skin++; f_skinv += nv; }
	if (f_scenes && f_scenes <= 12) { f_sc[f_scenes - 1][1]++; if (vs->nldst) f_sc[f_scenes - 1][2] += nv; }
	STAGE("draw: queue");
	push(C_DRAW, r);
	STAGE("-");
	pg.rest += tnow() - t0;
}
static void w_present(uint32_t base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t format) {
	(void)pitch; (void)format;
	frame_no++;
	static int freeze = -1; if (freeze < 0) { const char *e = getenv("NATIV_GX2_FREEZE"); freeze = e ? atoi(e) : 0; }   /* (diagnosis) NATIV_GX2_FREEZE=n: the screen keeps frame n */
	Target *t = 0;
	for (int i = 0; i < ntargets; i++) if (targets[i].addr == base) { t = &targets[i]; break; }
	if (!t) { extern void window_present(uint32_t, uint32_t, uint32_t, uint32_t); window_present(base, width, height, pitch); }   /* (a frame no scene drew: the CPU's copy) */
	PresentRec *r = (PresentRec *)arena_alloc(sizeof *r);
	if (!r) return;
	r->fno = frame_no; r->f_in = f_in; r->f_out = f_out; r->f_skin = f_skin; r->f_tris = f_tris; r->f_skinv = f_skinv; r->f_scenes = f_scenes;
	memcpy(r->sc, f_sc, sizeof f_sc);
	f_in = f_out = f_skin = f_tris = f_skinv = f_scenes = 0;
	r->t = t; r->w = width; r->h = height; r->freeze = !freeze || !t ? 0 : (int)frame_no == freeze ? 1 : (int)frame_no > freeze ? 2 : 0;
	push(C_PRESENT, r);
	if (log_on() && frame_no % 300 == 1) fprintf(stderr, "gx2: frame %u: %u draws so far, %u skipped, %d shaders (%d failed; %u from the cache in %u ms, %u compiled in %u ms), %d targets, %d textures\n", frame_no, n_draws, n_skipped, nshaders, nshader_fail, n_cache_hits, (unsigned)(t_cache_us / 1000), n_compiled, (unsigned)(t_compile_us / 1000), ntargets, ntex);
	/* (the game runs at most two frames ahead of the screen) */
	{	const uint64_t t = tnow();
		pthread_mutex_lock(&q_m);
		presents_queued++;
		while (presents_queued > 2) { space_waiters++; pthread_cond_wait(&space_cv, &q_m); space_waiters--; }
		pthread_mutex_unlock(&q_m);
		pg.throttle += tnow() - t;
	}
	{	static uint64_t last; const uint64_t now = tnow();
		if (last) { pg.frame += now - last; pg.frames++; }
		last = now;
		const int every = prof_every();
		if (every > 0 && pg.frames && pg.frames % (uint64_t)every == 0) prof_report();
		STAGE("present: sweep"); GH_SWEEP();
		vc_sweep(); tex_scan(); STAGE("-");
	}
}
void gfx_gpu_frame_queued(void) {}
void gfx_gpu_guest_reading(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void gfx_gpu_guest_writing(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void gfx_gpu_guest_written(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
int gfx_gpu_mv_on(void) { return 0; }
int gfx_gpu_readbacks_due(void **fences, int max) { (void)fences; (void)max; return 0; }
void gfx_gpu_readbacks_wait(void **fences, int n) { (void)fences; (void)n; }
int gfx_gpu_scene_open_on(uint32_t base) { (void)base; return 0; }
int gfx_gpu_transfer_downscale(uint32_t src, uint32_t sw, uint32_t sh, uint32_t sstride, uint32_t dst, uint32_t dstride) { (void)src; (void)sw; (void)sh; (void)sstride; (void)dst; (void)dstride; return 0; }
int gfx_gpu_transfer_fill(uint32_t base, uint32_t w, uint32_t h, uint32_t stride, uint32_t color, uint32_t bytes) { (void)base; (void)w; (void)h; (void)stride; (void)color; (void)bytes; return 0; }
void gfx_gpu_shader_prep_tick(void) {}

/* ---------------------------------------------------------------- the debug keys (the console has no debugger: what to try is
 * switched from the GamePad, each change in the log). Hold L+R and press:
 *   up / down  show a render target instead of the frame (0: the frame; 1..n: the backend's targets in the order they were made)
 *   A          z clip on/off                  B  depth/stencil tests: depth off, stencil off, both off, as the game asks
 *   X          backface culling: off, the game's, the game's reversed       Y  every texture invalidated before every draw
 *   ZL         the LDST windows' byte order (swapped / the guest's)          ZR  their components' order (xor 1, 2, 3, 0; 128-bit texels only)
 *   left       the vertex and index caches off/on                           right  sampled depth buffers off (white) / on
 *   minus      the next 6 frames saved to nativ/shots (fNNNNN.ppm)
 * NATIV_DEBUG_KEYS=0: off */
#include <vpad/input.h>
extern volatile uint32_t wiiu_vpad_hold;
static int dbg_show, dbg_nodepth, dbg_cull, dbg_inv, dbg_capture;   /* dbg_capture: frames still to save (L+R+minus) */
/* (the main thread, at a present) the target the frame shows, copied by the GPU into a linear surface and written to
 * fs:/vol/external01/nativ/shots/f<frame>.ppm: the console's own pixels, frames in a row, to see what flickers */
static void dbg_capture_frame(const GX2Texture *src, uint32_t w, uint32_t h, uint32_t frame) {
	static GX2Surface lin; static uint32_t lw, lh;
	if (!lin.image || lw != w || lh != h) {
		if (lin.image) MEMFreeToDefaultHeap(lin.image);
		memset(&lin, 0, sizeof lin);
		lin.dim = GX2_SURFACE_DIM_TEXTURE_2D; lin.width = w; lin.height = h; lin.depth = 1; lin.mipLevels = 1;
		lin.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; lin.aa = GX2_AA_MODE1X; lin.use = GX2_SURFACE_USE_TEXTURE; lin.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
		GX2CalcSurfaceSizeAndAlignment(&lin);
		lin.image = gpu_alloc(lin.imageSize, lin.alignment); lw = w; lh = h;
		if (!lin.image) { fprintf(stderr, "debug: no memory to capture a frame\n"); return; }
	}
	GX2CopySurface(&src->surface, 0, 0, &lin, 0, 0);
	GX2DrawDone();
	DCInvalidateRange(lin.image, lin.imageSize);
	static int dir; if (!dir) { mkdirs("fs:/vol/external01/nativ/shots"); dir = 1; }
	char path[128]; snprintf(path, sizeof path, "fs:/vol/external01/nativ/shots/f%05u.ppm", frame);
	FILE *f = fopen(path, "wb");
	if (!f) { fprintf(stderr, "debug: can't write %s\n", path); return; }
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	static uint8_t row[3 * 4096];
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *px = (const uint8_t *)lin.image + (size_t)y * lin.pitch * 4;
		for (uint32_t x = 0; x < w && x < 4096; x++) { row[3 * x] = px[4 * x]; row[3 * x + 1] = px[4 * x + 1]; row[3 * x + 2] = px[4 * x + 2]; }
		fwrite(row, 1, 3 * (size_t)w, f);
	}
	fclose(f);
	fprintf(stderr, "debug: frame %u saved to %s\n", frame, path);
}
/* the bloom self-test (NATIV_GX2_AUTOTEST=0 off): a target new past frame 600 (GoW II's sky bloom: 192x128) starts it 90 frames
 * later -- the L+R+X skip tests 0..4 in turn, 20 frames each, and the 15th frame of each saved with every target (dbg_capture,
 * auto_dump), so one walk into the area tells which pass whitens the frame without any keys */
static int auto_dump;
static void autotest_tick(void) {
	static int on = -1, seen_nt, done; static uint32_t start;
	if (on < 0) { const char *e = getenv("NATIV_GX2_AUTOTEST"); on = e && atoi(e) != 0; }   /* (off by default since the white screen was found: NATIV_GX2_AUTOTEST=1) */
	if (!on || done) return;
	if (!start) { if (frame_no > 600 && seen_nt && ntargets > seen_nt) { start = frame_no + 90; fprintf(stderr, "debug: autotest: target %d new at frame %u, test from frame %u\n", ntargets, frame_no, start); } seen_nt = ntargets; return; }
	if (frame_no < start) return;
	const uint32_t k = frame_no - start, s = k / 20, f = k % 20;
	skipk_init();
	if (s > (uint32_t)nskipk + 1) { dbg_skipk = 0; done = 1; fprintf(stderr, "debug: autotest done\n"); return; }
	if (f == 0) { dbg_skipk = (int)s; fprintf(stderr, "debug: autotest: skip test %d\n", dbg_skipk); }
	if (f == 15 && !dbg_capture) { dbg_capture = 1; auto_dump = 1; }
}
static void dbg_keys(void) {
	autotest_tick();
	{	static int s = -1; if (s < 0) { const char *e = getenv("NATIV_DEBUG_SHOW"); s = e ? atoi(e) : 0; }   /* (L+R+up/down's target shown, from the start: Cemu runs) */
		if (s > 0 && s <= ntargets) { dbg_show = s; s = 0; fprintf(stderr, "debug: showing target %d (NATIV_DEBUG_SHOW)\n", dbg_show); } }
	{	static int s = -1; if (s < 0) { const char *e = getenv("NATIV_DEBUG_SKIPK"); s = e ? atoi(e) : 0; }   /* (L+R+X's skip test, from the start) */
		if (s > 0) { skipk_init(); dbg_skipk = s; s = 0; } }
	static int on = -1; if (on < 0) { const char *e = getenv("NATIV_DEBUG_KEYS"); on = !(e && *e == '0'); }
	if (!on) return;
	{	static int at = -1; if (at < 0) { const char *e = getenv("NATIV_DEBUG_CAPTURE_AT"); at = e ? atoi(e) : 0; }   /* (the capture at that frame, without the keys) */
		if (at > 0 && (int)frame_no >= at) { at = 0; dbg_capture = capture_n(); fprintf(stderr, "debug: saving 6 frames from frame %u (NATIV_DEBUG_CAPTURE_AT)\n", frame_no); }
	}
	static uint32_t prev; const uint32_t h = wiiu_vpad_hold, press = h & ~prev; prev = h;
	if ((h & (VPAD_BUTTON_L | VPAD_BUTTON_R)) != (VPAD_BUTTON_L | VPAD_BUTTON_R) || !press) return;
	if (press & (VPAD_BUTTON_UP | VPAD_BUTTON_DOWN)) {
		const int n = ntargets + 1;
		dbg_show = (dbg_show + ((press & VPAD_BUTTON_UP) ? 1 : n - 1)) % n;
		if (dbg_show) { const Target *t = &targets[dbg_show - 1]; fprintf(stderr, "debug: showing target %d of %d: %#x %ux%u\n", dbg_show, ntargets, t->addr, t->w, t->h); }
		else fprintf(stderr, "debug: showing the frame\n");
	}
	if (press & VPAD_BUTTON_A) { zclip_on(); dbg_zclip = !dbg_zclip; fprintf(stderr, "debug: z clip %s\n", dbg_zclip ? "ON" : "off"); }
	if (press & VPAD_BUTTON_B) { dbg_nodepth = (dbg_nodepth + 1) & 3; fprintf(stderr, "debug: depth/stencil tests %s\n", dbg_nodepth == 0 ? "as the game asks" : dbg_nodepth == 1 ? "depth OFF" : dbg_nodepth == 2 ? "stencil OFF" : "both OFF"); }
	if (press & VPAD_BUTTON_X) {   /* (was the culling toggle: NATIV_GX2_CULL still sets it) */
		skipk_init(); dbg_skipk = (dbg_skipk + 1) % (nskipk + 2);
		if (!dbg_skipk) fprintf(stderr, "debug: every draw drawn (skip test off)\n");
		else if (dbg_skipk == nskipk + 1) fprintf(stderr, "debug: skip test %d: draws of ALL %d programs left out\n", dbg_skipk, nskipk);
		else fprintf(stderr, "debug: skip test %d: draws of program %#x left out\n", dbg_skipk, skipk[dbg_skipk - 1]);
	}
	if (press & VPAD_BUTTON_ZL) { dbg_invbatch = !dbg_invbatch; inv_pos = 0; fprintf(stderr, "debug: GPU caches invalidated %s\n", dbg_invbatch ? "once a command run (batched)" : "before every draw"); }
	if (press & VPAD_BUTTON_ZR) { if (win_le < 0) win_layout_init(); win_perm = (win_perm + 1) & 3; fprintf(stderr, "debug: LDST window components xor %d\n", win_perm); }
	if (press & VPAD_BUTTON_LEFT) { vc_on(); vc_state = !vc_state; fprintf(stderr, "debug: vertex and index caches %s\n", vc_state ? "ON" : "off"); }
	if (press & VPAD_BUTTON_RIGHT) { dbg_nodepthtex = !dbg_nodepthtex; fprintf(stderr, "debug: sampled depth buffers %s\n", dbg_nodepthtex ? "OFF (white)" : "converted (normal)"); }
	if (press & VPAD_BUTTON_PLUS) { dbg_sync = (dbg_sync + 1) % 4; fprintf(stderr, "debug: sync %s\n", dbg_sync == 0 ? "as usual" : dbg_sync == 1 ? "GX2DrawDone after every draw" : dbg_sync == 2 ? "each draw's whole data flushed" : "every GPU cache invalidated, all memory, before every draw"); }
	if (press & VPAD_BUTTON_MINUS) { extern void wiiu_threads_summary(void); wiiu_threads_summary(); trace_dyn = frame_no + 2; dbg_capture = capture_n(); fprintf(stderr, "debug: saving the next %d frames", dbg_capture); fprintf(stderr, " to fs:/vol/external01/nativ/shots\n"); }
	if (press & VPAD_BUTTON_Y) { dbg_inv = !dbg_inv; fprintf(stderr, "debug: every texture invalidated every draw %s\n", dbg_inv ? "ON" : "off"); }
	if (press & VPAD_BUTTON_STICK_R) { vf_state = !vfetch_on(); fprintf(stderr, "debug: vertex fetch %s (frame %u)\n", vf_state ? "on the GPU" : "on the CPU (records)", frame_no); }
	if (press) { extern void plat_wiiu_log_flush(void); plat_wiiu_log_flush(); }   /* (only after a debug key: every main-thread step wrote the log to the card before, 2026-12-01) */
}

/* ---------------------------------------------------------------- the main thread: GX2 */
static GX2ContextState *ctx;
/* The LDST windows' self-test (NATIV_GX2_WIN_TEST, default on; 0 off), at start-up: a vertex shader reads every word of a
 * window-sized buffer holding a known pattern -- from the texture, and from the uniform block, each of the 8 layouts
 * win_copy knows (bytes as the guest's or swapped, components xor 0..3) -- and writes it as a point's colour into an RGBA8
 * target the CPU reads back. What the console's GPU really returns, not guessed from photos: the result goes to the log
 * and the first transport + layout that reads every word right is taken (texture first) */
static const char st_vs_tex[] =
	"#version 450\n"
	"layout(binding = 0) uniform usampler2D NS0;\n"
	"layout(location = 0) out vec4 o0;\n"
	"void main() {\n"
	"  uint k = uint(gl_VertexID); uint t = k >> 2u;\n"
	"  uvec4 v = texelFetch(NS0, ivec2(int(t & 4095u), int(t >> 12u)), 0);\n"
	"  uint c = k & 3u; uint w = c == 0u ? v.x : (c == 1u ? v.y : (c == 2u ? v.z : v.w));\n"
	"  o0 = vec4(float(w & 255u), float((w >> 8u) & 255u), float((w >> 16u) & 255u), float(w >> 24u)) / 255.0;\n"
	"  gl_Position = vec4((float(k & 127u) + 0.5) / 64.0 - 1.0, (float(k >> 7u) + 0.5) / 33.0 - 1.0, 0.0, 1.0);\n"
	"}\n";
static const char st_vs_ubo[] =
	"#version 450\n"
	"layout(binding = 1, std140) uniform NWIN { uvec4 w[4096]; } nwin;\n"
	"layout(location = 0) out vec4 o0;\n"
	"void main() {\n"
	"  uint k = uint(gl_VertexID); uint t = k >> 2u;\n"
	"  uvec4 v = nwin.w[t];\n"
	"  uint c = k & 3u; uint w = c == 0u ? v.x : (c == 1u ? v.y : (c == 2u ? v.z : v.w));\n"
	"  o0 = vec4(float(w & 255u), float((w >> 8u) & 255u), float((w >> 16u) & 255u), float(w >> 24u)) / 255.0;\n"
	"  gl_Position = vec4((float(k & 127u) + 0.5) / 64.0 - 1.0, (float(k >> 7u) + 0.5) / 33.0 - 1.0, 0.0, 1.0);\n"
	"}\n";
static const char st_ps[] =
	"#version 450\n"
	"layout(location = 0) in vec4 a0;\n"
	"layout(location = 0) out vec4 o0;\n"
	"void main() { o0 = a0; }\n";
static uint32_t st_pattern(uint32_t i) { uint32_t v = i * 0x9E3779B1u ^ 0x5BD1E995u; return v ^ (v >> 13); }
static void win_selftest(void) {
	const char *e = getenv("NATIV_GX2_WIN_TEST");
	if (e && !strcmp(e, "0")) return;
	if (!cafe_up) { InitGLSLCompiler(); cafe_up = 1; fprintf(stderr, "gx2: CafeGLSL %s\n", GetGLSLCompilerVersion()); }
	char info[1024];
	GX2VertexShader *vs[2] = {0, 0}; GX2PixelShader *ps = 0;
	CompileVertexShader(st_vs_tex, GLSL_COMPILE_BLOCK, &vs[0], info, sizeof info, GLSL_COMPILER_FLAG_NONE);
	if (!vs[0]) fprintf(stderr, "gx2: window test: texture shader: %s\n", info);
	CompileVertexShader(st_vs_ubo, GLSL_COMPILE_BLOCK, &vs[1], info, sizeof info, GLSL_COMPILER_FLAG_NONE);
	if (!vs[1]) fprintf(stderr, "gx2: window test: block shader: %s\n", info);
	CompilePixelShader(st_ps, GLSL_COMPILE_BLOCK, &ps, info, sizeof info, GLSL_COMPILER_FLAG_NONE);
	if (!ps) { fprintf(stderr, "gx2: window test: pixel shader: %s\n", info); return; }
	DCFlushRange(ps->program, ps->size);
	for (int k = 0; k < 2; k++) if (vs[k]) DCFlushRange(vs[k]->program, vs[k]->size);
	/* the buffer: the windows' texture's shape */
	GX2Texture tex = *win_template();
	const uint32_t nw = tex.surface.width * 4u;   /* (words) */
	const uint32_t W = 128, H = (nw + 127) / 128;
	if (H > 66) { fprintf(stderr, "gx2: window test: %u words, more than the target holds\n", nw); return; }
	tex.surface.image = gpu_alloc(tex.surface.imageSize, tex.surface.alignment > 256 ? tex.surface.alignment : 256);
	uint32_t *gsrc = (uint32_t *)malloc((size_t)nw * 4);
	GX2ColorBuffer cb; memset(&cb, 0, sizeof cb);
	GX2Surface *cs = &cb.surface;
	cs->dim = GX2_SURFACE_DIM_TEXTURE_2D; cs->width = W; cs->height = 66; cs->depth = 1; cs->mipLevels = 1;
	cs->format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; cs->aa = GX2_AA_MODE1X; cs->use = GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER; cs->tileMode = GX2_TILE_MODE_DEFAULT;
	GX2CalcSurfaceSizeAndAlignment(cs);
	cs->image = gpu_alloc(cs->imageSize, cs->alignment);
	cb.viewNumSlices = 1; GX2InitColorBufferRegs(&cb);
	GX2Surface lin; memset(&lin, 0, sizeof lin);
	lin.dim = GX2_SURFACE_DIM_TEXTURE_2D; lin.width = W; lin.height = 66; lin.depth = 1; lin.mipLevels = 1;
	lin.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; lin.aa = GX2_AA_MODE1X; lin.use = GX2_SURFACE_USE_TEXTURE; lin.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
	GX2CalcSurfaceSizeAndAlignment(&lin);
	lin.image = gpu_alloc(lin.imageSize, lin.alignment);
	GX2FetchShader fs; memset(&fs, 0, sizeof fs);
	fs.size = GX2CalcFetchShaderSizeEx(0, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
	fs.program = gpu_alloc(fs.size, GX2_SHADER_PROGRAM_ALIGNMENT);
	if (!tex.surface.image || !gsrc || !cs->image || !lin.image || !fs.program) { fprintf(stderr, "gx2: window test: no memory\n"); return; }
	GX2InitFetchShaderEx(&fs, (uint8_t *)fs.program, 0, 0, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
	DCFlushRange(fs.program, fs.size);
	GX2Sampler smp; GX2InitSampler(&smp, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
	const uint32_t w0 = 4, n = nw - 8;   /* (as the draws: the stamp texel first) */
	for (uint32_t i = 0; i < n; i++) { const uint32_t v = st_pattern(i); gsrc[i] = LE32(v); }   /* (the guest's bytes of value v) */
	int found[2] = {0, 0}, found_le[2] = {0, 0}, found_perm[2] = {0, 0};
	const int keep_le = win_le, keep_perm = win_perm;
	for (int ubo = 0; ubo < 2; ubo++) {
		if (!vs[ubo]) continue;
		uint32_t wsz; const int loc = ubo ? find_block(vs[ubo]->uniformBlocks, vs[ubo]->uniformBlockCount, "NWIN", "nwin", &wsz) : find_sampler(vs[ubo]->samplerVars, vs[ubo]->samplerVarCount, 0);
		if (loc < 0) { fprintf(stderr, "gx2: window test: %s: no binding found\n", ubo ? "block" : "texture"); continue; }
		for (int lay = 0; lay < 8; lay++) {
			win_le = lay >> 2; win_perm = lay & 3;
			memset(tex.surface.image, 0, tex.surface.imageSize);
			win_copy_src(&tex, w0, gsrc, n);
			DCFlushRange(tex.surface.image, tex.surface.imageSize);
			GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_TEXTURE | GX2_INVALIDATE_MODE_UNIFORM_BLOCK, tex.surface.image, tex.surface.imageSize);
			GX2SetContextState(ctx);
			GX2ClearColor(&cb, 0, 0, 0, 0);
			GX2SetContextState(ctx);
			GX2SetColorBuffer(&cb, GX2_RENDER_TARGET_0);
			GX2SetViewport(0, 0, (float)W, 66.0f, 0.0f, 1.0f); GX2SetScissor(0, 0, W, 66);
			GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
			GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
			GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, 0, 0, 0, 0, 0, 0, 0);
			GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
			GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
			GX2SetPointSize(1.0f, 1.0f);
			GX2SetFetchShader(&fs); GX2SetVertexShader(vs[ubo]); GX2SetPixelShader(ps);
			if (ubo) GX2SetVertexUniformBlock((uint32_t)loc, tex.surface.imageSize, tex.surface.image);
			else { GX2SetVertexTexture(&tex, (uint32_t)loc); GX2SetVertexSampler(&smp, (uint32_t)loc); }
			GX2DrawEx(GX2_PRIMITIVE_MODE_POINTS, nw, 0, 1);
			GX2CopySurface(cs, 0, 0, &lin, 0, 0);
			GX2DrawDone();
			DCInvalidateRange(lin.image, lin.imageSize);
			/* word k at pixel (k % 128, row k / 128) -- or that row counted from the bottom: whichever matches more */
			uint32_t good[2] = {0, 0}, first_bad[2] = {~0u, ~0u}, got_bad[2] = {0, 0};
			for (int flip = 0; flip < 2; flip++)
				for (uint32_t k = w0; k < w0 + n; k++) {
					const uint32_t row = k / W, y = flip ? 65u - row : row;
					const uint8_t *px = (const uint8_t *)lin.image + ((size_t)y * lin.pitch + k % W) * 4;
					const uint32_t got = px[0] | (uint32_t)px[1] << 8 | (uint32_t)px[2] << 16 | (uint32_t)px[3] << 24;
					if (got == st_pattern(k - w0)) good[flip]++;
					else if (first_bad[flip] == ~0u) { first_bad[flip] = k - w0; got_bad[flip] = got; }
				}
			const int f = good[1] > good[0];
			fprintf(stderr, "gx2: window test: %s, bytes %s, xor %d: %u of %u words right%s", ubo ? "block  " : "texture", win_le ? "as guest's" : "swapped   ", win_perm, good[f], n, f ? " (rows flipped)" : "");
			if (first_bad[f] != ~0u) fprintf(stderr, "; first wrong: word %u got %08x, wanted %08x", first_bad[f], got_bad[f], st_pattern(first_bad[f]));
			fprintf(stderr, "\n");
			if (lay == 0 || good[f] == n) {   /* (the raw first words, to work a layout out by hand) */
				fprintf(stderr, "    first words read:");
				for (uint32_t k = w0; k < w0 + 8; k++) { const uint32_t y = f ? 65u : 0u; const uint8_t *px = (const uint8_t *)lin.image + ((size_t)y * lin.pitch + k) * 4; fprintf(stderr, " %08x", px[0] | (uint32_t)px[1] << 8 | (uint32_t)px[2] << 16 | (uint32_t)px[3] << 24); }
				fprintf(stderr, " (wanted %08x %08x ...)\n", st_pattern(0), st_pattern(1));
			}
			if (good[f] == n && !found[ubo]) { found[ubo] = 1; found_le[ubo] = win_le; found_perm[ubo] = win_perm; }
		}
	}
	win_le = keep_le; win_perm = keep_perm;
	/* the transport: NATIV_GX2_WIN_UBO's, else the texture if it read right, else the block; its layout the one that read right */
	int ubo = getenv("NATIV_GX2_WIN_UBO") ? win_ubo_mode() : (found[0] ? 0 : found[1] ? 1 : -1);
	if (ubo >= 0 && found[ubo] && !getenv("NATIV_GX2_WIN_LE") && !getenv("NATIV_GX2_WIN_XOR") && !getenv("NATIV_GX2_WIN_LAYOUT")) {
		win_ubo_forced = ubo; win_le = found_le[ubo]; win_perm = found_perm[ubo];
		fprintf(stderr, "gx2: window test: taking the %s, bytes %s, xor %d\n", ubo ? "uniform block" : "texture", win_le ? "as the guest's" : "swapped", win_perm);
	} else fprintf(stderr, "gx2: window test: nothing read every word right%s: kept the default\n", ubo >= 0 ? " that way" : "");
	GX2SetContextState(ctx);
}
void gx2_backend_init(void) {   /* (after WHBGfxInit, on its thread) */
	{ const char *e = getenv("NATIV_GX2_ARENA_MB"); if (e && atoi(e) >= 8) ARENA_SIZE = (uint32_t)atoi(e) << 20; }
	arena = (uint8_t *)gpu_alloc(ARENA_SIZE, 256);
	ctx = (GX2ContextState *)gpu_alloc(sizeof *ctx, GX2_CONTEXT_STATE_ALIGNMENT);
	if (!arena || !ctx) { fprintf(stderr, "gx2: no memory for the arena\n"); return; }
	GX2SetupContextStateEx(ctx, TRUE);
	GX2Surface *s = &dummy_tex.surface;
	s->dim = GX2_SURFACE_DIM_TEXTURE_2D; s->width = 4; s->height = 4; s->depth = 1; s->mipLevels = 1;
	s->format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; s->aa = GX2_AA_MODE1X; s->use = GX2_SURFACE_USE_TEXTURE; s->tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
	GX2CalcSurfaceSizeAndAlignment(s);
	s->image = gpu_alloc(s->imageSize, s->alignment);
	memset(s->image, 0xff, s->imageSize);
	dummy_tex.viewNumMips = 1; dummy_tex.viewNumSlices = 1;
	dummy_tex.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
	GX2InitTextureRegs(&dummy_tex);
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, s->image, s->imageSize);
	{ const char *e = getenv("NATIV_GX2_INV_BATCH"); if (e && *e) dbg_invbatch = atoi(e) != 0; fprintf(stderr, "gx2: GPU caches invalidated %s\n", dbg_invbatch ? "once a command run (batched)" : "before every draw"); }
	if (!getenv("RECOMP_GPU_F16")) setenv("RECOMP_GPU_F16", "fast", 1);   /* (F16 lanes converted in a few ops: the R700 has no half conversions -- the console's GPU 74 -> 31 ms a frame, 2026-11-30) */
	usse_spirv_set_attrib_input(1);
	usse_spirv_set_srgb_hw(srgb_hw());
	win_layout_init();
	win_selftest();
	usse_spirv_set_ldst_ubo(win_ubo_mode());
	usse_spirv_set_canonical_varyings(1);
	{	/* (what GX2's pitch counts for a BC surface: blocks or pixels -- the BC upload's row stride) */
		const uint32_t dims[3][2] = { {256, 256}, {16, 16}, {100, 60} };
		for (int k = 0; k < 3; k++) {
			GX2Surface b; memset(&b, 0, sizeof b);
			b.dim = GX2_SURFACE_DIM_TEXTURE_2D; b.width = dims[k][0]; b.height = dims[k][1]; b.depth = 1; b.mipLevels = 1;
			b.format = GX2_SURFACE_FORMAT_UNORM_BC1; b.aa = GX2_AA_MODE1X; b.use = GX2_SURFACE_USE_TEXTURE; b.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
			GX2CalcSurfaceSizeAndAlignment(&b);
			fprintf(stderr, "gx2: BC1 %ux%u linear: pitch %u, image %u bytes, alignment %u\n", b.width, b.height, b.pitch, b.imageSize, b.alignment);
		}
	}
	fprintf(stderr, "gx2: backend up (%u MB arena)\n", ARENA_SIZE >> 20);
}
static Target *cur_t; static Depth *cur_d;
/* (main thread) the GX2 state the last draw set: a draw sets only what differs -- the shaders' registers and the fixed-function state
 * sent again for every one of the gameplay's ~900 draws a frame were much of the main thread's ~30 ms (2026-11-30). Forgotten whenever
 * the context is set again (bind_scene). NATIV_GX2_STATECACHE=0: every draw sets everything, as before */
static const void *cur_fsh, *cur_vsh, *cur_psh; static uint32_t st_dsk[8], st_vp[8]; static int st_ok;
static const void *cur_vbuf; static uint32_t cur_vbytes, cur_stride;
static const void *cur_ftex[24], *cur_ftex_img[24]; static GX2Sampler cur_fsamp[24]; static uint32_t cur_fsamp_ok;
static int statecache_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_STATECACHE"); v = !(e && !strcmp(e, "0")); } return v; }
static void bind_scene(void) {   /* the context and the current scene's buffers (again after a copy that changed state) */
	st_ok = 0;
	GX2SetContextState(ctx);
	if (!cur_t) return;
	GX2SetColorBuffer(&cur_t->cb, GX2_RENDER_TARGET_0);
	if (cur_d) GX2SetDepthBuffer(&cur_d->db);
	GX2SetRasterizerClipControlHalfZ(TRUE, zclip_on(), TRUE);
	GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
}
static void exec_depthtex(Depth *d) {
	GX2Invalidate(GX2_INVALIDATE_MODE_DEPTH_BUFFER, d->db.surface.image, d->db.surface.imageSize);
	GX2ConvertDepthBufferToTextureSurface(&d->db, &d->tex.surface, 0, 0);
	GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, d->tex.surface.image, d->tex.surface.imageSize);
	bind_scene();
}
static void exec_scene(SceneRec *r) {
	if (r->clear_color) GX2ClearColor(&r->t->cb, 0, 0, 0, 0);
	if (r->d && r->clear_depth) GX2ClearDepthStencilEx(&r->d->db, r->depth, r->stencil, GX2_CLEAR_FLAGS_BOTH);
	GX2SetContextState(ctx);
	GX2SetColorBuffer(&r->t->cb, GX2_RENDER_TARGET_0);
	if (r->d) GX2SetDepthBuffer(&r->d->db);
	GX2SetViewport(0, 0, (float)r->t->tex.surface.width, (float)r->t->tex.surface.height, 0.0f, 1.0f);
	GX2SetScissor(0, 0, r->t->tex.surface.width, r->t->tex.surface.height);
	GX2SetRasterizerClipControlHalfZ(TRUE, zclip_on(), TRUE);   /* (the shaders' z is 0..w, as SDL_GPU's) */
	GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
	cur_t = r->t; cur_d = r->d;
	st_ok = 0;   /* (the clears draw with state of their own, the viewport set above) */
}
/* a texture a draw samples: a decoded one (e) as CPU-written after each upload; a render target's (no e) the GPU's caches only -- as
 * CPU-written, Cemu would take its bytes from memory again over what the GPU drew */
static void tex_invalidate(GX2Texture *t, Tex *e) {
	if (e && dbg_inv) { GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, t->surface.image, t->surface.imageSize); return; }
	if (e) { if (e->inv_gen != e->gen) { e->inv_gen = e->gen; GX2Invalidate(e->bc && !e->cpu_tiled ? GX2_INVALIDATE_MODE_TEXTURE : GX2_INVALIDATE_MODE_CPU_TEXTURE, t->surface.image, t->surface.imageSize); } }   /* (a BC texture: the GPU wrote it, C_TEXCOPY) */
	else {
		/* a render target sampled: its texture caches invalidated once after it was drawn (exec_end), not for every draw that samples it --
		 * each GX2Invalidate is a surface sync. Depth textures are invalidated where they're made (exec_depthtex), the dummy never changes */
		const uint8_t *pt = (const uint8_t *)t, *t0 = (const uint8_t *)&targets[0].tex;
		if (statecache_on() && pt >= t0 && pt < t0 + sizeof targets && (size_t)(pt - t0) % sizeof(Target) == 0) {
			Target *tg = &targets[(pt - t0) / sizeof(Target)];
			if (tg->drawn || tg == cur_t) { GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, t->surface.image, t->surface.imageSize); if (tg != cur_t) tg->drawn = 0; }
		} else if (!statecache_on() || t != &dummy_tex) GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, t->surface.image, t->surface.imageSize);
	}
}
static void exec_draw(DrawRec *r) {
	{ static int env_done; if (!env_done) { env_done = 1; const char *e = getenv("NATIV_GX2_SYNC"); if (e && *e >= '0' && *e <= '3') { dbg_sync = *e - '0'; fprintf(stderr, "gx2: NATIV_GX2_SYNC=%d\n", dbg_sync); } } }
	if (!cur_t) return;
	Shader *vs = r->vs, *fs = r->fs;
	if (!vs->invalidated) { GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, vs->vs->program, vs->vs->size); GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, vs->fs.program, vs->fs.size); vs->invalidated = 1; }
	if (!fs->invalidated) { GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, fs->ps->program, fs->ps->size); fs->invalidated = 1; }
	if (!dbg_invbatch) {   /* (only the bytes written: the record up to the window texture, and the window's used part -- the whole ~35 KB window
		 * room was flushed again here for every skinned draw, ~15 ms a frame of the main thread's commands on the console, 2026-12-01) */
		const uint32_t head = r->wub ? (uint32_t)((uint8_t *)r->wub - (uint8_t *)r->data) : r->data_size;
		GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER | GX2_INVALIDATE_MODE_UNIFORM_BLOCK, r->data, head);
		if (r->wub && vs->win_ubo) GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_UNIFORM_BLOCK, r->wub, (r->wused + 255u) & ~255u);
	}   /* (CPU: Cemu's buffer cache only hears of new bytes through it -- LatteBufferCache_notifyDCFlush) */
	if (dbg_sync == 3) GX2Invalidate(GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER | GX2_INVALIDATE_MODE_TEXTURE | GX2_INVALIDATE_MODE_UNIFORM_BLOCK | GX2_INVALIDATE_MODE_SHADER, NULL, 0xFFFFFFFFu);
	const int sc = statecache_on() && st_ok;
	if (!sc) { cur_vbuf = 0; cur_fsamp_ok = 0; memset(cur_ftex, 0, sizeof cur_ftex); }
	if (!sc || cur_fsh != &vs->fs) GX2SetFetchShader(&vs->fs);
	if (!sc || cur_vsh != vs->vs) GX2SetVertexShader(vs->vs);
	if (!sc || cur_psh != fs->ps) GX2SetPixelShader(fs->ps);
	cur_fsh = &vs->fs; cur_vsh = vs->vs; cur_psh = fs->ps;
	const GX2InvalidateMode abm = (GX2InvalidateMode)((gx2_cpu_inv() ? GX2_INVALIDATE_MODE_CPU : 0) | GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
	if (r->vnew) GX2Invalidate(abm, r->vbuf, r->vbytes);   /* (a vertex cache buffer, new) */
	if (r->inew) GX2Invalidate(abm, r->ibuf, (r->nidx * 4 + 63) & ~63u);   /* (an index cache buffer, new) */
	if (r->nvst) {   /* the streams' textures: the GPU's texture cache told of the bytes (flushed from the CPU's by the worker) */
		static GX2Sampler ps; static int ps_up; if (!ps_up) { GX2InitSampler(&ps, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT); ps_up = 1; }
		for (int k = 0; k < r->nvst; k++) {
			if (win_le == 0) GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, r->vst[k].surface.image, r->vst[k].surface.imageSize);   /* (Cemu: its texture cache hears of new bytes so) */
			else GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, r->vst[k].surface.image, r->vst_bytes[k]);
			if (vs->vst_loc[k] < 0) continue;
			GX2SetVertexTexture(&r->vst[k], (uint32_t)vs->vst_loc[k]); GX2SetVertexSampler(&ps, (uint32_t)vs->vst_loc[k]);
		}
		cur_vbuf = 0;
	} else if (!sc || cur_vbuf != r->vbuf || cur_vbytes != r->vbytes || cur_stride != r->stride) {
		GX2SetAttribBuffer(0, r->vbytes, r->stride, r->vbuf);
		cur_vbuf = r->vbuf; cur_vbytes = r->vbytes; cur_stride = r->stride;
	}
	const uint32_t ub = (uint32_t)sizeof(UsseDrawUniforms);
	GX2SetVertexUniformBlock((uint32_t)vs->sa_loc, vs->sa_size ? vs->sa_size : ub, r->vub);
	if (vs->win_loc >= 0 && r->wub && vs->win_ubo) GX2SetVertexUniformBlock((uint32_t)vs->win_loc, r->wtex.surface.imageSize, r->wub);   /* (the arena's: invalidated above) */
	else if (vs->win_loc >= 0 && r->wub) {   /* the LDST windows' texture: new bytes every draw, at arena addresses that come round again: invalidated
		 * as CPU-written (CPU_TEXTURE), so an emulator's texture cache can't keep an earlier draw's (not shown to matter yet) */
		if (!dbg_invbatch) GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, r->wtex.surface.image, r->wused ? (r->wused + 255u) & ~255u : r->wtex.surface.imageSize);   /* (the texels written: the program reads no further) */
		GX2SetVertexTexture(&r->wtex, (uint32_t)vs->win_loc); GX2SetVertexSampler(&r->wsamp, (uint32_t)vs->win_loc);
	}
	if (fs->sa_loc >= 0) GX2SetPixelUniformBlock((uint32_t)fs->sa_loc, fs->sa_size ? fs->sa_size : ub, r->fub);
	/* (2026-12-05) NATIV_GX2_FETCH_SYNC=1 (a game's pack: Persona 4 Golden): a fragment program that reads the colour it draws over
	 * (FRAGCOLOR, the target bound as a texture) needs the earlier draws' pixels out of the colour cache first -- the texture cache
	 * alone was invalidated, so overlapping letters were blended over a stale picture and each glyph's box wiped its neighbour's
	 * right side ("o" shown as "c"). The PC reads the framebuffer natively */
	if (fs->fetch && fs->nsmp < 24 && r->ftex[fs->nsmp]) {
		static int fs_on = -1; if (fs_on < 0) { const char *e = getenv("NATIV_GX2_FETCH_SYNC"); fs_on = e && *e == '1'; fprintf(stderr, "gx2: framebuffer reads %s\n", fs_on ? "synced with the colour cache (NATIV_GX2_FETCH_SYNC)" : "from the texture cache only"); }
		if (fs_on) { const GX2Surface *cs = &r->ftex[fs->nsmp]->surface; GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, cs->image, cs->imageSize); }
	}
	for (int i = 0; i < fs->nsmp + (fs->fetch ? 1 : 0) && i < 24; i++) {
		if (fs->smp_loc[i] < 0 || !r->ftex[i]) continue;
		tex_invalidate(r->ftex[i], r->ftex_e[i]);
		const uint32_t loc = (uint32_t)fs->smp_loc[i];
		if (!sc || loc >= 24 || cur_ftex[loc] != r->ftex[i] || cur_ftex_img[loc] != r->ftex[i]->surface.image) {
			GX2SetPixelTexture(r->ftex[i], loc);
			if (loc < 24) { cur_ftex[loc] = r->ftex[i]; cur_ftex_img[loc] = r->ftex[i]->surface.image; }
		}
		if (!sc || loc >= 24 || !(cur_fsamp_ok & (1u << loc)) || memcmp(&cur_fsamp[loc], &r->fsamp[i], sizeof(GX2Sampler))) {
			GX2SetPixelSampler(&r->fsamp[i], loc);
			if (loc < 24) { cur_fsamp[loc] = r->fsamp[i]; cur_fsamp_ok |= 1u << loc; }
		}
	}
	for (int i = 0; i < vs->nsmp && i < 16; i++) {
		if (vs->smp_loc[i] < 0 || !r->vtex[i]) continue;
		tex_invalidate(r->vtex[i], r->vtex_e[i]);
		GX2SetVertexTexture(r->vtex[i], (uint32_t)vs->smp_loc[i]); GX2SetVertexSampler(&r->vsamp[i], (uint32_t)vs->smp_loc[i]);
	}
	{	uint32_t vk[8]; memcpy(vk, r->vp, 16); memcpy(vk + 4, r->sc, 16);
		if (!sc || memcmp(vk, st_vp, sizeof vk)) {
			float kx = 1.0f, ky = 1.0f; uint32_t x0 = r->sc[0], y0 = r->sc[1], sw = r->sc[2], sh = r->sc[3];
			if (cur_t && cur_t->tex.surface.width != cur_t->w) {   /* (NATIV_GX2_SCALE) */
				kx = (float)cur_t->tex.surface.width / (float)cur_t->w; ky = (float)cur_t->tex.surface.height / (float)cur_t->h;
				const uint32_t x1 = (uint32_t)((float)(x0 + sw) * kx + 0.999f), y1 = (uint32_t)((float)(y0 + sh) * ky + 0.999f);
				x0 = (uint32_t)((float)x0 * kx); y0 = (uint32_t)((float)y0 * ky); sw = x1 > x0 ? x1 - x0 : 0u; sh = y1 > y0 ? y1 - y0 : 0u;
			}
			GX2SetViewport(r->vp[0] * kx, r->vp[1] * ky, r->vp[2] * kx, r->vp[3] * ky, -1.0f, 1.0f);   /* (z scale 1, offset 0: the depth stored is the shader's z/w, 0..1) */
			GX2SetScissor(x0, y0, sw, sh);
			memcpy(st_vp, vk, sizeof vk);
		}
	}
	const int bcull = dbg_cull && r->gcull ? ((r->gcull == 1) == (dbg_cull == 1)) : -1;
	const uint32_t dsk[8] = {
		(uint32_t)(r->depth_test && !(dbg_nodepth & 1)) | (uint32_t)(r->depth_write && !(dbg_nodepth & 1)) << 1 | (uint32_t)(r->stencil_test && !(dbg_nodepth & 2)) << 2 | (uint32_t)r->depth_func << 4 | (uint32_t)r->sfunc << 8 | (uint32_t)r->zpass << 12 | (uint32_t)r->zfail << 16 | (uint32_t)r->sfail << 20,
		(uint32_t)r->scmask | (uint32_t)r->swmask << 8 | (uint32_t)r->sref << 16,
		(uint32_t)r->blend | (uint32_t)r->csrc << 4 | (uint32_t)r->cdst << 8 | (uint32_t)r->cop << 12 | (uint32_t)r->asrc << 16 | (uint32_t)r->adst << 20 | (uint32_t)r->aop << 24,
		(uint32_t)r->mask, (uint32_t)(bcull + 1) | (uint32_t)r->cull_front << 4 | (uint32_t)r->cull_back << 8, 0, 0, 0 };
	const int dsk_same = sc && !memcmp(dsk, st_dsk, sizeof dsk);
	if (!dsk_same) {
	GX2SetDepthStencilControl(r->depth_test && !(dbg_nodepth & 1), r->depth_write && !(dbg_nodepth & 1), (GX2CompareFunction)r->depth_func, r->stencil_test && !(dbg_nodepth & 2), r->stencil_test && !(dbg_nodepth & 2),
	                          (GX2CompareFunction)r->sfunc, (GX2StencilFunction)r->zpass, (GX2StencilFunction)r->zfail, (GX2StencilFunction)r->sfail,
	                          (GX2CompareFunction)r->sfunc, (GX2StencilFunction)r->zpass, (GX2StencilFunction)r->zfail, (GX2StencilFunction)r->sfail);
	GX2SetStencilMask(r->scmask, r->swmask, r->sref, r->scmask, r->swmask, r->sref);
	if (r->blend) GX2SetBlendControl(GX2_RENDER_TARGET_0, (GX2BlendMode)r->csrc, (GX2BlendMode)r->cdst, (GX2BlendCombineMode)r->cop, TRUE, (GX2BlendMode)r->asrc, (GX2BlendMode)r->adst, (GX2BlendCombineMode)r->aop);
	GX2SetColorControl(GX2_LOGIC_OP_COPY, r->blend ? 1 : 0, FALSE, TRUE);
	GX2SetTargetChannelMasks((GX2ChannelMask)r->mask, 0, 0, 0, 0, 0, 0, 0);
	if (dbg_cull && r->gcull) { const int back = (r->gcull == 1) == (dbg_cull == 1); GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, !back, back); }
	else GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, r->cull_front, r->cull_back);
	memcpy(st_dsk, dsk, sizeof dsk);
	}
	st_ok = 1;
	/* NATIV_GX2_FIRST=1 (2026-12-02): the first draw of each program pair is logged and written to the card before it is queued, then
	 * waited for (GX2DrawDone) and logged again. Every freeze came right after new shaders were made; if one of them hangs the GPU
	 * (the whole console stops, HOME too), the log's last line names the pair and the draw that never came back */
	static int first_on = -1; static const void *seen_vs[512], *seen_fs[512]; static int nseen; int first = 0;
	if (first_on < 0) { const char *e = getenv("NATIV_GX2_FIRST"); first_on = e && *e == '1'; }
	if (first_on) {
		int k = 0; while (k < nseen && !(seen_vs[k] == (const void *)vs && seen_fs[k] == (const void *)fs)) k++;
		if (k == nseen && nseen < 512) { seen_vs[nseen] = vs; seen_fs[nseen] = fs; nseen++; first = 1; }
		if (first) {
			extern void plat_wiiu_log_flush(void);
			fprintf(stderr, "gx2: first draw of pair #%d vs %p fs %p: %u indices, stride %u, vbytes %u, frame %u -- drawing\n", nseen, (const void *)vs, (const void *)fs, (unsigned)r->nidx, (unsigned)r->stride, (unsigned)r->vbytes, (unsigned)frame_no);
			plat_wiiu_log_flush(); GX2Flush();
		}
	}
	GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_TRIANGLES, r->nidx, GX2_INDEX_TYPE_U32, r->ibuf, 0, 1);
	if (first) { GX2Flush(); GX2DrawDone(); fprintf(stderr, "gx2: first draw of pair #%d done\n", nseen); }
	if (dbg_sync == 1) GX2DrawDone();
}
static void exec_end(Target *t) {
	t->drawn = 1;
	GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, t->cb.surface.image, t->cb.surface.imageSize);   /* (the colour cache out: the target may be sampled next) */
	cur_t = 0; cur_d = 0;
}
/* (main loop) runs the queue for up to `ms`; 1 when it presented a frame. The GPU is waited for only at a present
 * (WHBGfxFinishRender) and when the game thread runs out of arena: then what ran so far is handed back */
static uint64_t exec_head;   /* the arena position of the last command run */
void GX2SampleBottomGPUCycle(uint64_t *result); uint64_t GX2GPUTimeToCPUTime(uint64_t gpu_time);   /* (gx2.rpl's; not in wut's headers) */
static uint64_t gpu_ts_mem[16] __attribute__((aligned(64))), *const gpu_ts = gpu_ts_mem; static int gpu_ts_open;
/* (NATIV_PROF) the GPU's time by scene: a bottom-of-pipe timestamp as each scene starts and at the present; scene k's time is the
 * span to the next. Scenes are told apart by their target and their first draw's vertex program (the 3D pass and the passes over
 * the same target after it) and summed over the report's frames */
#define GTS_N 48
static uint64_t gts[GTS_N + 1] __attribute__((aligned(64))); static uint32_t gts_key[GTS_N], gts_draws[GTS_N]; static int gts_n, gts_first;
static uint32_t gts_addr[GTS_N];
static void gts_take(void) {   /* (after the present's GX2DrawDone) the frame's spans into the sums */
	if (!gts_n) return;
	DCInvalidateRange(gts, sizeof gts);
	for (int i = 0; i < gts_n; i++) {
		if (!gts[i] || gts[i + 1] < gts[i]) continue;
		const uint64_t us = OSTicksToMicroseconds(GX2GPUTimeToCPUTime(gts[i + 1]) - GX2GPUTimeToCPUTime(gts[i]));
		int k; for (k = 0; k < ngsum && gsum[k].key != gts_key[i]; k++) {}
		if (k == ngsum) { if (ngsum == 32) continue; gsum[k].key = gts_key[i]; gsum[k].addr = gts_addr[i]; gsum[k].prog = 0; gsum[k].us = gsum[k].draws = 0; ngsum++; }
		gsum[k].us += us; gsum[k].draws += gts_draws[i];
	}
	memset(gts, 0, sizeof gts); DCFlushRange(gts, sizeof gts);
	/* the scene still open goes on into the next frame: its slot becomes the first */
	gts_n = 0;
}
   /* (the GPU writes the two timestamps here) */
/* NATIV_PROF_GPU=1: the GPU's timestamps (busy time, time by scene) -- they need the GPU done at every present (GX2DrawDone),
 * which serialises the CPU and the GPU: off by default */
static int gpu_prof(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_PROF_GPU"); v = e && atoi(e) != 0; } return v; }
/* the arena is handed back by fences, not by waiting: each present notes the GPU timestamp of the commands submitted up to it
 * and its arena position; the position is free once the GPU has retired that timestamp. Waiting for the GPU at every present
 * (as before, 2026-11-30) kept it idle while the main thread waited for the flip -- the console's present took ~47 ms */
typedef struct { uint64_t pos; OSTime ts; } Fence;
static Fence fences[8]; static int nfence;
static void fences_reclaim(int wait_one) {
	if (!nfence) return;
	if (wait_one) { const char *was = gx2_main_at; gx2_main_at = "waiting for a fence (GX2WaitTimeStamp)"; GX2WaitTimeStamp(fences[0].ts); gx2_main_at = was; }
	const OSTime done = GX2GetRetiredTimeStamp();
	int k = 0; uint64_t pos = 0;
	while (k < nfence && fences[k].ts <= done) pos = fences[k++].pos;
	if (!k) return;
	memmove(fences, fences + k, sizeof(Fence) * (size_t)(nfence - k)); nfence -= k;
	pthread_mutex_lock(&q_m); if (pos > a_tail) a_tail = pos; __atomic_store_n(&a_tail32, (uint32_t)a_tail, __ATOMIC_RELEASE); pthread_cond_broadcast(&space_cv); pthread_mutex_unlock(&q_m);
}
/* the screen came back from HOME (stubs.c's acquire callback, on this thread): the GPU no longer has the state set before,
 * while st_ok still said it did -- the next draws went without it and the GPU stopped (God of War II, 2026-12-07) */
volatile int gx2_screen_back;
int gx2_backend_step(int ms) {
	gx2_main_steps++; gx2_main_at = "step: fences";
	if (gx2_screen_back) { gx2_screen_back = 0; bind_scene(); }
	fences_reclaim(0);
	gx2_main_at = "step: debug keys";
	dbg_keys();
	extern void wiiu_present_target(const GX2Texture *tex, uint32_t w, uint32_t h), wiiu_present_frame(void);
	const uint64_t until = plat_now_us() + (uint64_t)ms * 1000u;
	int ran = 0;
	for (;;) {
		Cmd c;
		uint32_t qw = __atomic_load_n(&q_w, __ATOMIC_ACQUIRE);
		if (q_r != qw) {
			/* lock-free fast path (single consumer: only the main thread moves q_r) */
			c = q[q_r % QN]; __atomic_store_n(&q_r, q_r + 1, __ATOMIC_RELEASE);
			gx2_main_at = c.type == C_DRAW ? "draw" : c.type == C_SCENE ? "scene" : c.type == C_PRESENT ? "present" : c.type == C_END ? "scene end" : c.type == C_TARGCOPY ? "target copy" : "depth texture";
			inv_snap = q[(qw - 1) % QN].head;
			if (__builtin_expect(__atomic_load_n(&space_waiters, __ATOMIC_RELAXED) != 0, 0)) {
				pthread_mutex_lock(&q_m); if (space_waiters) pthread_cond_broadcast(&space_cv); pthread_mutex_unlock(&q_m);
			}
		} else {
			pthread_mutex_lock(&q_m);
			while (q_r == __atomic_load_n(&q_w, __ATOMIC_ACQUIRE) && !want_space) {
				const uint64_t now = plat_now_us(); if (now >= until) break;
				struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
				uint64_t ns = (uint64_t)ts.tv_nsec + (until - now) * 1000u; ts.tv_sec += (time_t)(ns / 1000000000u); ts.tv_nsec = (long)(ns % 1000000000u);
				__atomic_store_n(&q_waiting, 1, __ATOMIC_RELAXED); __atomic_thread_fence(__ATOMIC_SEQ_CST);
				if (q_r == __atomic_load_n(&q_w, __ATOMIC_ACQUIRE)) pthread_cond_timedwait(&q_cv, &q_m, &ts);
				__atomic_store_n(&q_waiting, 0, __ATOMIC_RELAXED);
			}
			if (q_r == __atomic_load_n(&q_w, __ATOMIC_ACQUIRE)) {
				const int ws = want_space; want_space = 0;
				pthread_mutex_unlock(&q_m);
				if (ws) {   /* the game wants room: everything run so far, once the GPU has done it */
					const uint64_t t = tnow(); GX2Flush(); GX2DrawDone(); pm.space_wait += tnow() - t; ran = 0;
					pthread_mutex_lock(&q_m); if (exec_head > a_tail) a_tail = exec_head; __atomic_store_n(&a_tail32, (uint32_t)a_tail, __ATOMIC_RELEASE); pthread_cond_broadcast(&space_cv); pthread_mutex_unlock(&q_m);
					continue;
				}
				if (ran) GX2Flush();   /* (idle: what was queued goes to the GPU) */
				return 0;
			}
			c = q[q_r % QN]; __atomic_store_n(&q_r, q_r + 1, __ATOMIC_RELEASE);
			gx2_main_at = c.type == C_DRAW ? "draw" : c.type == C_SCENE ? "scene" : c.type == C_PRESENT ? "present" : c.type == C_END ? "scene end" : c.type == C_TARGCOPY ? "target copy" : "depth texture";
			inv_snap = q[(__atomic_load_n(&q_w, __ATOMIC_ACQUIRE) - 1) % QN].head;
			if (space_waiters) pthread_cond_broadcast(&space_cv);
			pthread_mutex_unlock(&q_m);
		}
		ran = 1;
		const uint64_t tc = tnow(); pm.cmds++;
		if (!gpu_ts_open && gpu_prof()) { gpu_ts_open = 1; GX2SampleBottomGPUCycle(&gpu_ts[0]); }   /* (the frame's first command: the GPU's clock when it gets there) */
		switch (c.type) {
		case C_SCENE: exec_scene((SceneRec *)c.p);
			if (gpu_prof() && gts_n < GTS_N) { GX2SampleBottomGPUCycle(&gts[gts_n]); gts_addr[gts_n] = cur_t ? cur_t->addr : 0; gts_key[gts_n] = gts_addr[gts_n]; gts_draws[gts_n] = 0; gts_n++; gts_first = 1; }
			break;
		case C_DRAW: { DrawRec *dr = (DrawRec *)c.p; if (dbg_invbatch && c.head > inv_pos) inv_upto(inv_snap); exec_draw(dr);
			if (gts_n) { if (gts_first) { gts_first = 0; gts_key[gts_n - 1] = gts_addr[gts_n - 1] ^ (dr->vs ? dr->vs->hash * 2654435761u : 0); } gts_draws[gts_n - 1]++; }
			break; }
		case C_END: exec_end((Target *)c.p); break;
		case C_DEPTHTEX: exec_depthtex((Depth *)c.p); break;
		case C_TEXCOPY: { TexCopyRec *cr = (TexCopyRec *)c.p;
			GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, cr->src.image, cr->src.imageSize);
			GX2CopySurface(&cr->src, 0, 0, cr->dst, 0, 0);
			GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, cr->dst->image, cr->dst->imageSize);
			{ static int sync = -1; if (sync < 0) sync = getenv("NATIV_GX2_BC_SYNC") != 0; if (sync) GX2DrawDone(); }   /* (diagnosis: the copy finished before anything samples it) */
			bind_scene();   /* (the copy leaves state of its own) */
			break; }
		case C_TARGCOPY: { TargetAlias *a = (TargetAlias *)c.p;
			static int tc_init; static GX2VertexShader *tc_vs; static GX2PixelShader *tc_ps; static GX2FetchShader tc_fs; static GX2Sampler tc_smp, tc_lin;
			if (!tc_init) {
				tc_init = 1;
				if (!cafe_up) { InitGLSLCompiler(); cafe_up = 1; }
				const char *vs_src =
					"#version 450\n"
					"layout(location = 0) out vec2 uv;\n"
					"void main() {\n"
					"  vec2 p = vec2((gl_VertexID == 1) ? 2.0 : 0.0, (gl_VertexID == 2) ? 2.0 : 0.0);\n"
					"  uv = p; gl_Position = vec4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
					"}\n";
				const char *ps_src =
					"#version 450\n"
					"layout(binding = 0) uniform sampler2D NS0;\n"
					"layout(location = 0) in vec2 uv;\n"
					"layout(location = 0) out vec4 o0;\n"
					"void main() { o0 = texture(NS0, uv); }\n";
				char info[512];
				CompileVertexShader(vs_src, GLSL_COMPILE_BLOCK, &tc_vs, info, sizeof info, GLSL_COMPILER_FLAG_NONE);
				CompilePixelShader(ps_src, GLSL_COMPILE_BLOCK, &tc_ps, info, sizeof info, GLSL_COMPILER_FLAG_NONE);
				tc_fs.size = GX2CalcFetchShaderSizeEx(0, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
				tc_fs.program = gpu_alloc(tc_fs.size, GX2_SHADER_PROGRAM_ALIGNMENT);
				if (tc_vs && tc_ps && tc_fs.program) {
					GX2InitFetchShaderEx(&tc_fs, (uint8_t *)tc_fs.program, 0, 0, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
					GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, tc_vs->program, tc_vs->size);
					GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, tc_ps->program, tc_ps->size);
					GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, tc_fs.program, tc_fs.size);
				}
				GX2InitSampler(&tc_smp, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
				GX2InitSampler(&tc_lin, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);
			}
			if (tc_vs && tc_ps && tc_fs.program) {
				GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, a->t->cb.surface.image, a->t->cb.surface.imageSize);
				GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, a->t->tex.surface.image, a->t->tex.surface.imageSize);
				GX2SetContextState(ctx);
				GX2SetColorBuffer(&a->cb, GX2_RENDER_TARGET_0);
				GX2SetViewport(0, 0, (float)a->cb.surface.width, (float)a->cb.surface.height, 0.0f, 1.0f);
				GX2SetScissor(0, 0, a->cb.surface.width, a->cb.surface.height);
				GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
				GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
				GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
				GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, 0, 0, 0, 0, 0, 0, 0);
				GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
				GX2SetFetchShader(&tc_fs);
				GX2SetVertexShader(tc_vs);
				GX2SetPixelShader(tc_ps);
				GX2SetPixelTexture(&a->t->tex, 0);
				GX2SetPixelSampler(a->t->tex.surface.width != a->t->w ? &tc_lin : &tc_smp, 0);
				GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 3, 0, 1);
				GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, a->cb.surface.image, a->cb.surface.imageSize);
				GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, a->tex.surface.image, a->tex.surface.imageSize);
			}
			bind_scene();
			break; }
		case C_PRESENT: {
			PresentRec *r = (PresentRec *)c.p;
			static GX2Texture frozen; static uint32_t fw, fh;
			if (r->freeze == 1 && !frozen.surface.image) {   /* (NATIV_GX2_FREEZE) this frame's copy, on the GPU */
				frozen = r->t->tex; frozen.surface.image = gpu_alloc(frozen.surface.imageSize, frozen.surface.alignment); fw = r->w; fh = r->h;
				GX2CopySurface(&r->t->tex.surface, 0, 0, &frozen.surface, 0, 0); GX2InitTextureRegs(&frozen);
				bind_scene();
			}
			if (gpu_ts_open) GX2SampleBottomGPUCycle(&gpu_ts[1]);   /* (the frame's last draw done: before the present's own) */
			if (gts_n) GX2SampleBottomGPUCycle(&gts[gts_n]);
			pm.exec += tnow() - tc;
			const uint64_t tp = tnow(); gx2_main_at = "present: to the screens";
			if (r->freeze == 2 && frozen.surface.image) wiiu_present_target(&frozen, fw, fh);
			else if (dbg_show > 0 && dbg_show <= ntargets) wiiu_present_target(&targets[dbg_show - 1].tex, targets[dbg_show - 1].w, targets[dbg_show - 1].h);
			else if (r->t) wiiu_present_target(&r->t->tex, scaled(r->t->w, r->w), scaled(r->t->w, r->h)); else wiiu_present_frame();   /* (the frame shown may be a scaled target: NATIV_GX2_SCALE) */
			const uint64_t td = tnow(); pm.present += td - tp;
			if (gpu_prof() || dbg_capture > 0 || dbg_sync) GX2DrawDone();   /* (the timestamps and the capture read what the GPU wrote; else no wait: fences below) */
			/* the scene in progress bound again: WHBGfx's present left its own context and the screen's colour buffer on. The game's
			 * flip lands in the middle of the next frame's 3D scene (on the console, slower than Cemu, every time): the rest of that
			 * scene -- Kratos's draws -- went to the screen buffer, and the frame showed the scene without him ("flicker", 2026-11-30) */
			gts_take();
			if (cur_t && gpu_prof()) { GX2SampleBottomGPUCycle(&gts[0]); gts_addr[0] = cur_t->addr; gts_key[0] = cur_t->addr ^ 0x5a5a5a5au; gts_draws[0] = 0; gts_n = 1; gts_first = 0; }   /* (the rest of the scene in progress) */
			bind_scene();
			if (dbg_capture > 0 && r->t && (dbg_capture == capture_n() || auto_dump)) { auto_dump = 0;   /* the capture's first frame: every target as well (t<shot>_<n>.ppm) */
				static uint32_t ncap; const uint32_t base = 90000u + 10u * ncap++;   /* (each capture's own names: f9<capture><target>) */
				for (int k = 0; k < ntargets && k < 10; k++) { dbg_capture_frame(&targets[k].tex, targets[k].w, targets[k].h, base + (uint32_t)k); bind_scene();
					fprintf(stderr, "debug: target %d = %#x %ux%u saved as f%05u.ppm (skip test %d)\n", k + 1, targets[k].addr, targets[k].w, targets[k].h, base + (uint32_t)k, dbg_skipk); }
			}
			if (dbg_capture > 0 && r->t) { static uint32_t nshot; dbg_capture--; { const Target *ct = dbg_show > 0 && dbg_show <= ntargets ? &targets[dbg_show - 1] : r->t; dbg_capture_frame(&ct->tex, ct == r->t ? r->w : ct->w, ct == r->t ? r->h : ct->h, ++nshot); }   /* (the target shown: L+R+up/down) */ bind_scene();
				fprintf(stderr, "debug: shot %u = game frame %u: target %#x, %u scenes, %u draws sent by the game, %u drawn, %u skinned (%u vertices), %u triangles\n",
				        nshot, r->fno, r->t->addr, r->f_scenes, r->f_in, r->f_out, r->f_skin, r->f_skinv, r->f_tris);
				for (uint32_t k = 0; k < r->f_scenes && k < 12; k++) fprintf(stderr, "    scene %u: %#x, %u draws, %u skinned vertices\n", k, r->sc[k][0], r->sc[k][1], r->sc[k][2]); }
			pm.drawdone += tnow() - td;
			if (gpu_ts_open) {   /* the GPU's time from the frame's first command to its last draw */
				gpu_ts_open = 0; DCInvalidateRange(gpu_ts, 16);
				if (gpu_ts[0] && gpu_ts[1] > gpu_ts[0]) { pm.gpu += OSTicksToMicroseconds(GX2GPUTimeToCPUTime(gpu_ts[1]) - GX2GPUTimeToCPUTime(gpu_ts[0])); pm.gpu_frames++; }
				gpu_ts[0] = gpu_ts[1] = 0; DCFlushRange(gpu_ts, 16);
			}
			gx2_main_at = "present: flush"; GX2Flush();
			if (nfence == 8) fences_reclaim(1);
			fences[nfence].pos = c.head; fences[nfence].ts = GX2GetLastSubmittedTimeStamp(); nfence++;
			fences_reclaim(0);
			pthread_mutex_lock(&q_m); exec_head = c.head; presents_queued--; pthread_cond_broadcast(&space_cv); pthread_mutex_unlock(&q_m);
			return 1;
		}
		}
		exec_head = c.head;
		pm.exec += tnow() - tc;
	}
}

/* ---------------------------------------------------------------- the graphics worker
 * The game's thread only copies each call (a draw's GfxDraw, a scene's target, a flip) into a ring; a thread of its own runs
 * them in order -- the vertex packing, uniforms, LDST windows, textures and shaders that were ~27 ms of the game thread's
 * ~43 ms a frame on the console (2026-11-30). A draw's memory (vertex streams, uniform buffers, the bones the windows copy)
 * stays the game's until the GPU is done with it, as on the Vita, so reading it later is what the hardware does too -- as
 * long as the notifications the game waits on are written only after the worker has read the draws before them: gpu.c's
 * kick hands them all here (gfx_gpu_vis_defer), sceGpuSignalWait and sceGxmFinish wait for them (gfx_gpu_vis_flush,
 * gfx_gpu_sync_all). NATIV_GX2_WORKER=0: everything on the caller's thread, as before. NATIV_GX2_AHEAD (default 1): flips the
 * game may queue ahead of the worker */
enum { W_DRAW = 1, W_BEGIN, W_END, W_PRESENT, W_WRITES };
typedef struct { int type; union { GfxDraw d; GfxTarget t; struct { uint32_t base, w, h, pitch, fmt; } p; struct { int n; uint32_t addr[40], val[40]; } wr; } u; } WItem;
#define WN 1024
static WItem *wq; static uint32_t wq_w, wq_r, wq_presents, wq_writes;
/* (2026-12-01) a single-producer ring without the lock on its way: the game's thread fills slots and moves wq_w, the worker moves
 * wq_r; the lock and the condition variables only for a side that has to sleep (an empty or full ring, a drain, the flips ahead),
 * each waiter announced by a flag both sides check across a full fence (sync), and every sleep timed (2 ms) as a safety net. Before,
 * each item took the shared lock four times between cores 0 and 2 */
static int w_waiting, w_done_waiters;
static pthread_mutex_t w_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t w_cv = PTHREAD_COND_INITIALIZER, w_done_cv = PTHREAD_COND_INITIALIZER;
static int w_ahead(void) { static int v = -1; if (v < 0) { const char *e = getenv("NATIV_GX2_AHEAD"); v = e && atoi(e) > 0 ? atoi(e) : 1; } return v; }
static void cv_wait_ms(pthread_cond_t *cv, pthread_mutex_t *m, int ms) {
	struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
	uint64_t ns = (uint64_t)ts.tv_nsec + (uint64_t)ms * 1000000u; ts.tv_sec += (time_t)(ns / 1000000000u); ts.tv_nsec = (long)(ns % 1000000000u);
	pthread_cond_timedwait(cv, m, &ts);
}
#define WQ_W() __atomic_load_n(&wq_w, __ATOMIC_ACQUIRE)
#define WQ_R() __atomic_load_n(&wq_r, __ATOMIC_ACQUIRE)
static void w_wake_done(void) {   /* (worker) a slot handed back: whoever waits for one */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&w_done_waiters, __ATOMIC_RELAXED)) { pthread_mutex_lock(&w_m); pthread_cond_broadcast(&w_done_cv); pthread_mutex_unlock(&w_m); }
}
#include <coreinit/thread.h>
static void *w_thread(void *arg) {
	(void)arg;
	OSSetThreadName(OSGetCurrentThread(), "nativ gfx");
	for (;;) {
		if (wq_r == WQ_W()) {
			gx2_worker_at = "waiting for work";
			pthread_mutex_lock(&w_m);
			__atomic_store_n(&w_waiting, 1, __ATOMIC_RELAXED); __atomic_thread_fence(__ATOMIC_SEQ_CST);
			while (wq_r == WQ_W()) { pthread_cond_broadcast(&w_done_cv); cv_wait_ms(&w_cv, &w_m, 2); }
			__atomic_store_n(&w_waiting, 0, __ATOMIC_RELAXED);
			pthread_mutex_unlock(&w_m);
		}
		WItem *it = &wq[wq_r % WN];
		const int type = it->type;
		gx2_worker_at = type == W_DRAW ? "draw" : type == W_BEGIN ? "scene" : type == W_END ? "scene end" : type == W_PRESENT ? "present (waits while 2 are queued for the main thread)" : "notification writes";
		switch (type) {
		case W_DRAW: w_draw(&it->u.d); break;
		case W_BEGIN: w_begin_scene(&it->u.t); break;
		case W_END: w_end_scene(); break;
		case W_PRESENT: w_present(it->u.p.base, it->u.p.w, it->u.p.h, it->u.p.pitch, it->u.p.fmt); break;
		case W_WRITES: {
			for (int k = 0; k < it->u.wr.n; k++) WR32(it->u.wr.addr[k], it->u.wr.val[k]);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			extern void (*gfx_kick_done_hook)(void); if (gfx_kick_done_hook) gfx_kick_done_hook();
			break; }
		}
		if (type == W_PRESENT) __atomic_sub_fetch(&wq_presents, 1, __ATOMIC_ACQ_REL);
		if (type == W_WRITES) __atomic_sub_fetch(&wq_writes, 1, __ATOMIC_ACQ_REL);
		__atomic_store_n(&wq_r, wq_r + 1, __ATOMIC_RELEASE); gx2_worker_items++;
		w_wake_done();
	}
	return 0;
}
static int w_on(void) {
	if (w_state < 0) {
		const char *e = getenv("NATIV_GX2_WORKER");
		w_state = 0;
		if (!(e && !strcmp(e, "0")) && (wq = (WItem *)malloc(sizeof(WItem) * WN))) {
			extern uint32_t wiiu_core_mask(const char *env, uint32_t def); extern int wiiu_thread_start(void *(*fn)(void *), void *arg, size_t stack, uint32_t mask);
			if (!wiiu_thread_start(w_thread, 0, 4u << 20, wiiu_core_mask("NATIV_CORE_GFX", 4u))) w_state = 1;   /* (born on core 2: stubs.c) */
		}
		fprintf(stderr, "gx2: graphics work on %s (%u bytes a ring slot)\n", w_state ? "a thread of its own" : "the game's thread", (unsigned)sizeof(WItem));
	}
	return w_state;
}
/* (the game's side) sleep on w_done_cv until cond() is false */
#define W_WAIT_DONE(cond) do { pthread_mutex_lock(&w_m); __atomic_add_fetch(&w_done_waiters, 1, __ATOMIC_RELAXED); __atomic_thread_fence(__ATOMIC_SEQ_CST); \
	while (cond) cv_wait_ms(&w_done_cv, &w_m, 2); __atomic_sub_fetch(&w_done_waiters, 1, __ATOMIC_RELAXED); pthread_mutex_unlock(&w_m); } while (0)
static WItem *w_slot(void) {   /* (the caller's thread; the dispatch lock keeps callers in order) a free slot, waiting for one */
	if (wq_w - WQ_R() >= WN) { const uint64_t t = tnow(); W_WAIT_DONE(wq_w - WQ_R() >= WN); pg.throttle += tnow() - t; }
	return &wq[wq_w % WN];
}
static void w_commit(int type) {
	wq[wq_w % WN].type = type;
	if (type == W_PRESENT) __atomic_add_fetch(&wq_presents, 1, __ATOMIC_ACQ_REL);
	if (type == W_WRITES) __atomic_add_fetch(&wq_writes, 1, __ATOMIC_ACQ_REL);
	__atomic_store_n(&wq_w, wq_w + 1, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&w_waiting, __ATOMIC_RELAXED)) { pthread_mutex_lock(&w_m); pthread_cond_signal(&w_cv); pthread_mutex_unlock(&w_m); }
}
static void w_drain(void) {   /* everything queued run (wq_r moves only once an item is done) */
	if (WQ_R() != wq_w) W_WAIT_DONE(WQ_R() != wq_w);
}
void gfx_gpu_draw(const GfxDraw *d) {
	if (!w_on()) { w_draw(d); return; }
	WItem *it = w_slot(); it->u.d = *d; w_commit(W_DRAW);
}
void gfx_gpu_begin_scene(const GfxTarget *t) {
	if (!w_on()) { w_begin_scene(t); return; }
	WItem *it = w_slot(); it->u.t = *t; w_commit(W_BEGIN);
}
void gfx_gpu_end_scene(void) {
	if (!w_on()) { w_end_scene(); return; }
	w_slot(); w_commit(W_END);
}
void gfx_gpu_present(uint32_t base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t format) {
	if (!w_on()) { w_present(base, width, height, pitch, format); return; }
	WItem *it = w_slot(); it->u.p.base = base; it->u.p.w = width; it->u.p.h = height; it->u.p.pitch = pitch; it->u.p.fmt = format;
	w_commit(W_PRESENT);
	/* (the game no more than NATIV_GX2_AHEAD flips ahead of the worker) */
	if (__atomic_load_n(&wq_presents, __ATOMIC_ACQUIRE) > (uint32_t)w_ahead()) { const uint64_t t = tnow(); W_WAIT_DONE(__atomic_load_n(&wq_presents, __ATOMIC_ACQUIRE) > (uint32_t)w_ahead()); pg.throttle += tnow() - t; }
}
/* a kick's notification writes (gpu.c): after the worker has read the draws before them */
int gfx_gpu_vis_defer(const uint32_t *addr, const uint32_t *val, int n) {
	if (!w_on() || n > 40) return 0;
	WItem *it = w_slot(); it->u.wr.n = n; memcpy(it->u.wr.addr, addr, (size_t)n * 4); memcpy(it->u.wr.val, val, (size_t)n * 4);
	w_commit(W_WRITES);
	return 1;
}
int gfx_gpu_vis_deferred(void) { return w_state > 0 && __atomic_load_n(&wq_writes, __ATOMIC_ACQUIRE) != 0; }
void gfx_gpu_vis_flush(int wait) { if (wait && w_state > 0) w_drain(); }
void gfx_gpu_sync_all(void) { if (w_state > 0) w_drain(); }

/* (stubs.c's watchdog thread, when something stopped moving) */
uint32_t gx2_debug_frames(void) { return frame_no; }
const char *gx2_debug_main_at(void) { return gx2_main_at; }
const char *gx2_debug_worker_at(void) { return gx2_worker_at; }
void gx2_debug_state(void) {
	fprintf(stderr, "  gx2: main thread at '%s' (%u steps); graphics thread at '%s' (%u items; queue %u..%u, %u flips and %u notification writes in it)\n",
	        gx2_main_at, gx2_main_steps, gx2_worker_at, gx2_worker_items, wq_r, wq_w, wq_presents, wq_writes);
	fprintf(stderr, "  gx2: commands %u..%u, presents queued %d, fences %d (GPU retired %llu, newest submitted %llu), arena handed out %llu, back %llu, frame %u\n",
	        q_r, q_w, presents_queued, nfence, (unsigned long long)GX2GetRetiredTimeStamp(), (unsigned long long)GX2GetLastSubmittedTimeStamp(),
	        (unsigned long long)a_head, (unsigned long long)a_tail, frame_no);
}
