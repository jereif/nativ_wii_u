/* What gfx_dispatch.c reaches beside the renderers, on the Wii U: the frame captures (gfx_capture.c) and the graphics
 * coverage report (gfx_coverage.c), both off. (The GPU backend is gfx_gx2.c.) */
#include "rt.h"
#include "gfx.h"

void gfxcap_draw(const GfxDraw *d) { (void)d; }
void gfxcap_end_scene(void) {}
void gfxcap_present(uint32_t base, uint32_t width, uint32_t height, uint32_t pitch, uint32_t format) { (void)base; (void)width; (void)height; (void)pitch; (void)format; }
void gfxcap_request(void) {}
void gfxcap_scene(const GfxTarget *t) { (void)t; }
int gfxcov_on(void) { return 0; }
void gfxcov_draw(const GfxDraw *d) { (void)d; }
void gfxcov_present(uint32_t format) { (void)format; }
void gfxcov_scene(const GfxTarget *t) { (void)t; }
void gfxcov_gap(const char *key, const char *value, int partial, const char *note) { (void)key; (void)value; (void)partial; (void)note; }
void gfxcov_state(const char *key, const char *value, const char *note) { (void)key; (void)value; (void)note; }
void waitstats_held(uint64_t t0) { (void)t0; }
void waitstats_lock(uint64_t t0) { (void)t0; }
