/* The renderer interface gxm_sony.c and gpu.c draw through (gfx_dispatch.c's on PC), with nothing behind it yet: scenes
 * and draws are taken and dropped, CPU transfers fall to gxm_sony.c's own copies (the transfer calls answer "not done
 * here"), visibility results are written as the software path writes them. libgxm runs and the game goes on; the picture
 * waits for the software renderer (gfx_soft.c) and then the GX2 backend, which take this file's place. */
#include "rt.h"
#include "gfx.h"
#include <string.h>

void gfx_begin_scene(const GfxTarget *t) { (void)t; }
void gfx_draw(const GfxDraw *d) { (void)d; }
void gfx_end_scene(void) {}
void gfx_frame_queued(void) {}
void gfx_sync_to_guest(void) {}
void gfx_guest_reading(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void gfx_guest_writing(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void gfx_guest_written(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void gfx_vis_write(uint32_t addr, uint32_t count) { WR32(addr, count); }
void gfx_vis_settle(void) {}
int gfx_kick_defer(const uint32_t *addr, const uint32_t *val, int n) { (void)addr; (void)val; (void)n; return 0; }   /* (0: gpu.c writes the counts itself) */
void (*gfx_kick_done_hook)(void);
int gfx_transfer_fill(uint32_t base, uint32_t w, uint32_t h, uint32_t stride, uint32_t color, uint32_t bytes) { (void)base; (void)w; (void)h; (void)stride; (void)color; (void)bytes; return 0; }
int gfx_transfer_downscale(uint32_t src, uint32_t sw, uint32_t sh, uint32_t sstride, uint32_t dst, uint32_t dstride) { (void)src; (void)sw; (void)sh; (void)sstride; (void)dst; (void)dstride; return 0; }
void gfx_texture_level(const GfxTexture *t, int level, GfxTexture *out) { (void)level; *out = *t; }   /* (no mip chains without a renderer) */
/* the graphics coverage report (debug/gfx_coverage.c): off */
int gfxcov_on(void) { return 0; }
void gfxcov_gap(const char *key, const char *value, int partial, const char *note) { (void)key; (void)value; (void)partial; (void)note; }
void gfxcov_state(const char *key, const char *value, const char *note) { (void)key; (void)value; (void)note; }
