/* Wii U identity/no-op stubs for PC-only hook helpers referenced by PCSA00029/hooks.c and pack.toml IHOOKS. */
#ifdef __WIIU__
#include "rt.h"

double aspect_widen(void) { return 1.0; }
double fov_scale(double fov) { return fov; }
void widen_aspect_reg(Cpu *c, int reg) { (void)c; (void)reg; }
void recomp_ihook_frame_dt(Cpu *c, int reg) { (void)c; (void)reg; }
void recomp_ihook_frames30(Cpu *c, int reg) { (void)c; (void)reg; }
int window_last_touch_key(int port) { (void)port; return 0; }
void window_tilt_tick(int kind) { (void)kind; }
int window_raw_look(void) { return 0; }
int window_mouse_delta(float *dx, float *dy) { if (dx) *dx = 0; if (dy) *dy = 0; return 0; }
int window_mouse_invert(void) { return 0; }
float window_mouse_sens(void) { return 1.0f; }
#endif
