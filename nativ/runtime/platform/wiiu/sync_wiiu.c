/* newlib's locks and condition variables (what pthread_mutex_* / pthread_cond_* sit on, devkitPro's __syscall_lock_* and
 * __syscall_cond_*) on coreinit's OSMutex and OSCondition instead of wut's OSFastMutex and OSFastCondition. build.sh
 * links these in with ld --wrap, so newlib's calls reach them and wut's stay unused.
 *
 * Why: OSFastCond_Wait, as Cemu emulates it, gives its OSFastMutex up without the mutex's contention lock, which
 * OSFastMutex_Lock holds between seeing the mutex owned and queueing itself. A thread that saw it owned just before the
 * waiter let it go then queued itself after the waiter's (empty-queue) wake-up and slept for good, with the mutex free:
 * the kernel's LwCond wait (kernel.c cond_wait) and the LwMutex unlock of the thread that was to signal it blocked each
 * other, God of War Collection's FIOS mount stopping about one start in six (2026-11-29). OSMutex and OSCondition do
 * everything under the scheduler lock, so the release, the queueing and the wake can't interleave.
 *
 * A timed wait: OSWaitCond can't time out, so an alarm signals the condition -- periodic, first at the deadline and then
 * every millisecond until the waiter cancels it, so a signal that lands before the waiter sleeps (the race 3dii-u found
 * in wut's one-shot alarm) is followed by another. A wake is free to be early or spurious: every caller of a condition
 * variable checks its own predicate. */
#include <coreinit/mutex.h>
#include <coreinit/condition.h>
#include <coreinit/alarm.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <coreinit/memdefaultheap.h>
#include <sys/lock.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

static OSMutex *mutex_of(_LOCK_T *lock) {
	OSMutex *m = (OSMutex *)(uintptr_t)__atomic_load_n(lock, __ATOMIC_ACQUIRE);
	if (__builtin_expect(m != 0, 1)) return m;
	OSMutex *n = (OSMutex *)MEMAllocFromDefaultHeapEx(sizeof *n, 8);
	OSInitMutex(n);
	_LOCK_T expect = 0;
	if (__atomic_compare_exchange_n(lock, &expect, (_LOCK_T)(uintptr_t)n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return n;
	MEMFreeToDefaultHeap(n);   /* (another thread made it first: theirs) */
	return (OSMutex *)(uintptr_t)expect;
}
static OSCondition *cond_of(_COND_T *cond) {
	OSCondition *c = (OSCondition *)(uintptr_t)__atomic_load_n(cond, __ATOMIC_ACQUIRE);
	if (__builtin_expect(c != 0, 1)) return c;
	OSCondition *n = (OSCondition *)MEMAllocFromDefaultHeapEx(sizeof *n, 8);
	OSInitCond(n);
	_COND_T expect = 0;
	if (__atomic_compare_exchange_n(cond, &expect, (_COND_T)(uintptr_t)n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return n;
	MEMFreeToDefaultHeap(n);
	return (OSCondition *)(uintptr_t)expect;
}

/* ---- locks (an OSMutex is recursive itself: the recursive lock's counter isn't needed) */
void __wrap___syscall_lock_acquire(_LOCK_T *lock) { OSLockMutex(mutex_of(lock)); }
int __wrap___syscall_lock_try_acquire(_LOCK_T *lock) { return OSTryLockMutex(mutex_of(lock)) ? 0 : 1; }
void __wrap___syscall_lock_release(_LOCK_T *lock) { OSUnlockMutex(mutex_of(lock)); }
void __wrap___syscall_lock_close(_LOCK_T *lock) {
	OSMutex *m = (OSMutex *)(uintptr_t)__atomic_exchange_n(lock, 0, __ATOMIC_ACQ_REL);
	if (m) MEMFreeToDefaultHeap(m);
}
void __wrap___syscall_lock_acquire_recursive(_LOCK_RECURSIVE_T *lock) { OSLockMutex(mutex_of(&lock->lock)); lock->counter++; }
int __wrap___syscall_lock_try_acquire_recursive(_LOCK_RECURSIVE_T *lock) { if (!OSTryLockMutex(mutex_of(&lock->lock))) return 1; lock->counter++; return 0; }
void __wrap___syscall_lock_release_recursive(_LOCK_RECURSIVE_T *lock) { lock->counter--; OSUnlockMutex(mutex_of(&lock->lock)); }
void __wrap___syscall_lock_close_recursive(_LOCK_RECURSIVE_T *lock) { __wrap___syscall_lock_close(&lock->lock); }

/* ---- condition variables */
int __wrap___syscall_cond_signal(_COND_T *cond) { OSSignalCond(cond_of(cond)); return 0; }   /* (OSSignalCond wakes every waiter: allowed) */
int __wrap___syscall_cond_broadcast(_COND_T *cond) { OSSignalCond(cond_of(cond)); return 0; }
void __wrap___syscall_cond_close(_COND_T *cond) {
	OSCondition *c = (OSCondition *)(uintptr_t)__atomic_exchange_n(cond, 0, __ATOMIC_ACQ_REL);
	if (c) MEMFreeToDefaultHeap(c);
}
/* the timed wait's alarm: one per thread, never freed (2026-12-01). It was on the waiting thread's stack: an alarm cancelled while
 * the system's alarm thread ("SYS Alarm App IO Core 1") was already handling it was read there after wait_on had returned, its
 * callback pointer by then whatever the stack held -- an ISI at 0x91ed6000 in that system thread, the console frozen (the
 * graphics queues' 2 ms timed waits, 2026-12-01, made it a matter of minutes). The callback reaches the condition through the
 * thread's own record, cleared after the cancel */
typedef struct { OSAlarm alarm; OSCondition *cond; } TimedWait;
/* (the thread's record in its OS_THREAD_SPECIFIC_2: platform_wiiu.c has 0 and 1, wut 14 and 15; a __thread here took TLS relocations elf2rpl refuses) */
static void alarm_signal(OSAlarm *alarm, OSContext *ctx) {
	(void)ctx;
	TimedWait *w = (TimedWait *)OSGetAlarmUserData(alarm);
	OSCondition *c = w ? __atomic_load_n(&w->cond, __ATOMIC_ACQUIRE) : 0;
	if (c) OSSignalCond(c);
}
/* (2026-12-03) A timed wait without any alarm of ours: the mutex let go, a sleep of at most a millisecond, the mutex taken
 * back -- an early (spurious) wake, which every caller allows, and a signal seen at worst a millisecond late. The periodic
 * alarms below were set and cancelled thousands of times a second from every core; three console freezes caught over the
 * network log each stopped a core dead (its idle-priority probe never ran again, whatever thread it showed running: Aroma's
 * IO thread, a game thread) with these timed waits in flight, the way a corrupted alarm queue walked with interrupts off
 * would. NATIV_ALARM_WAIT=1: the alarms, as before */
static int alarm_waits = -1;
static int wait_poll(OSMutex *m, uint64_t timeout_ns) {
	const OSTime now = OSGetTime(), slice = (OSTime)OSMillisecondsToTicks(1);
	OSTime d = (OSTime)OSNanosecondsToTicks(timeout_ns); if (d > slice || d <= 0) d = slice;
	/* (an OSMutex is recursive: all of the thread's holds given up and taken back, as OSWaitCond does) */
	int held = 0; while (m->owner == OSGetCurrentThread() && m->count > 0) { OSUnlockMutex(m); held++; }
	OSSleepTicks(d);
	while (held--) OSLockMutex(m);
	return OSGetTime() - now >= (OSTime)OSNanosecondsToTicks(timeout_ns) ? ETIMEDOUT : 0;
}
static int wait_on(OSCondition *c, OSMutex *m, uint64_t timeout_ns) {
	if (timeout_ns == UINT64_MAX) { OSWaitCond(c, m); return 0; }
	if (!timeout_ns) return ETIMEDOUT;
	if (alarm_waits < 0) { const char *e = getenv("NATIV_ALARM_WAIT"); alarm_waits = e && *e == '1'; }
	if (!alarm_waits) return wait_poll(m, timeout_ns);
	TimedWait *w = (TimedWait *)OSGetThreadSpecific(OS_THREAD_SPECIFIC_2);
	if (!w) {
		w = (TimedWait *)MEMAllocFromDefaultHeapEx(sizeof *w, 64);
		if (!w) { OSWaitCond(c, m); return 0; }   /* (no memory: an untimed wait -- the callers' conditions are signalled too) */
		memset(w, 0, sizeof *w); OSCreateAlarm(&w->alarm); OSSetAlarmUserData(&w->alarm, w); OSSetThreadSpecific(OS_THREAD_SPECIFIC_2, w);
	}
	/* (OSSetPeriodicAlarm's start is an absolute OSGetTime, as coreinit and Cemu take it -- wut's header calls it a duration) */
	const OSTime deadline = OSGetTime() + (OSTime)OSNanosecondsToTicks(timeout_ns);
	__atomic_store_n(&w->cond, c, __ATOMIC_RELEASE);
	OSSetPeriodicAlarm(&w->alarm, deadline, OSMillisecondsToTicks(1), alarm_signal);
	OSWaitCond(c, m);
	OSCancelAlarm(&w->alarm);
	__atomic_store_n(&w->cond, (OSCondition *)0, __ATOMIC_RELEASE);
	return OSGetTime() >= deadline ? ETIMEDOUT : 0;
}
int __wrap___syscall_cond_wait(_COND_T *cond, _LOCK_T *lock, uint64_t timeout_ns) { return wait_on(cond_of(cond), mutex_of(lock), timeout_ns); }
int __wrap___syscall_cond_wait_recursive(_COND_T *cond, _LOCK_RECURSIVE_T *lock, uint64_t timeout_ns) {
	const uint32_t n = lock->counter;   /* (OSWaitCond gives the whole recursion up and takes it back) */
	const int r = wait_on(cond_of(cond), mutex_of(&lock->lock), timeout_ns);
	lock->counter = n;
	return r;
}
