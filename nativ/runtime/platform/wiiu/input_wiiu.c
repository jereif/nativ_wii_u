/* The input display.c's sceCtrl / sceTouch reads take (window.c's on PC), from the Wii U GamePad (VPAD):
 *   buttons by place: A (right) circle, B (bottom) cross, X (top) triangle, Y (left) square; L/R the Vita's L/R; + start,
 *   - select; the stick clicks and ZL/ZR are the PS TV pad's L3/R3 and L2/R2 (window_input_pad2), as a PC pad's are;
 *   sticks to the Vita's bytes (0..255, 128 centred, y down);
 *   the GamePad's touch screen is the Vita's front panel (1920x1088), one finger.
 * The pad is read when the game reads (at most once a millisecond: several reads in a row see one sample). Motion (the
 * GamePad's gyro to motion.c) and the Pro Controller (KPAD) come later; until then the game sees a console lying still. */
#include <vpad/input.h>
#include <coreinit/mutex.h>
#include <coreinit/time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
uint64_t plat_now_us(void);

enum { SELECT = 0x1, L3 = 0x2, R3 = 0x4, START = 0x8, UP = 0x10, RIGHT = 0x20, DOWN = 0x40, LEFT = 0x80, LTRIG = 0x100, RTRIG = 0x200,
       L1 = 0x400, R1 = 0x800, TRIANGLE = 0x1000, CIRCLE = 0x2000, CROSS = 0x4000, SQUARE = 0x8000, PAD_L2 = 0x10000, PAD_R2 = 0x20000 };

static OSMutex m; static int inited;
volatile uint32_t wiiu_vpad_hold;   /* the GamePad's buttons held, raw (VPAD_BUTTON_*): updated as the game reads the pad */
static uint32_t buttons; static uint8_t sticks[4] = {128, 128, 128, 128};
static int touch_down, touch_x, touch_y;
/* the rear panel (window.c's cursor, the Wii U's way): ZL held, the right stick moves a cursor over the rear panel and ZR
 * touches it there -- ZL, the right stick and ZR then reach the game as nothing (the left stick and B still do). present_wiiu.c draws the cursor */
enum { REAR_Y0 = 108, REAR_Y1 = 889 };
static int rear_mode, rear_down; static float rear_x = 960.0f, rear_y = (REAR_Y0 + REAR_Y1) / 2.0f;
int wiiu_rear_cursor(int *x, int *y, int *down) { *x = (int)rear_x; *y = (int)rear_y; *down = rear_down; return rear_mode; }
static OSTime last_read;

static uint8_t axis(float v, int flip) { if (flip) v = -v; int b = (int)(128.0f + v * 127.0f); return (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b); }
static void poll(void) {
	if (!inited) { OSInitMutex(&m); VPADInit(); inited = 1; }
	OSLockMutex(&m);
	const OSTime now = OSGetSystemTime();
	if (last_read && now - last_read < (OSTime)OSMillisecondsToTicks(1)) { OSUnlockMutex(&m); return; }
	last_read = now;
	VPADStatus st; VPADReadError err = VPAD_READ_SUCCESS;
	if (VPADRead(VPAD_CHAN_0, &st, 1, &err) == 1 && err == VPAD_READ_SUCCESS) {
		const uint32_t h = st.hold; uint32_t b = 0;
		wiiu_vpad_hold = h;   /* (gfx_gx2.c's debug keys: the pad as it is, buttons by VPAD's bits) */
		if (h & VPAD_BUTTON_A) b |= CIRCLE;    if (h & VPAD_BUTTON_B) b |= CROSS;
		if (h & VPAD_BUTTON_X) b |= TRIANGLE;  if (h & VPAD_BUTTON_Y) b |= SQUARE;
		if (h & VPAD_BUTTON_UP) b |= UP;       if (h & VPAD_BUTTON_DOWN) b |= DOWN;
		if (h & VPAD_BUTTON_LEFT) b |= LEFT;   if (h & VPAD_BUTTON_RIGHT) b |= RIGHT;
		if (h & VPAD_BUTTON_L) b |= LTRIG;     if (h & VPAD_BUTTON_R) b |= RTRIG;
		if (h & VPAD_BUTTON_ZL) b |= PAD_L2;   if (h & VPAD_BUTTON_ZR) b |= PAD_R2;
		if (h & VPAD_BUTTON_PLUS) b |= START;  if (h & VPAD_BUTTON_MINUS) b |= SELECT;
		if (h & VPAD_BUTTON_STICK_L) b |= L3;  if (h & VPAD_BUTTON_STICK_R) b |= R3;
		buttons = b;
		/* (2026-12-04) a stick near its gate reaches the game at full tilt, as a PC pad's does (32767: 255) and the Vita's own:
		 * the GamePad's sticks may stop short of 1.0 (0.9 reaches the game as 242). Suspected, not yet confirmed: God of
		 * War II's climb down a wall wanting the stick right down (the log line below says how far the pad goes). Past 85 % of the way the deflection is made whole, its direction kept */
		VPADVec2D lv = st.leftStick, rv = st.rightStick;
		for (int k = 0; k < 2; k++) {
			VPADVec2D *v = k ? &rv : &lv; const float mg = sqrtf(v->x * v->x + v->y * v->y);
			if (mg > 0.85f && mg < 1.0f) { v->x /= mg; v->y /= mg; }
		}
		sticks[0] = axis(lv.x, 0);  sticks[1] = axis(lv.y, 1);
		sticks[2] = axis(rv.x, 0); sticks[3] = axis(rv.y, 1);
		{	/* (the network log) once a second while the left stick is pushed: how far, raw and as the game gets it */
			static OSTime lr; static float peak; const float mg = sqrtf(st.leftStick.x * st.leftStick.x + st.leftStick.y * st.leftStick.y);
			if (mg > peak) peak = mg;
			if (peak > 0.3f && now - lr > (OSTime)OSMillisecondsToTicks(1000)) {
				lr = now;
				fprintf(stderr, "input: left stick %.3f,%.3f (peak %.3f this second) -> %u,%u\n", st.leftStick.x, st.leftStick.y, peak, sticks[0], sticks[1]);
				peak = 0;
			}
		}
		{	static OSTime lt; const float dt = lt ? (float)OSTicksToMicroseconds(now - lt) / 1e6f : 0.0f; lt = now;
			if (h & VPAD_BUTTON_ZL) {
				const float sx = st.rightStick.x, sy = st.rightStick.y, k = dt > 0.1f ? 0.1f : dt;   /* (the right stick: the left one still moves Kratos) */
				if (sx > 0.12f || sx < -0.12f) rear_x += sx * 1500.0f * k;
				if (sy > 0.12f || sy < -0.12f) rear_y -= sy * 900.0f * k;
				if (rear_x < 0) rear_x = 0; if (rear_x > 1919) rear_x = 1919;
				if (rear_y < REAR_Y0) rear_y = REAR_Y0; if (rear_y > REAR_Y1) rear_y = REAR_Y1;
				rear_mode = 1; rear_down = (h & VPAD_BUTTON_ZR) != 0;   /* (ZL+ZR touches; B stays the game's cross) */
				buttons &= ~(PAD_L2 | PAD_R2); sticks[2] = sticks[3] = 128;
			} else rear_mode = rear_down = 0;
		}
		VPADTouchData tp;
		VPADGetTPCalibratedPoint(VPAD_CHAN_0, &tp, &st.tpNormal);   /* (1280x720, not the screen's 854x480: read as 854x480 every touch landed 1.5x right and down, 2026-12-10; VPADGetTPCalibratedPointEx kept the title from starting at all) */
		/* a touch lasts at least 100 ms, and a sample of it with an invalid position keeps the last one: a tap on the GamePad
		 * gave the game one frame down (its first and last samples invalid), and Angry Birds Trilogy's buttons never saw a
		 * press (2026-12-10) */
		{	static OSTime began;
			if (st.tpNormal.touched) {
				if (!touch_down) began = now;
				if (!st.tpNormal.validity) { touch_x = (int)tp.x * 1920 / 1280; touch_y = (int)tp.y * 1088 / 720; if (touch_x > 1919) touch_x = 1919; if (touch_y > 1087) touch_y = 1087; touch_down = 1; }
			} else if (touch_down && now - began >= (OSTime)OSMillisecondsToTicks(100)) touch_down = 0;
		}
		static int off = -1, logn = -1; if (off < 0) { const char *e = getenv("NATIV_INPUT_OFF"); off = e && *e == '1'; e = getenv("NATIV_INPUT_LOG"); logn = e && *e == '1' ? 200 : 0; }
		static uint32_t lb = ~0u; static uint8_t ls[4]; static int lt = -1;   /* (NATIV_INPUT_LOG=1: each change of the pad's state, the first 200) */
		if (logn > 0 && (b != lb || memcmp(ls, sticks, 4) || touch_down != lt)) {
			logn--; fprintf(stderr, "input: buttons %#x sticks %u %u %u %u touch %d (%d,%d)\n", b, sticks[0], sticks[1], sticks[2], sticks[3], touch_down, touch_x, touch_y);
			lb = b; memcpy(ls, sticks, 4); lt = touch_down;
		}
		if (off) { buttons = 0; memset(sticks, 128, 4); touch_down = 0; }   /* (NATIV_INPUT_OFF=1, diagnosis: the game sees an idle pad) */
		{	/* (diagnosis) NATIV_INPUT_AUTO=<seconds>:<buttons hex>[,...]: those Vita buttons held for 0.3 s from that many seconds after
			 * start -- to get past a menu in an emulator nobody sees (cross 0x4000, start 0x8) */
			static int n = -1; static uint32_t at[8], bt[8]; static uint64_t t0;
			if (n < 0) { n = 0; t0 = plat_now_us(); const char *e = getenv("NATIV_INPUT_AUTO"); while (e && *e && n < 8) { char *x; at[n] = (uint32_t)strtoul(e, &x, 10); bt[n] = *x == ':' ? (uint32_t)strtoul(x + 1, &x, 16) : 0x4000u; n++; e = *x ? x + 1 : x; } }
			const uint64_t ms = (plat_now_us() - t0) / 1000u;
			for (int k = 0; k < n; k++) if (ms >= (uint64_t)at[k] * 1000u && ms < (uint64_t)at[k] * 1000u + 300u) buttons |= bt[k];
		}
	}
	OSUnlockMutex(&m);
}

/* the handheld's buttons and sticks (display.c: every sceCtrl read but a PS TV pad's) */
void window_input(uint32_t *b, uint8_t s[4]) {
	poll();
	OSLockMutex(&m);
	*b = buttons & ~(L3 | R3 | PAD_L2 | PAD_R2);
	memcpy(s, sticks, 4);
	OSUnlockMutex(&m);
}
/* a PS TV's pad (its "2" reads of port 1, or RECOMP_CTRL2_L1R1): L/R are its L1/R1, ZL/ZR its L2/R2, the stick clicks there */
void window_input_pad2(uint32_t *b, uint8_t s[4]) {
	poll();
	OSLockMutex(&m);
	const uint32_t v = buttons;
	*b = (v & ~(LTRIG | RTRIG | L3 | R3 | PAD_L2 | PAD_R2)) | (v & LTRIG ? L1 : 0) | (v & RTRIG ? R1 : 0)
	   | (v & PAD_L2 ? LTRIG : 0) | (v & PAD_R2 ? RTRIG : 0) | (v & (L3 | R3));
	memcpy(s, sticks, 4);
	OSUnlockMutex(&m);
}
/* the panel's fingers (port 0 the front, the GamePad's screen; 1 the rear: ZL's cursor), keys as window.c's (20+: a touch screen) */
int window_touch_contacts(int port, int *keys, int *xs, int *ys, int max) {
	poll();
	if (port > 1 || max < 1) return 0;
	OSLockMutex(&m);
	int n = 0;
	if (port == 1) { if (rear_down) { keys[0] = 21; xs[0] = (int)rear_x; ys[0] = (int)rear_y; n = 1; } }
	else if (touch_down) { keys[0] = 20; xs[0] = touch_x; ys[0] = touch_y; n = 1; }
	OSUnlockMutex(&m);
	return n;
}
int window_active(void) { return 1; }               /* (a display: the presents pace on vblank, display.c) */
int window_gamepad_connected(void) { return 0; }    /* (no PS TV layout card yet: the game plays as a handheld, touch on the GamePad) */
