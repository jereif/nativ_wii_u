/*
 * Persona 4 Golden (PCSE00120): its hooks, built into this game alone. packs/PCSE00120/pack.toml's IHOOKS places them.
 */
#include "hooks.h"

/* fn_8104eb6c, after vldr s0, [sp, #0x98] (0x8104f400): an angle that is NaN or enormous before it is compared and wrapped
 * becomes 0, in the register and in its stack slot. Added while chasing the black screen after New Game; it was first a
 * line edited by hand into the generated code, which a recompile lost */
void recomp_ihook_p4g_angle_guard(Cpu *c, int reg) {
	(void)reg;
	float v = c->vfp.f[VS(0)];
	if (v > -1e6f && v < 1e6f) return;
	static int said;
	if (said++ < 5) printf("p4g: fn_8104eb6c bad angle 0x%08x\n", c->vfp.s[VS(0)]);
	c->vfp.f[VS(0)] = 0.0f;
	WR32(c->r[13] + 0x98, 0);
}
