/* The Wii U probe: what the runtime will need from the console, measured before the runtime is ported. Logs through
 * OSReport (Cemu: logflag bit 17) and prints each result; exits by itself so a scripted Cemu run ends.
 *  - the biggest block the default heap gives (the Vita's guest window lives in one)
 *  - a thread with its own thread-specific value, as every guest thread is a host thread
 *  - a 64-bit value updated under a lock across threads (rt.h's recomp_atomic64_*)
 *  - byte-reversed loads (rt.h's LE32), checked on known bytes */
#include <coreinit/memdefaultheap.h>
#include <coreinit/memheap.h>
#include <coreinit/memexpheap.h>
#include <coreinit/thread.h>
#include <coreinit/debug.h>
#include <coreinit/time.h>
#include <whb/proc.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>
#include <pthread.h>

/* (no __thread in an RPX: elf2rpl refuses the TPREL relocations. A thread's own value goes through OSSetThreadSpecific) */
static int tls_value;
static int thread_tls_ok;
static int probe_thread(int argc, void *argv) {
	(void)argc; (void)argv;
	OSSetThreadSpecific(OS_THREAD_SPECIFIC_0, (void *)42);
	OSSleepTicks(OSMillisecondsToTicks(5));
	thread_tls_ok = (uintptr_t)OSGetThreadSpecific(OS_THREAD_SPECIFIC_0) == 42;
	return 7;
}

static pthread_mutex_t m64 = PTHREAD_MUTEX_INITIALIZER;
static uint64_t counter64;
static void *adder(void *arg) {
	(void)arg;
	for (int i = 0; i < 100000; i++) { pthread_mutex_lock(&m64); counter64 += 0x100000001ull; pthread_mutex_unlock(&m64); }
	return 0;
}

int main(int argc, char **argv) {
	(void)argc; (void)argv;
	WHBProcInit();
	WHBLogCafeInit();
	WHBLogPrint("nativ-probe: start");

	/* the largest single block: halve from 1.5 GiB until one fits */
	uint32_t free_total = MEMGetTotalFreeSizeForExpHeap(MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM2));
	uint32_t best = 0;
	for (uint32_t sz = 0x60000000u; sz >= 0x01000000u; sz -= 0x01000000u) {
		void *p = MEMAllocFromDefaultHeapEx(sz, 0x1000);
		if (p) { best = sz; WHBLogPrintf("nativ-probe: biggest block 0x%08x (%u MiB) at %p", sz, sz >> 20, p); MEMFreeToDefaultHeap(p); break; }
	}
	WHBLogPrintf("nativ-probe: MEM2 free total 0x%08x (%u MiB), biggest %u MiB", free_total, free_total >> 20, best >> 20);

	/* a coreinit thread with TLS */
	OSThread *t = (OSThread *)memalign(16, sizeof(OSThread));
	void *stack = memalign(16, 0x10000);
	OSSetThreadSpecific(OS_THREAD_SPECIFIC_0, (void *)1); tls_value = 1;
	int ok = t && stack && OSCreateThread(t, probe_thread, 0, NULL, (uint8_t *)stack + 0x10000, 0x10000, 16, OS_THREAD_ATTRIB_AFFINITY_ANY);
	int rc = -1;
	if (ok) { OSResumeThread(t); OSJoinThread(t, &rc); }
	WHBLogPrintf("nativ-probe: thread created %d rc %d tls in thread %s, main's own still %d", ok, rc, thread_tls_ok ? "ok" : "BAD", (int)(uintptr_t)OSGetThreadSpecific(OS_THREAD_SPECIFIC_0));

	/* pthreads (wut's) and a 64-bit value under a lock */
	pthread_t a, b;
	int pa = pthread_create(&a, NULL, adder, NULL), pb = pthread_create(&b, NULL, adder, NULL);
	if (!pa) pthread_join(a, NULL);
	if (!pb) pthread_join(b, NULL);
	WHBLogPrintf("nativ-probe: pthreads %d/%d counter64 0x%08x%08x (want 0x00030d4000030d40)", pa, pb, (unsigned)(counter64 >> 32), (unsigned)counter64);

	/* little-endian bytes read through a byte-reversed load */
	static const uint8_t le[4] = {0x78, 0x56, 0x34, 0x12};
	uint32_t v; memcpy(&v, le, 4); v = __builtin_bswap32(v);
	WHBLogPrintf("nativ-probe: LE32 0x%08x (want 0x12345678)", v);

	WHBLogPrint("nativ-probe: done");
	WHBLogCafeDeinit();
	WHBProcShutdown();
	return 0;
}
