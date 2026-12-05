/* The audio device interface display.c's sceAudioOut ports use (window.c's on PC: audio_open / audio_output / audio_close /
 * audio_rest_bytes), on the Wii U's AX (sndcore2): each port two looping voices, left and right, playing ring buffers the
 * port's buffers are written into a little ahead of where the voices play -- the way 3dii-u's audio_wiiu.cpp feeds AX
 * (written anew here). The DSP renders at 48 kHz; a port at another rate plays through the voice's sample-rate converter.
 * Both the TV and the GamePad hear it.
 *
 * The samples arrive as the game left them, 16-bit little-endian (display.c), and AX's LPCM16 is big-endian: each is
 * byte-reversed on its way into the ring. Pacing is display.c's (an output returns once the previous buffer has had its
 * time); the ring only keeps a steady distance from what plays, jumping back to it after an underrun or a pile-up. */
#include <sndcore2/core.h>
#include <sndcore2/device.h>
#include <sndcore2/voice.h>
#include <coreinit/cache.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <coreinit/core.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#define RING 16384u      /* samples per channel (~340 ms at 48 kHz) */
#define CUSHION 2400u    /* the aimed distance from what plays to what is written: ~50 ms at 48 kHz */
#define MAX_DEV 8
typedef struct {
	int used, ch, playing;
	uint32_t freq, write_pos, cushion;
	int16_t *ring[2];
	AXVoice *voice[2];
	uint32_t last_play, resets, said_stuck; uint64_t last_move;   /* (the watch below) */
} Dev;
static Dev devs[MAX_DEV];
static OSMutex m; static int ax_up;

static uint32_t play_pos(Dev *d) { AXVoiceOffsets off; AXGetVoiceOffsets(d->voice[0], &off); return off.currentOffset % RING; }
static void dev_free(Dev *d) {
	for (int c = 0; c < 2; c++) { if (d->voice[c]) AXFreeVoice(d->voice[c]); d->voice[c] = 0; free(d->ring[c]); d->ring[c] = 0; }
	d->used = d->playing = 0;
}

/* AX brought up on the main thread as the title starts (stubs.c's window_run), as Wii U programs do -- brought up from the game's
 * sound thread (core 2, mid start-up) its voices were "running" and never moved on the console: the DSP played nothing, no sound,
 * and the sound threads waited in audio_output (2026-11-30) */
void audio_wiiu_init(void) {
	if (ax_up) return;
	OSInitMutex(&m);
	AXInitParams p; memset(&p, 0, sizeof p);
	p.renderer = AX_INIT_RENDERER_48KHZ; p.pipeline = AX_INIT_PIPELINE_SINGLE;
	AXInitWithParams(&p);
	ax_up = 1;
	fprintf(stderr, "wiiu audio: AX up, %u Hz (core %u)\n", (unsigned)AXGetInputSamplesPerSec(), (unsigned)OSGetCoreId());
}
int audio_open(uint32_t freq, uint32_t channels, uint32_t samples) {
	(void)samples;
	{ static int off = -1; if (off < 0) { const char *e = getenv("NATIV_AUDIO_OFF"); off = e && *e == '1'; } if (off) return 0; }   /* (diagnosis: no device, display.c paces the ports by the clock) */
	if (!ax_up) audio_wiiu_init();
	OSLockMutex(&m);
	int k = 0; while (k < MAX_DEV && devs[k].used) k++;
	if (k == MAX_DEV) { OSUnlockMutex(&m); return 0; }
	Dev *d = &devs[k]; memset(d, 0, sizeof *d);
	d->used = 1; d->ch = channels == 1 ? 1 : 2; d->freq = freq ? freq : 48000;
	{ const char *e = getenv("NATIV_AUDIO_CUSHION_MS"); uint32_t ms = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 80u; if (ms > 150u) ms = 150u; d->cushion = (uint32_t)((uint64_t)ms * d->freq / 1000u); }
	for (int c = 0; c < 2; c++) {
		d->ring[c] = (int16_t *)memalign(64, RING * 2);
		d->voice[c] = d->ring[c] ? AXAcquireVoice(31, NULL, NULL) : NULL;
		if (!d->voice[c]) { fprintf(stderr, "wiiu audio: no voice for a port\n"); dev_free(d); OSUnlockMutex(&m); return 0; }
		memset(d->ring[c], 0, RING * 2); DCFlushRange(d->ring[c], RING * 2);
		AXVoiceBegin(d->voice[c]);
		AXSetVoiceType(d->voice[c], 0);
		AXVoiceVeData ve; memset(&ve, 0, sizeof ve); ve.volume = 0x8000; AXSetVoiceVe(d->voice[c], &ve);
		AXVoiceDeviceMixData mix[6]; memset(mix, 0, sizeof mix);
		mix[c].bus[0].volume = 0x8000;   /* (left voice to the left speaker, right to the right) */
		AXSetVoiceDeviceMix(d->voice[c], AX_DEVICE_TYPE_TV, 0, mix);
		AXSetVoiceDeviceMix(d->voice[c], AX_DEVICE_TYPE_DRC, 0, mix);
		AXVoiceOffsets off; memset(&off, 0, sizeof off);
		off.dataType = AX_VOICE_FORMAT_LPCM16; off.loopingEnabled = AX_VOICE_LOOP_ENABLED;
		off.loopOffset = 0; off.endOffset = RING - 1; off.currentOffset = 0; off.data = d->ring[c];
		AXSetVoiceOffsets(d->voice[c], &off);
		AXSetVoiceSrcType(d->voice[c], AX_VOICE_SRC_TYPE_LINEAR);
		AXSetVoiceSrcRatio(d->voice[c], (float)d->freq / (float)AXGetInputSamplesPerSec());
		AXVoiceEnd(d->voice[c]);
	}
	d->write_pos = d->cushion;
	OSUnlockMutex(&m);
	return k + 1;
}

void audio_output(int dev, const void *buf, uint32_t bytes) {
	if (dev < 1 || dev > MAX_DEV) return;
	OSLockMutex(&m);
	Dev *d = &devs[dev - 1];
	if (!d->used) { OSUnlockMutex(&m); return; }
	const uint32_t n = bytes / (2u * (uint32_t)d->ch);
	if (d->playing) {   /* (a watch, logged only when something is wrong: the voice not moving, the ring reset again and again) */
		const uint32_t pp = play_pos(d); const uint64_t now = OSTicksToMilliseconds(OSGetSystemTime());
		if (pp != d->last_play) { d->last_play = pp; d->last_move = now; if (d->said_stuck) { fprintf(stderr, "wiiu audio: port %d moving again\n", dev); d->said_stuck = 0; } }
		else if (now - d->last_move > 500 && !d->said_stuck) { d->said_stuck = 1; fprintf(stderr, "wiiu audio: port %d voice stuck at %u for %u ms (running %d/%d)\n", dev, pp, (unsigned)(now - d->last_move), AXIsVoiceRunning(d->voice[0]), AXIsVoiceRunning(d->voice[1])); }
	}
	if (d->playing) {   /* a steady distance: after an underrun or a pile-up, back to the cushion, zeroing only the gap */
		const uint32_t pp = play_pos(d);
		const uint32_t dist = (d->write_pos + RING - pp) % RING;
		if (dist < d->cushion / 8 || dist > RING / 2) {
			if (++d->resets <= 20 || d->resets % 100 == 0) fprintf(stderr, "wiiu audio: port %d ring reset #%u (%s, distance %u)\n", dev, d->resets, dist > RING / 2 ? "pile-up" : "underrun", dist);
			for (int c = 0; c < 2; c++) {
				if (pp + d->cushion <= RING) { memset(d->ring[c] + pp, 0, d->cushion * 2); DCFlushRange(d->ring[c] + pp, d->cushion * 2); }
				else { const uint32_t h = RING - pp, t = d->cushion - h; memset(d->ring[c] + pp, 0, h * 2); memset(d->ring[c], 0, t * 2); DCFlushRange(d->ring[c] + pp, h * 2); DCFlushRange(d->ring[c], t * 2); }
			}
			d->write_pos = (pp + d->cushion) % RING;
		}
	}
	const uint8_t *p = (const uint8_t *)buf;
	const uint32_t start = d->write_pos;
	{	/* NATIV_AUDIO_STATS=1: each port's level every ~5 s (is it sound, or silence?) */
		static int on = -1; if (on < 0) { const char *e = getenv("NATIV_AUDIO_STATS"); on = e && *e == '1'; }
		static uint32_t nb[MAX_DEV];
		if (on && nb[dev - 1]++ % 470 == 0) {
			double sum = 0; for (uint32_t i = 0; i < n * (uint32_t)d->ch; i++) { const int16_t v = (int16_t)(p[2 * i] | p[2 * i + 1] << 8); sum += (double)v * v; }
			fprintf(stderr, "wiiu audio: port %d buffer %u rms %.1f (playing %d)\n", dev, nb[dev - 1], n ? sqrt(sum / (n * (uint32_t)d->ch)) : 0.0, d->playing);
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		const int16_t l = (int16_t)(p[0] | p[1] << 8), r = d->ch == 2 ? (int16_t)(p[2] | p[3] << 8) : l;   /* (little-endian in) */
		p += 2u * (uint32_t)d->ch;
		d->ring[0][d->write_pos] = l; d->ring[1][d->write_pos] = r;
		d->write_pos = (d->write_pos + 1) % RING;
	}
	for (int c = 0; c < 2; c++) {   /* the span written, which may wrap */
		if (start + n <= RING) DCFlushRange(d->ring[c] + start, n * 2);
		else { DCFlushRange(d->ring[c] + start, (RING - start) * 2); DCFlushRange(d->ring[c], (start + n - RING) * 2); }
	}
	if (!d->playing && d->write_pos >= 2 * d->cushion) {
		for (int c = 0; c < 2; c++) { AXVoiceBegin(d->voice[c]); AXSetVoiceState(d->voice[c], AX_VOICE_STATE_PLAYING); AXVoiceEnd(d->voice[c]); }
		d->playing = 1; d->last_play = play_pos(d); d->last_move = OSTicksToMilliseconds(OSGetSystemTime());
		fprintf(stderr, "wiiu audio: port %d playing (%u Hz, %d channels)\n", dev, d->freq, d->ch);
	}
	/* pacing, as window.c's on PC: the call returns once no more than the cushion and this buffer wait ahead of what plays --
	 * the Vita's output blocks the same way, and a game's sound thread (and the timing its cutscenes take from the buffers
	 * it has handed over) runs at the speed the samples play. Returned at once, God of War's ran ~15x real time and the
	 * ring dropped most of what it wrote. The sleep gives the guest thread's run slot up (RECOMP_SCHED) */
	extern int sched_block_begin(void); extern void sched_block_end(void);
	int b = 0;
	/* the voice must move while this waits: on the console it sometimes never did (2026-11-30: the game's sound thread and Bink's sat
	 * in here for good -- no sound, and the intro video, which keeps time by its sound, stopped on a black screen). Still for 250 ms:
	 * the voices told to play again; for 1 s: the wait given up and the port started over at its next buffer, rather than the game hung */
	uint32_t wp = play_pos(d); uint64_t wsince = OSTicksToMilliseconds(OSGetSystemTime()); int kicked = 0;
	while (d->used && d->playing && (d->write_pos + RING - play_pos(d)) % RING > d->cushion + n) {
		OSUnlockMutex(&m);
		if (!b) b = sched_block_begin() ? 1 : -1;
		OSSleepTicks(OSMillisecondsToTicks(1));
		OSLockMutex(&m);
		if (!d->used || !d->playing) break;
		const uint32_t pp = play_pos(d); const uint64_t now = OSTicksToMilliseconds(OSGetSystemTime());
		if (pp != wp) { wp = pp; wsince = now; continue; }
		if (now - wsince > 250 && !kicked) {
			kicked = 1;
			static int said; if (said++ < 20) fprintf(stderr, "wiiu audio: port %d voice still at %u for %u ms (running %d/%d): told to play again\n", dev, pp, (unsigned)(now - wsince), AXIsVoiceRunning(d->voice[0]), AXIsVoiceRunning(d->voice[1]));
			for (int c = 0; c < 2; c++) { AXVoiceBegin(d->voice[c]); AXSetVoiceState(d->voice[c], AX_VOICE_STATE_PLAYING); AXVoiceEnd(d->voice[c]); }
		}
		if (now - wsince > 1000) {
			static int said2; if (said2++ < 20) fprintf(stderr, "wiiu audio: port %d voice still after 1 s (running %d/%d): the wait given up, the port started over\n", dev, AXIsVoiceRunning(d->voice[0]), AXIsVoiceRunning(d->voice[1]));
			for (int c = 0; c < 2; c++) { AXVoiceBegin(d->voice[c]); AXSetVoiceState(d->voice[c], AX_VOICE_STATE_STOPPED); AXVoiceEnd(d->voice[c]); }
			d->playing = 0; d->write_pos = d->cushion;
			for (int c = 0; c < 2; c++) {   /* (the voices back to the ring's start, as audio_open left them) */
				AXVoiceOffsets off; memset(&off, 0, sizeof off);
				off.dataType = AX_VOICE_FORMAT_LPCM16; off.loopingEnabled = AX_VOICE_LOOP_ENABLED;
				off.loopOffset = 0; off.endOffset = RING - 1; off.currentOffset = 0; off.data = d->ring[c];
				AXVoiceBegin(d->voice[c]); AXSetVoiceOffsets(d->voice[c], &off); AXVoiceEnd(d->voice[c]);
				memset(d->ring[c], 0, RING * 2); DCFlushRange(d->ring[c], RING * 2);   /* (silence: the old ring played again was a ~1 s loop of music) */
			}
			break;
		}
	}
	OSUnlockMutex(&m);
	if (b > 0) sched_block_end();
}

void audio_close(int dev) {
	if (dev < 1 || dev > MAX_DEV) return;
	OSLockMutex(&m); if (devs[dev - 1].used) dev_free(&devs[dev - 1]); OSUnlockMutex(&m);
}

int audio_rest_bytes(int dev) {   /* the samples written and not played yet, in the guest's bytes */
	if (dev < 1 || dev > MAX_DEV) return 0;
	OSLockMutex(&m);
	Dev *d = &devs[dev - 1]; int r = 0;
	if (d->used) r = (int)(((d->playing ? (d->write_pos + RING - play_pos(d)) % RING : d->write_pos)) * 2u * (uint32_t)d->ch);
	OSUnlockMutex(&m);
	return r;
}
