#include <stdio.h>
#include <stdlib.h>
#include "rt_wiiu.h"
#include "vita_subsystems.h"

#ifdef __WIIU__
#include <whb/proc.h>
#include <whb/log.h>
#include <whb/log_console.h>
#endif

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

#ifdef __WIIU__
    WHBProcInit();
    WHBLogConsoleInit();
    WHBLogPrintf("nativ-wiiu: iniciando entorno...");
#endif

    vita_mem_init();
    vita_kernel_init();
    vita_io_init("fs:/vol/external01/wiiu/apps/nativ/app0");
    vita_gfx_init();
    vita_audio_init();
    vita_input_init();

    /* TODO: cargar imagen recompilada (VRIM) y arrancar module_start del juego */

#ifdef __WIIU__
    while (WHBProcIsRunning()) {
        vita_input_poll();
        vita_gfx_begin_frame();
        /* TODO: ejecutar tick/present del juego recompilado */
        vita_gfx_end_frame();
        WHBLogConsoleDraw();
    }
#endif

    vita_input_shutdown();
    vita_audio_shutdown();
    vita_gfx_shutdown();
    vita_io_shutdown();
    vita_kernel_shutdown();
    vita_mem_shutdown();

#ifdef __WIIU__
    WHBLogConsoleFree();
    WHBProcShutdown();
#endif
    return 0;
}
