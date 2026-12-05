#ifndef VITA_SUBSYSTEMS_H
#define VITA_SUBSYSTEMS_H

#include <stdint.h>
#include "rt_wiiu.h"

/* Kernel / hilos / sincronización (coreinit) */
int  vita_kernel_init(void);
void vita_kernel_shutdown(void);
int  vita_hle_call(Cpu *c, const char *name);

/* Sistema de archivos (SD/USB) */
int  vita_io_init(const char *app0_root);
void vita_io_shutdown(void);

/* Gráficos (libgxm -> GX2) */
int  vita_gfx_init(void);
void vita_gfx_begin_frame(void);
void vita_gfx_end_frame(void);
void vita_gfx_shutdown(void);

/* Audio (sceAudioOut / NGS -> sndcore2) */
int  vita_audio_init(void);
void vita_audio_shutdown(void);

/* Entrada (SceCtrl / SceTouch -> VPAD) */
int  vita_input_init(void);
void vita_input_poll(void);
void vita_input_shutdown(void);

#endif /* VITA_SUBSYSTEMS_H */
