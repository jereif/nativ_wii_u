/* shaders_stub.c (2026-12-05, NATIV_SHADER_RPL=1): the shader compilers' functions in the game's RPX, forwarded into
 * nativ_shaders.rpl (shaders_rpl.c), loaded on the first call */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <coreinit/dynload.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <cafeglsl/CafeGLSLCompiler.h>

static char *(*p_glsl)(const uint32_t *, uint32_t);
static void (*p_free)(void *);
static void (*p_init)(void);
static const char *(*p_version)(void);
static GX2ShaderMode (*p_vs)(const char *, GLSLCompileMode, GX2VertexShader **, char *, int, GLSL_COMPILER_FLAG);
static GX2ShaderMode (*p_ps)(const char *, GLSLCompileMode, GX2PixelShader **, char *, int, GLSL_COMPILER_FLAG);
static int (*p_gsh)(const GX2VertexShader *, const GX2PixelShader *, const char *);
static int state;   /* 0 not tried, 1 loaded, -1 not there */

/* The RPL has a C library of its own (wut's), which keeps its per-thread data -- the newlib reent, pthread keys (Mesa's
 * thread-locals) -- in the same OSThread specific slots as ours: read as one another's, CafeGLSL's allocator lists were
 * corrupted (Cemu, 2026-12-05). Around every call into it the thread's slots are swapped for the RPL's own, kept here */
typedef struct { OSThread *t; void *rpl[16]; } Slots;
static Slots slots[8];
static void *ours_saved[16];
static OSMutex call_lock; static int call_lock_up;
static Slots *enter(void) {
	if (!call_lock_up) { OSInitMutex(&call_lock); call_lock_up = 1; }
	OSLockMutex(&call_lock);
	OSThread *t = OSGetCurrentThread(); Slots *s = 0;
	for (int i = 0; i < 8 && !s; i++) if (slots[i].t == t) s = &slots[i];
	for (int i = 0; i < 8 && !s; i++) if (!slots[i].t) { s = &slots[i]; s->t = t; }
	if (!s) { s = &slots[7]; s->t = t; memset(s->rpl, 0, sizeof s->rpl); }
	for (int k = 0; k < 16; k++) { ours_saved[k] = OSGetThreadSpecific((OSThreadSpecificID)k); OSSetThreadSpecific((OSThreadSpecificID)k, s->rpl[k]); }
	return s;
}
static void leave(Slots *s) {
	for (int k = 0; k < 16; k++) { s->rpl[k] = OSGetThreadSpecific((OSThreadSpecificID)k); OSSetThreadSpecific((OSThreadSpecificID)k, ours_saved[k]); }
	OSUnlockMutex(&call_lock);
}

static int find(OSDynLoad_Module m, const char *name, void *out) { return OSDynLoad_FindExport(m, OS_DYNLOAD_EXPORT_FUNC, name, (void **)out) == OS_DYNLOAD_OK; }
static int load(void) {
	if (state) return state > 0;
	state = -1;
	/* (2026-12-11) the channel's own copy first (its code folder, make_title.py puts it there), then the card's */
	static const char *const names[] = { "nativ_shaders", "~/wiiu/libs/nativ_shaders.rpl" };
	OSDynLoad_Module m = 0; OSDynLoad_Error e = 0; const char *from = 0;
	for (int i = 0; i < 2 && !from; i++) {
		fprintf(stderr, "gx2: loading %s...\n", names[i]);
		e = OSDynLoad_Acquire(names[i], &m);
		fprintf(stderr, "gx2: OSDynLoad_Acquire %s: %#x\n", names[i], (unsigned)e);
		if (e == OS_DYNLOAD_OK) from = names[i];
	}
	if (!from) { fprintf(stderr, "gx2: nativ_shaders.rpl didn't load: new shaders can't be compiled (not in the channel's code folder nor sd:/wiiu/libs/)\n"); return 0; }
	const int ok = find(m, "ns_rpl_to_glsl", &p_glsl) && find(m, "ns_rpl_free", &p_free) && find(m, "InitGLSLCompiler", &p_init)
	            && find(m, "GetGLSLCompilerVersion", &p_version) && find(m, "CompileVertexShader", &p_vs)
	            && find(m, "CompilePixelShader", &p_ps) && find(m, "gx2_write_gsh", &p_gsh);
	if (!ok) { fprintf(stderr, "gx2: %s loaded but lacks an export\n", from); return 0; }
	fprintf(stderr, "gx2: shader compilers from %s\n", from);
	state = 1; return 1;
}
char *ns_to_glsl(const uint32_t *words, uint32_t nwords) {
	if (!load()) return 0;
	Slots *s = enter(); char *theirs = p_glsl(words, nwords); leave(s); if (!theirs) return 0;
	char *ours = strdup(theirs); s = enter(); p_free(theirs); leave(s); return ours;
}
void InitGLSLCompiler(void) { if (load()) { Slots *s = enter(); p_init(); leave(s); } }
const char *GetGLSLCompilerVersion(void) { if (!load()) return "(no nativ_shaders.rpl)"; Slots *s = enter(); const char *v = p_version(); leave(s); return v; }
GX2ShaderMode CompileVertexShader(const char *src, GLSLCompileMode mode, GX2VertexShader **out, char *log, int n, GLSL_COMPILER_FLAG fl) {
	if (!load()) { if (log && n) snprintf(log, n, "no nativ_shaders.rpl"); return GLSL_SHADER_MODE_ERROR; }
	Slots *s = enter(); const GX2ShaderMode r = p_vs(src, mode, out, log, n, fl); leave(s); return r;
}
GX2ShaderMode CompilePixelShader(const char *src, GLSLCompileMode mode, GX2PixelShader **out, char *log, int n, GLSL_COMPILER_FLAG fl) {
	if (!load()) { if (log && n) snprintf(log, n, "no nativ_shaders.rpl"); return GLSL_SHADER_MODE_ERROR; }
	Slots *s = enter(); const GX2ShaderMode r = p_ps(src, mode, out, log, n, fl); leave(s); return r;
}
int gx2_write_gsh(const GX2VertexShader *vs, const GX2PixelShader *ps, const char *path) { if (!load()) return 0; Slots *s = enter(); const int r = p_gsh(vs, ps, path); leave(s); return r; }
