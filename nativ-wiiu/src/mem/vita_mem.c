#include <stdlib.h>
#include <string.h>
#include "rt_wiiu.h"

#define MAX_SEGMENTS 64

typedef struct {
    uint32_t vaddr;
    uint32_t size;
    uint8_t *host_ptr;
    int      owned;
} VitaSegment;

static VitaSegment g_segments[MAX_SEGMENTS];
static int g_nsegments = 0;

void vita_mem_init(void) {
    memset(g_segments, 0, sizeof(g_segments));
    g_nsegments = 0;
}

int vita_mem_map_segment(uint32_t vaddr, uint32_t size, void *host_ptr) {
    if (g_nsegments >= MAX_SEGMENTS || size == 0) return -1;
    uint8_t *ptr = (uint8_t *)host_ptr;
    int owned = 0;
    if (!ptr) {
        /* TODO en Wii U: usar MEMAllocFromDefaultHeapEx(..., 0x1000) para alineación */
        ptr = (uint8_t *)calloc(1, size);
        if (!ptr) return -1;
        owned = 1;
    }
    g_segments[g_nsegments].vaddr = vaddr;
    g_segments[g_nsegments].size = size;
    g_segments[g_nsegments].host_ptr = ptr;
    g_segments[g_nsegments].owned = owned;
    g_nsegments++;
    return 0;
}

void *vita_mem_translate(uint32_t vaddr) {
    for (int i = 0; i < g_nsegments; i++) {
        uint32_t base = g_segments[i].vaddr;
        uint32_t end  = base + g_segments[i].size;
        if (vaddr >= base && vaddr < end) {
            return g_segments[i].host_ptr + (vaddr - base);
        }
    }
    /* TODO: registrar acceso fuera de rango para depuración */
    return NULL;
}

void vita_mem_shutdown(void) {
    for (int i = 0; i < g_nsegments; i++) {
        if (g_segments[i].owned && g_segments[i].host_ptr) {
            free(g_segments[i].host_ptr);
        }
    }
    g_nsegments = 0;
}
