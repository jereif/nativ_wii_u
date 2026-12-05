#include "vita_subsystems.h"

#ifdef __WIIU__
#include <whb/gfx.h>
#include <gx2/clear.h>
#endif

int vita_gfx_init(void) {
#ifdef __WIIU__
    WHBGfxInit();
#endif
    /* TODO: inicializar tabla de render targets, shaders USSE -> Latte y estado GX2 */
    return 0;
}

void vita_gfx_begin_frame(void) {
#ifdef __WIIU__
    WHBGfxBeginRender();
    WHBGfxBeginRenderTV();
    WHBGfxClearColor(0.05f, 0.05f, 0.10f, 1.0f);
    WHBGfxFinishRenderTV();

    WHBGfxBeginRenderDRC();
    WHBGfxClearColor(0.05f, 0.05f, 0.10f, 1.0f);
    WHBGfxFinishRenderDRC();
#endif
}

void vita_gfx_end_frame(void) {
#ifdef __WIIU__
    WHBGfxFinishRender();
#endif
}

void vita_gfx_shutdown(void) {
#ifdef __WIIU__
    WHBGfxShutdown();
#endif
}
