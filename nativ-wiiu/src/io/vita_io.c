#include <stdio.h>
#include "vita_subsystems.h"

static char g_app0_root[256] = "app0";

int vita_io_init(const char *app0_root) {
    if (app0_root) {
        snprintf(g_app0_root, sizeof(g_app0_root), "%s", app0_root);
    }
    /* TODO: montar SD/USB con WHBMountSdCard / devoptab y mapear rutas app0:/ y savedata0:/ */
    return 0;
}

void vita_io_shutdown(void) {
}
