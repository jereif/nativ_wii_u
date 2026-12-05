/* The log sent live to the PC (2026-12-02): NATIV_LOG_UDP=<PC's address>[:port] (default port 4405; launch.txt or
 * override.txt), received by nativ-wiiu/tools/udp_log.py. For the console's total freezes: the log on the SD card is
 * written every 5 s, so its last seconds -- the ones that matter -- were never there, and a card that stops answering
 * can't record that it did. Here each line leaves within ~10 ms, and a beat twice a second says what the main and the
 * graphics threads are doing, whether the GPU still retires commands and whether a write to the card is stuck:
 *   beats go on, "gpu" retired stops below submitted   -> the GPU hung, the CPU alive
 *   beats go on, "sd" grows                            -> the SD card stopped answering
 *   everything stops at once                           -> the whole console locked (all cores, or the system) */
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <coreinit/mutex.h>
#include <proc_ui/procui.h>
#include <gx2/event.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define UL_N 512
#define UL_LEN 400
static struct { uint16_t n; char s[UL_LEN]; } ring[UL_N];
static uint32_t ring_w, ring_r, ring_lost;
static int ul_off;

void udplog_put(const char *s, size_t n) {   /* (console_write, its lock held: one producer; before the start too) */
	if (ul_off) return;
	if (ring_w - __atomic_load_n(&ring_r, __ATOMIC_ACQUIRE) >= UL_N) { ring_lost++; return; }
	if (n > UL_LEN) n = UL_LEN;
	memcpy(ring[ring_w % UL_N].s, s, n); ring[ring_w % UL_N].n = (uint16_t)n;
	__atomic_store_n(&ring_w, ring_w + 1, __ATOMIC_RELEASE);
}

static int ul_sock = -1;
static struct sockaddr_in ul_to;
static void ul_send(const char *s, size_t n) { sendto(ul_sock, s, n, 0, (const struct sockaddr *)&ul_to, sizeof ul_to); }

/* ---- who is stuck where (2026-12-03). One idle thread per core, above everything: its tick counter shows that core still
 * schedules (a core spinning with interrupts off stops it), and each time it wakes it preempts what ran there, whose
 * registers are then saved in its OSThread -- read by the dump below */
static volatile uint32_t core_ticks[3];
static OSThread poke_thread[3];
static uint8_t poke_stack[3][8 << 10] __attribute__((aligned(16)));
static int poke_main(int core, void *argv) { (void)argv; for (;;) { core_ticks[core]++; OSSleepTicks(OSMillisecondsToTicks(20)); } return 0; }
static void poke_start(void) {
	static const OSThreadAttributes on[3] = { OS_THREAD_ATTRIB_AFFINITY_CPU0, OS_THREAD_ATTRIB_AFFINITY_CPU1, OS_THREAD_ATTRIB_AFFINITY_CPU2 };
	for (int i = 0; i < 3; i++)
		if (OSCreateThread(&poke_thread[i], poke_main, i, 0, poke_stack[i] + sizeof poke_stack[i], sizeof poke_stack[i], 7, on[i])) { OSSetThreadName(&poke_thread[i], "nativ poke"); OSResumeThread(&poke_thread[i]); }
}
/* every thread: its state, saved pc and lr, the mutex it waits for and that mutex's owner, and its stack's return
 * addresses (addr2line on the build's .elf). No locks, no allocation: the list may change under it */
static const char *name_of(OSThread *t) { const char *n = t ? OSGetThreadName(t) : 0; return n ? n : "?"; }
static void ul_dump(const char *why) {
	static char b[UL_LEN];
	int n = snprintf(b, sizeof b, "DUMP %s\n", why); ul_send(b, (size_t)n);
	OSThread *t = OSGetCurrentThread();
	for (int i = 0; i < 128 && t->activeLink.prev; i++) t = t->activeLink.prev;
	for (int i = 0; t && i < 128; i++, t = t->activeLink.next) {
		OSMutex *m = t->mutex;
		n = snprintf(b, sizeof b, "th %p '%s' st %u pc %08x lr %08x", (void *)t, name_of(t), (unsigned)t->state, (unsigned)t->context.srr0, (unsigned)t->context.lr);
		if (m && n < (int)sizeof b - 100) n += snprintf(b + n, sizeof b - n, " waits mutex %p owner %p '%s'", (void *)m, (void *)m->owner, name_of(m->owner));
		if (n < (int)sizeof b - 120) n += snprintf(b + n, sizeof b - n, " stack");
		uint32_t sp = t->context.gpr[1]; const uint32_t top = (uint32_t)(uintptr_t)t->stackStart, low = (uint32_t)(uintptr_t)t->stackEnd;
		for (int k = 0; k < 14 && sp >= low && sp + 8 <= top && !(sp & 3) && n < (int)sizeof b - 12; k++) {
			const uint32_t next = *(const uint32_t *)(uintptr_t)sp; if (next <= sp || next + 8 > top || (next & 3)) break;
			n += snprintf(b + n, sizeof b - n, " %08x", (unsigned)*(const uint32_t *)(uintptr_t)(next + 4)); sp = next;
		}
		b[n++] = '\n'; ul_send(b, (size_t)n);
		OSSleepTicks(OSMillisecondsToTicks(2));
	}
	n = snprintf(b, sizeof b, "DUMP end\n"); ul_send(b, (size_t)n);
}

static OSThread ul_thread;
static uint8_t ul_stack[32 << 10] __attribute__((aligned(16)));
static int ul_main(int argc, void *argv) {
	(void)argc; (void)argv;
	extern volatile uint32_t gx2_main_steps, gx2_worker_items;
	extern uint32_t gx2_debug_frames(void), plat_wiiu_log_stuck_ms(void);
	extern const char *gx2_debug_main_at(void), *gx2_debug_worker_at(void);
	extern uint64_t wiiu_import_calls(void);
	extern uint32_t fsio_calls(void), fsio_busy_ms(void);
	extern const char *fsio_op(void);
	extern volatile const char *gx_stage;
	extern volatile uint32_t gx_stage_v, gx_stage_f, gx_stage_n, gx_heap_line, gx_heap_size, gx_heap_bad;
	const OSTime start = OSGetTime(); OSTime next = start; uint32_t seq = 0;
	uint32_t seen_items = 0, seen_frame = 0, dumps = 0, stage_dumps = 0; OSTime moved = start;
	for (;;) {
		while (ring_r != __atomic_load_n(&ring_w, __ATOMIC_ACQUIRE)) {
			ul_send(ring[ring_r % UL_N].s, ring[ring_r % UL_N].n);
			__atomic_store_n(&ring_r, ring_r + 1, __ATOMIC_RELEASE);
		}
		const OSTime now = OSGetTime();
		if (now >= next) {
			next = now + (OSTime)OSMillisecondsToTicks(500);
			char b[UL_LEN];
			const int n = snprintf(b, sizeof b, "beat %u t=%u ms frame %u steps %u items %u imports %llu gpu %llu/%llu sd %u lost %u main '%s' gfx '%s' stage '%s' heap %u/%u bad %u cores %u %u %u fs %u '%s' %u ms\n",
			                       ++seq, (unsigned)OSTicksToMilliseconds(now - start), (unsigned)gx2_debug_frames(), (unsigned)gx2_main_steps, (unsigned)gx2_worker_items,
			                       (unsigned long long)wiiu_import_calls(), (unsigned long long)GX2GetRetiredTimeStamp(), (unsigned long long)GX2GetLastSubmittedTimeStamp(),
			                       (unsigned)plat_wiiu_log_stuck_ms(), (unsigned)ring_lost, gx2_debug_main_at(), gx2_debug_worker_at(),
			                       (const char *)gx_stage, (unsigned)gx_heap_line, (unsigned)gx_heap_size, (unsigned)gx_heap_bad, (unsigned)core_ticks[0], (unsigned)core_ticks[1], (unsigned)core_ticks[2], (unsigned)fsio_calls(), fsio_op(), (unsigned)fsio_busy_ms());
			if (n > 0) ul_send(b, n < (int)sizeof b ? (size_t)n : sizeof b - 1);
		}
		{	/* the graphics thread or the game's frames standing still: everything's whereabouts, after 1.2 s and again after 3 s */
			const uint32_t it = gx2_worker_items, fr = gx2_debug_frames();
			if ((it != seen_items && fr != seen_frame) || !fr || !ProcUIInForeground()) { seen_items = it; seen_frame = fr; moved = now; stage_dumps = 0; }
			const uint32_t still = (uint32_t)OSTicksToMilliseconds(now - moved);
			if (dumps < 12 && stage_dumps < 2 && still > (stage_dumps ? 3000u : 1200u)) {
				static char why[256];
				snprintf(why, sizeof why, "still %u ms: frame %u, stage '%s' v %#x f %#x n %u heap line %u size %u, cores %u %u %u, file call '%s' %u ms", (unsigned)still, (unsigned)fr, (const char *)gx_stage, (unsigned)gx_stage_v, (unsigned)gx_stage_f, (unsigned)gx_stage_n, (unsigned)gx_heap_line, (unsigned)gx_heap_size, (unsigned)core_ticks[0], (unsigned)core_ticks[1], (unsigned)core_ticks[2], fsio_op(), (unsigned)fsio_busy_ms());
				stage_dumps++; dumps++; ul_dump(why);
			}
		}
		OSSleepTicks(OSMillisecondsToTicks(10));
	}
	return 0;
}

void udplog_start(void) {
	const char *e = getenv("NATIV_LOG_UDP");
	if (!e || !*e || !strcmp(e, "0")) { ul_off = 1; return; }
	char host[64]; snprintf(host, sizeof host, "%s", e);
	char *c = strchr(host, ':'); int port = 4405; if (c) { *c = 0; port = atoi(c + 1); }
	memset(&ul_to, 0, sizeof ul_to); ul_to.sin_family = AF_INET; ul_to.sin_port = htons((uint16_t)port);
	if (!inet_aton(host, &ul_to.sin_addr) || (ul_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) < 0) {
		ul_off = 1; fprintf(stderr, "wiiu: no log over the network (%s)\n", e); return;
	}
	/* priority 8: above the game's threads (16) and the stall watch (10), so a core kept busy can't silence it */
	if (!OSCreateThread(&ul_thread, ul_main, 0, 0, ul_stack + sizeof ul_stack, sizeof ul_stack, 8, OS_THREAD_ATTRIB_AFFINITY_ANY)) { ul_off = 1; return; }
	OSSetThreadName(&ul_thread, "nativ udp log");
	poke_start();
	OSResumeThread(&ul_thread);
	fprintf(stderr, "wiiu: log over the network to %s:%d\n", host, port);
}
