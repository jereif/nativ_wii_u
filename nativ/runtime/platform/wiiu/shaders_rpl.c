/* shaders_rpl.c (2026-12-05): nativ_shaders.rpl -- SPIRV-Cross (shaders_glsl.c), CafeGLSL and its .gsh writer in an RPL of
 * their own, ~6 MB of code that the game's RPX (under 32 MiB) then doesn't carry. On the console's card:
 * sd:/wiiu/libs/nativ_shaders.rpl (Aroma); Cemu: its cafeLibs folder. The strings it returns are its own heap's: ns_rpl_free */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/reent.h>
#include <coreinit/dynload.h>
#include <coreinit/debug.h>
#include <coreinit/memdefaultheap.h>
char *ns_to_glsl(const uint32_t *words, uint32_t nwords);
char *ns_rpl_to_glsl(const uint32_t *words, uint32_t nwords) { return ns_to_glsl(words, nwords); }
void ns_rpl_free(void *p) { free(p); }

/* The RPL's allocator (2026-12-05). wut's for RPLs (wut_malloc) reallocs by asking MEMGetSizeForMBlockExpHeap the block's old
 * size, but a wut program (our RPX) has replaced the default heap with its own newlib heap, which is no ExpHeap: the size read
 * was garbage and Mesa's ralloc tree was corrupted at its first compile, in Cemu and on the console alike. Here: blocks from the
 * default heap (so they live in the program's heap) with their size kept in a header just before them */
typedef struct { void *base; size_t size; } Hdr;
static void *take(size_t n, size_t align) {
	if (align < 16) align = 16;
	uint8_t *base = (uint8_t *)MEMAllocFromDefaultHeapEx(n + align + sizeof(Hdr), 16);
	if (!base) { errno = ENOMEM; return 0; }
	uint8_t *p = (uint8_t *)(((uintptr_t)base + sizeof(Hdr) + align - 1) & ~(uintptr_t)(align - 1));
	((Hdr *)p)[-1].base = base; ((Hdr *)p)[-1].size = n;
	return p;
}
static void give(void *p) { if (p) MEMFreeToDefaultHeap(((Hdr *)p)[-1].base); }
static void *again(void *p, size_t n) {
	if (!p) return take(n, 16);
	if (!n) { give(p); return 0; }
	const size_t old = ((Hdr *)p)[-1].size;
	void *q = take(n, 16); if (!q) return 0;
	memcpy(q, p, old < n ? old : n); give(p);
	return q;
}
static void *zeroed(size_t a, size_t b) {
	if (b && a > (size_t)-1 / b) { errno = ENOMEM; return 0; }
	void *p = take(a * b, 16); if (p) memset(p, 0, a * b);
	return p;
}
void __init_wut_malloc(void) {}   /* (wut_malloc.o kept out of the link) */
void *_malloc_r(struct _reent *r, size_t n) { (void)r; return take(n, 16); }
void _free_r(struct _reent *r, void *p) { (void)r; give(p); }
void *_realloc_r(struct _reent *r, void *p, size_t n) { (void)r; return again(p, n); }
void *_calloc_r(struct _reent *r, size_t a, size_t b) { (void)r; return zeroed(a, b); }
void *_memalign_r(struct _reent *r, size_t al, size_t n) { (void)r; return take(n, al); }
void *malloc(size_t n) { return take(n, 16); }
void free(void *p) { give(p); }
void *realloc(void *p, size_t n) { return again(p, n); }
void *calloc(size_t a, size_t b) { return zeroed(a, b); }
void *memalign(size_t al, size_t n) { return take(n, al); }
void *aligned_alloc(size_t al, size_t n) { return take(n, al); }
int posix_memalign(void **out, size_t al, size_t n) { void *p = take(n, al); if (!p) return ENOMEM; *out = p; return 0; }
size_t malloc_usable_size(void *p) { return p ? ((Hdr *)p)[-1].size : 0; }

/* the RPL's entry (build.sh links with -Wl,--entry=nativ_rpl_start): wut 1.9.2's crt0_rpl does the same start but returns
 * without restoring the link register, so the loader loops in it for good (Cemu, 2026-12-05) */
extern void __init_wut(void), __eabi(void);
int32_t nativ_rpl_start(OSDynLoad_Module module, OSDynLoad_EntryReason reason) {
	(void)module;
	if (reason == OS_DYNLOAD_LOADED) { __init_wut(); __eabi(); }   /* (__eabi: the C++ static constructors) */
	OSReport("nativ_shaders: entry, reason %d\n", (int)reason);
	return 0;
}
/* (wut's crt0_rpl still refers to it) */
int32_t rpl_entry(OSDynLoad_Module module, OSDynLoad_EntryReason reason) { (void)module; (void)reason; return 0; }
