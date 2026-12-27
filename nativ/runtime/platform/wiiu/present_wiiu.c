/* The picture on the TV and the GamePad: display.c's gfx_present (each frame the game flips to: a guest framebuffer's
 * address, size, pitch and format) is only noted here; the main thread, GX2's (WHBGfx was set up on it), takes the latest
 * at each of its presents, copies it into a texture and draws it as one quad on each screen -- the game's aspect kept,
 * black bars -- with a fixed shader pair (present_shader.h). The Vita's A8B8G8R8 keeps its bytes as R, G, B, A in memory,
 * as GX2's R8G8B8A8 does: the rows go across as they are, the alpha channel read as one.
 * (A GX2CopySurface or GX2CopyColorBufferToScanBuffer of a CPU-written linear surface showed nothing in Cemu: a draw is
 * what every Wii U title does.) NATIV_PRESENT_TEST=1: a colour test card instead of the game. */
#include "rt.h"
#include "present_shader.h"
#include <whb/gfx.h>
#include <gx2/display.h>
#include <gx2/swap.h>
#include <gx2/event.h>
#include <gx2/surface.h>
#include <gx2/texture.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/draw.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/state.h>
#include <gx2/utils.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/cache.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile uint32_t fb_base, fb_w, fb_h, fb_pitch, fb_fmt, fb_seq;
/* (gfx_soft.c's present calls it, A8B8G8R8 frames only, as window.c's on PC) */
void window_present(uint32_t base, uint32_t width, uint32_t height, uint32_t pitch) {
	fb_base = base; fb_w = width; fb_h = height; fb_pitch = pitch; fb_fmt = 0;
	__atomic_add_fetch(&fb_seq, 1, __ATOMIC_RELEASE);
}

static GX2VertexShader vs; static GX2PixelShader ps; static GX2FetchShader fs;
static GX2AttribStream attrs[3];
static GX2Texture tex; static GX2Sampler samp;
static float *quad[2];   /* (TV, GamePad: 4 vertices of 10 floats) */
static uint32_t quad_for_w[2], quad_for_h[2]; static float quad_for_u[2], quad_for_v[2];
static int up;

static void *gpu_alloc(uint32_t size, uint32_t align) { void *p = MEMAllocFromDefaultHeapEx(size, align); if (p) memset(p, 0, size); return p; }
static void attr(int k, uint32_t loc, uint32_t comps, uint32_t off) {
	attrs[k].location = loc; attrs[k].buffer = 0; attrs[k].offset = off;
	attrs[k].format = comps == 2 ? GX2_ATTRIB_FORMAT_FLOAT_32_32 : GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32;
	attrs[k].type = GX2_ATTRIB_INDEX_PER_VERTEX; attrs[k].aluDivisor = 0;
	attrs[k].mask = GX2_COMP_MAP(GX2_SQ_SEL_X, GX2_SQ_SEL_Y, GX2_SQ_SEL_Z, GX2_SQ_SEL_W); attrs[k].endianSwap = GX2_ENDIAN_SWAP_DEFAULT;
}
static int texture_for(uint32_t w, uint32_t h) {   /* (re)made when the game's framebuffer size changes */
	if (tex.surface.image && tex.surface.width == w && tex.surface.height == h) return 1;
	if (tex.surface.image) MEMFreeToDefaultHeap(tex.surface.image);
	memset(&tex, 0, sizeof tex);
	tex.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D; tex.surface.width = w; tex.surface.height = h; tex.surface.depth = 1;
	tex.surface.mipLevels = 1; tex.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; tex.surface.aa = GX2_AA_MODE1X;
	tex.surface.use = GX2_SURFACE_USE_TEXTURE; tex.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
	tex.viewNumMips = 1; tex.viewNumSlices = 1;
	tex.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_1);   /* (the Vita's alpha isn't the screen's) */
	GX2CalcSurfaceSizeAndAlignment(&tex.surface);
	GX2InitTextureRegs(&tex);
	tex.surface.image = gpu_alloc(tex.surface.imageSize, tex.surface.alignment);
	fprintf(stderr, "wiiu present: texture %ux%u (pitch %u)\n", w, h, tex.surface.pitch);
	return tex.surface.image != 0;
}
void wiiu_present_init(void) {
	WHBGfxInit();
	void *vp = gpu_alloc(sizeof present_modulate_vs, GX2_SHADER_PROGRAM_ALIGNMENT), *pp = gpu_alloc(sizeof present_modulate_ps, GX2_SHADER_PROGRAM_ALIGNMENT);
	if (!vp || !pp) { fprintf(stderr, "wiiu present: no memory\n"); return; }
	memcpy(vp, present_modulate_vs, sizeof present_modulate_vs); memcpy(pp, present_modulate_ps, sizeof present_modulate_ps);
	memset(&vs, 0, sizeof vs); memset(&ps, 0, sizeof ps);
	memcpy(&vs.regs, present_modulate_vs_regs, sizeof vs.regs); memcpy(&ps.regs, present_modulate_ps_regs, sizeof ps.regs);
	/* (the pair's pixel shader keeps an input slot 0 for the fragment position with the first parameter's semantic: Cemu
	 * then declares it twice and the shader fails; a semantic no vertex shader exports keeps the slots in place -- the
	 * Mario port's note) */
	if (!(ps.regs.spi_ps_in_control_0 & (1u << 8)) && ps.regs.num_spi_ps_input_cntl > 1)
		ps.regs.spi_ps_input_cntls[0] = (ps.regs.spi_ps_input_cntls[0] & ~0xffu) | 0x7fu;
	vs.size = sizeof present_modulate_vs; vs.program = vp; vs.mode = GX2_SHADER_MODE_UNIFORM_REGISTER;
	ps.size = sizeof present_modulate_ps; ps.program = pp; ps.mode = GX2_SHADER_MODE_UNIFORM_REGISTER;
	attr(0, 0, 4, 0); attr(1, 1, 2, 16); attr(2, 5, 4, 24);
	fs.size = GX2CalcFetchShaderSizeEx(3, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
	fs.program = gpu_alloc(fs.size, GX2_SHADER_PROGRAM_ALIGNMENT);
	GX2InitFetchShaderEx(&fs, (uint8_t *)fs.program, 3, attrs, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, vs.program, vs.size);
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, ps.program, ps.size);
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, fs.program, fs.size);
	GX2InitSampler(&samp, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);
	for (int k = 0; k < 2; k++) quad[k] = (float *)gpu_alloc(4 * 10 * sizeof(float), GX2_VERTEX_BUFFER_ALIGNMENT);
	up = quad[0] && quad[1] && fs.program;
}

/* a screen's quad: the w x h picture fitted to the sw x sh screen, centred (clip space; texture top-left is (0,0)); u1, v1:
 * the share of the texture the picture covers */
static void quad_fit(int k, uint32_t w, uint32_t h, uint32_t sw, uint32_t sh, float u1, float v1) {
	if (quad_for_w[k] == w && quad_for_h[k] == h && quad_for_u[k] == u1 && quad_for_v[k] == v1) return;
	quad_for_w[k] = w; quad_for_h[k] = h; quad_for_u[k] = u1; quad_for_v[k] = v1;
	float sx = 1.0f, sy = (float)h * sw / ((float)w * sh);
	if (sy > 1.0f) { sx = 1.0f / sy; sy = 1.0f; }
	const float v[4][10] = {
		{-sx,  sy, 0, 1, 0, 0, 1, 1, 1, 1}, { sx,  sy, 0, 1, u1, 0, 1, 1, 1, 1},
		{ sx, -sy, 0, 1, u1, v1, 1, 1, 1, 1}, {-sx, -sy, 0, 1, 0, v1, 1, 1, 1, 1} };
	memcpy(quad[k], v, sizeof v);
	DCFlushRange(quad[k], sizeof v);
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, quad[k], sizeof v);
}
static void draw_screen_tex(int k, const GX2ColorBuffer *cb, const GX2Texture *t, uint32_t w, uint32_t h) {
	/* (2026-12-08) NATIV_TV_TEST=1: the TV cleared to red, to tell a dead output (stays black) from a draw that doesn't land */
	static int tvtest = -1; if (tvtest < 0) { const char *e = getenv("NATIV_TV_TEST"); tvtest = e && *e == '1'; }
	WHBGfxClearColor(tvtest && !k ? 0.6f : 0.0f, 0, 0, 1);
	static int said[2]; if (!said[k]++) fprintf(stderr, "wiiu present: %s colour buffer %ux%u, tv scan mode %d\n", k ? "GamePad" : "TV", cb->surface.width, cb->surface.height, (int)GX2GetSystemTVScanMode());
	if (!t || !t->surface.image) return;
	quad_fit(k, w, h, cb->surface.width, cb->surface.height, (float)w / t->surface.width, (float)h / t->surface.height);
	/* every state this draw depends on set here: none left to what the context had */
	GX2SetViewport(0, 0, (float)cb->surface.width, (float)cb->surface.height, 0.0f, 1.0f);
	GX2SetScissor(0, 0, cb->surface.width, cb->surface.height);
	GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, 0, 0, 0, 0, 0, 0, 0);
	GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
	GX2SetRasterizerClipControl(TRUE, TRUE);
	GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_REGISTER);
	GX2SetFetchShader(&fs); GX2SetVertexShader(&vs); GX2SetPixelShader(&ps);
	GX2SetPixelTexture(t, 0); GX2SetPixelSampler(&samp, 0);
	GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
	GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);   /* (no blending) */
	GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
	GX2SetAttribBuffer(0, 4 * 10 * sizeof(float), 10 * sizeof(float), quad[k]);
	GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
}
static float *quad_half[2];
static void draw_screen_blend(int k, const GX2ColorBuffer *cb, const GX2Texture *t, uint32_t w, uint32_t h, float alpha) {
	if (!t || !t->surface.image) return;
	if (!quad_half[k]) quad_half[k] = (float *)gpu_alloc(4 * 10 * sizeof(float), GX2_VERTEX_BUFFER_ALIGNMENT);
	if (!quad_half[k]) return;
	quad_fit(k, w, h, cb->surface.width, cb->surface.height, (float)w / t->surface.width, (float)h / t->surface.height);
	memcpy(quad_half[k], quad[k], 4 * 10 * sizeof(float));
	for (int i = 0; i < 4; i++) quad_half[k][i * 10 + 9] = alpha;
	DCFlushRange(quad_half[k], 4 * 10 * sizeof(float));
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, quad_half[k], 4 * 10 * sizeof(float));
	GX2SetViewport(0, 0, (float)cb->surface.width, (float)cb->surface.height, 0.0f, 1.0f);
	GX2SetScissor(0, 0, cb->surface.width, cb->surface.height);
	GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, 0, 0, 0, 0, 0, 0, 0);
	GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
	GX2SetRasterizerClipControl(TRUE, TRUE);
	GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_REGISTER);
	GX2SetFetchShader(&fs); GX2SetVertexShader(&vs); GX2SetPixelShader(&ps);
	GX2SetPixelTexture(t, 0); GX2SetPixelSampler(&samp, 0);
	GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
	GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_COMBINE_MODE_ADD,
		FALSE, GX2_BLEND_MODE_ZERO, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_ADD);
	GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
	GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
	GX2SetAttribBuffer(0, 4 * 10 * sizeof(float), 10 * sizeof(float), quad_half[k]);
	GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
	GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
}
/* the rear panel's cursor (input_wiiu.c, ZL held) over the picture: a small square, yellow, red while it touches */
static GX2Texture white; static float *mark[2];
static void draw_mark(int k, const GX2ColorBuffer *cb, uint32_t w, uint32_t h) {
	extern int wiiu_rear_cursor(int *x, int *y, int *down);
	int px, py, down; if (!wiiu_rear_cursor(&px, &py, &down)) return;
	if (!white.surface.image) {
		white.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D; white.surface.width = 4; white.surface.height = 4; white.surface.depth = 1; white.surface.mipLevels = 1;
		white.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8; white.surface.aa = GX2_AA_MODE1X; white.surface.use = GX2_SURFACE_USE_TEXTURE; white.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
		white.viewNumMips = 1; white.viewNumSlices = 1; white.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_1);
		GX2CalcSurfaceSizeAndAlignment(&white.surface); GX2InitTextureRegs(&white);
		white.surface.image = gpu_alloc(white.surface.imageSize, white.surface.alignment);
		if (!white.surface.image) return;
		memset(white.surface.image, 0xff, white.surface.imageSize); DCFlushRange(white.surface.image, white.surface.imageSize);
		GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, white.surface.image, white.surface.imageSize);
		for (int i = 0; i < 2; i++) mark[i] = (float *)gpu_alloc(4 * 10 * sizeof(float), GX2_VERTEX_BUFFER_ALIGNMENT);
	}
	if (!mark[k]) return;
	/* the picture's box on this screen (quad_fit's), the panel's 1920x1088 over it */
	float sx = 1.0f, sy = (float)h * cb->surface.width / ((float)w * cb->surface.height);
	if (sy > 1.0f) { sx = 1.0f / sy; sy = 1.0f; }
	const float cx = -sx + 2.0f * sx * ((float)px / 1920.0f), cy = sy - 2.0f * sy * ((float)py / 1088.0f);
	const float rx = 10.0f / (float)cb->surface.width * 2.0f, ry = 10.0f / (float)cb->surface.height * 2.0f;
	const float r = 1.0f, g = down ? 0.1f : 0.9f, b = 0.1f;
	const float v[4][10] = {
		{cx - rx, cy + ry, 0, 1, 0, 0, r, g, b, 1}, {cx + rx, cy + ry, 0, 1, 1, 0, r, g, b, 1},
		{cx + rx, cy - ry, 0, 1, 1, 1, r, g, b, 1}, {cx - rx, cy - ry, 0, 1, 0, 1, r, g, b, 1} };
	memcpy(mark[k], v, sizeof v); DCFlushRange(mark[k], sizeof v);
	GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, mark[k], sizeof v);
	GX2SetPixelTexture(&white, 0);
	GX2SetAttribBuffer(0, 4 * 10 * sizeof(float), 10 * sizeof(float), mark[k]);
	GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
}
static void draw_screen(int k, const GX2ColorBuffer *cb) { draw_screen_tex(k, cb, &tex, tex.surface.width, tex.surface.height); }
/* the GX2 backend's present (gfx_gx2.c): a render target's texture, its top-left w x h, on both screens */
void wiiu_present_target(const GX2Texture *t, uint32_t w, uint32_t h) {
	if (!up) return;
	static GX2Texture view; view = *t;   /* (opaque: the Vita's alpha isn't the screen's) */
	view.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_1);
	GX2InitTextureRegs(&view);
	if (w > t->surface.width) w = t->surface.width;
	if (h > t->surface.height) h = t->surface.height;
	GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, view.surface.image, view.surface.imageSize);
	/* WHBGfxFinishRender waits for the GPU (GX2DrawDone) after the swap, and WHBGfxBeginRender for every swap before to have
	 * flipped -- which happens only once the GPU has done that frame: either way the main thread sat ~45 ms in the present on the
	 * console and sent the GPU nothing meanwhile. Here: the swap and a flush, and a wait only while NATIV_PRESENT_INFLIGHT (2)
	 * swaps are still to flip. NATIV_PRESENT_SYNC=1: WHB's own */
	static int sync = -1; if (sync < 0) { const char *e = getenv("NATIV_PRESENT_SYNC"); sync = (e && atoi(e)) || (getenv("NATIV_PROF_GPU") && atoi(getenv("NATIV_PROF_GPU"))); }
	static uint32_t inflight; if (!inflight) { const char *e = getenv("NATIV_PRESENT_INFLIGHT"); inflight = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 2; }
	/* NATIV_GX2_FRAMEBLEND=1 (opt-in, toggleable via override.txt): emits one 50% blended intermediate frame (prev + curr)
	 * before each real frame to smooth ~30 fps motion on 60 Hz TV/GamePad displays. */
	static int frameblend = -1;
	if (frameblend < 0) { const char *e = getenv("NATIV_GX2_FRAMEBLEND"); frameblend = e && atoi(e) != 0; if (frameblend) fprintf(stderr, "wiiu present: NATIV_GX2_FRAMEBLEND=1 enabled\n"); }
	static GX2Texture prev_tex;
	static uint32_t prev_w, prev_h;
	static int prev_ok;
	if (frameblend) {
		int same = prev_tex.surface.image && prev_tex.surface.width == t->surface.width && prev_tex.surface.height == t->surface.height
			&& prev_tex.surface.format == t->surface.format && prev_tex.surface.tileMode == t->surface.tileMode && prev_tex.surface.aa == t->surface.aa;
		if (!same) {
			if (prev_tex.surface.image) MEMFreeToDefaultHeap(prev_tex.surface.image);
			memset(&prev_tex, 0, sizeof prev_tex);
			prev_tex.surface.dim = t->surface.dim; prev_tex.surface.width = t->surface.width; prev_tex.surface.height = t->surface.height;
			prev_tex.surface.depth = 1; prev_tex.surface.mipLevels = 1; prev_tex.surface.format = t->surface.format;
			prev_tex.surface.aa = t->surface.aa; prev_tex.surface.use = GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER;
			prev_tex.surface.tileMode = t->surface.tileMode; prev_tex.viewNumMips = 1; prev_tex.viewNumSlices = 1;
			prev_tex.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_1);
			GX2CalcSurfaceSizeAndAlignment(&prev_tex.surface);
			GX2InitTextureRegs(&prev_tex);
			prev_tex.surface.image = gpu_alloc(prev_tex.surface.imageSize, prev_tex.surface.alignment);
			prev_ok = 0;
			fprintf(stderr, "wiiu present: frameblend prev_tex %ux%u (%u B, %s)\n", prev_tex.surface.width, prev_tex.surface.height, prev_tex.surface.imageSize, prev_tex.surface.image ? "ok" : "OOM");
		}
		if (prev_ok && prev_tex.surface.image && prev_w == w && prev_h == h) {
			if (sync) WHBGfxBeginRender();
			else for (int i = 0; i < 10; i++) { uint32_t sc, fc; OSTime lf, lv; GX2GetSwapStatus(&sc, &fc, &lf, &lv); if (sc - fc < inflight) break; GX2WaitForVsync(); }
			WHBGfxBeginRenderTV(); draw_screen_tex(0, WHBGfxGetTVColourBuffer(), &prev_tex, w, h); draw_screen_blend(0, WHBGfxGetTVColourBuffer(), &view, w, h, 0.5f); draw_mark(0, WHBGfxGetTVColourBuffer(), w, h); WHBGfxFinishRenderTV();
			WHBGfxBeginRenderDRC(); draw_screen_tex(1, WHBGfxGetDRCColourBuffer(), &prev_tex, w, h); draw_screen_blend(1, WHBGfxGetDRCColourBuffer(), &view, w, h, 0.5f); draw_mark(1, WHBGfxGetDRCColourBuffer(), w, h); WHBGfxFinishRenderDRC();
			if (sync) WHBGfxFinishRender();
			else { GX2SwapScanBuffers(); GX2Flush(); GX2SetTVEnable(TRUE); GX2SetDRCEnable(TRUE); }
		}
	}
	if (sync) WHBGfxBeginRender();
	else for (int i = 0; i < 10; i++) { uint32_t sc, fc; OSTime lf, lv; GX2GetSwapStatus(&sc, &fc, &lf, &lv); if (sc - fc < inflight) break; GX2WaitForVsync(); }
	WHBGfxBeginRenderTV(); draw_screen_tex(0, WHBGfxGetTVColourBuffer(), &view, w, h); draw_mark(0, WHBGfxGetTVColourBuffer(), w, h); WHBGfxFinishRenderTV();
	WHBGfxBeginRenderDRC(); draw_screen_tex(1, WHBGfxGetDRCColourBuffer(), &view, w, h); draw_mark(1, WHBGfxGetDRCColourBuffer(), w, h); WHBGfxFinishRenderDRC();
	if (sync) WHBGfxFinishRender();
	else { GX2SwapScanBuffers(); GX2Flush(); GX2SetTVEnable(TRUE); GX2SetDRCEnable(TRUE); }   /* (every frame, as WHBGfxFinishRender: once only left both screens black after HOME) */
	if (frameblend && prev_tex.surface.image && prev_tex.surface.imageSize == t->surface.imageSize) {
		GX2Surface src = t->surface;
		GX2CopySurface(&src, 0, 0, &prev_tex.surface, 0, 0);
		GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, prev_tex.surface.image, prev_tex.surface.imageSize);
		prev_w = w; prev_h = h; prev_ok = 1;
	}
}

/* one present (the main thread, its ~60 Hz loop): the latest frame, or the last one again if none came */
void wiiu_present_frame(void) {
	if (!up) return;
	static uint32_t seen;
	static int test = -1; if (test < 0) { const char *e = getenv("NATIV_PRESENT_TEST"); test = e && *e == '1'; }
	const uint32_t seq = __atomic_load_n(&fb_seq, __ATOMIC_ACQUIRE);
	if (test) {
		if (!tex.surface.image && texture_for(256, 144)) {
			static const uint32_t bars[8] = {0xffffffff, 0xffff00ff, 0x00ffffff, 0x00ff00ff, 0xff00ffff, 0xff0000ff, 0x0000ffff, 0x000000ff};
			uint32_t *px = (uint32_t *)tex.surface.image;
			for (uint32_t y = 0; y < 144; y++) for (uint32_t x = 0; x < 256; x++) px[y * tex.surface.pitch + x] = y < 96 ? bars[x / 32] : ((x ^ y) & 8 ? 0x404040ff : 0xc0c0c0ff);
			DCFlushRange(tex.surface.image, tex.surface.imageSize); GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, tex.surface.image, tex.surface.imageSize);
		}
	} else if (seq != seen && fb_base && fb_w && fb_h) {
		seen = seq;
		const uint32_t base = fb_base, w = fb_w, h = fb_h, pitch = fb_pitch ? fb_pitch : fb_w;
		if ((fb_fmt == 0 || (fb_fmt & 0xffff) == 0) && texture_for(w, h)) {   /* (A8B8G8R8; other formats: later) */
			uint8_t *dst = (uint8_t *)tex.surface.image;
			for (uint32_t y = 0; y < h; y++) memcpy(dst + (size_t)y * tex.surface.pitch * 4, G(base + y * pitch * 4), (size_t)w * 4);
			DCFlushRange(tex.surface.image, tex.surface.imageSize); GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, tex.surface.image, tex.surface.imageSize);
		} else { static int said; if (!said++) fprintf(stderr, "wiiu present: framebuffer format %#x not shown yet\n", fb_fmt); }
	}
	WHBGfxBeginRender();
	WHBGfxBeginRenderTV(); draw_screen(0, WHBGfxGetTVColourBuffer()); WHBGfxFinishRenderTV();
	WHBGfxBeginRenderDRC(); draw_screen(1, WHBGfxGetDRCColourBuffer()); WHBGfxFinishRenderDRC();
	WHBGfxFinishRender();
}
