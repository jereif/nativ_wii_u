#include "vita_subsystems.h"

#ifdef __WIIU__
#include <sndcore2/core.h>
#endif

int vita_audio_init(void) {
#ifdef __WIIU__
    AXInit();
#endif
    /* TODO: configurar voces AX para salida PCM de sceAudioOutOutput / NGS */
    return 0;
}

void vita_audio_shutdown(void) {
#ifdef __WIIU__
    AXQuit();
#endif
}
