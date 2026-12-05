#include <string.h>
#include "vita_subsystems.h"

#ifdef __WIIU__
#include <coreinit/thread.h>
#include <coreinit/mutex.h>
#endif

int vita_kernel_init(void) {
    /* TODO: inicializar tabla de hilos (OSThread), mutexes (OSMutex) y semáforos (OSSemaphore) */
    return 0;
}

int vita_hle_call(Cpu *c, const char *name) {
    if (!c || !name) return -1;
    /* TODO: despachar imports de SceKernel / SceLibKernel / SceSysmem / SceModulemgr */
    if (!strcmp(name, "sceKernelLoadStartModule")) {
        c->r[0] = 0x40010001u;
        return 0;
    }
    c->r[0] = 0;
    return 0;
}

void vita_kernel_shutdown(void) {
    /* TODO: liberar hilos y primitivas de sincronización */
}
