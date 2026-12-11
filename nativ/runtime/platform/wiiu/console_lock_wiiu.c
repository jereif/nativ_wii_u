/* console_lock_wiiu.c (2026-12-11): a converted game plays only on the console it was made for. The converter
 * (nativ-wiiu/tools/convert.py) builds the RPX with NATIV_CONSOLE_LOCK, the fingerprint of the player's otp.bin: SHA-256 of
 * "nativ-console-lock-v2" and the OTP's banks 0-4 and 6 (128 bytes each: 5 and 7 hold settings that dumping tools save
 * differently, so they're left out). Here the console's own OTP is read through Aroma's Mocha (libmocha, LGPL-3.0, in
 * nativ-wiiu/third_party) and fingerprinted the same way; no match, or no Mocha, and the game doesn't start: a message
 * until HOME. Only the fingerprint is in the program -- the OTP can't be recovered from it. Builds without the lock (any
 * other build) never call this. */
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <mocha/mocha.h>
#include <mocha/otp.h>
#include <whb/log.h>
#include <whb/log_console.h>
#include <whb/proc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha256_block(uint32_t h[8], const uint8_t *p) {
	uint32_t w[64];
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = k + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
		uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}
static void sha256(const uint8_t *data, size_t n, uint8_t out[32]) {
	uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
	size_t i = 0;
	for (; i + 64 <= n; i += 64) sha256_block(h, data + i);
	uint8_t last[128] = {0}; size_t r = n - i;
	memcpy(last, data + i, r); last[r] = 0x80;
	size_t blocks = r + 9 > 64 ? 2 : 1; uint64_t bits = (uint64_t)n * 8;
	for (int j = 0; j < 8; j++) last[blocks * 64 - 1 - j] = (uint8_t)(bits >> (8 * j));
	for (size_t j = 0; j < blocks; j++) sha256_block(h, last + j * 64);
	for (int j = 0; j < 8; j++) { out[j * 4] = h[j] >> 24; out[j * 4 + 1] = h[j] >> 16; out[j * 4 + 2] = h[j] >> 8; out[j * 4 + 3] = h[j]; }
}

#define TAG "nativ-console-lock-v2"
static const int BANKS[6] = {0, 1, 2, 3, 4, 6};

/* the fingerprint of a 1024-byte OTP, as 64 hex digits (convert.py's console_fingerprint does the same) */
static void fingerprint(const uint8_t *otp, char hex[65]) {
	static uint8_t buf[sizeof TAG - 1 + 6 * 128];
	memcpy(buf, TAG, sizeof TAG - 1);
	for (int i = 0; i < 6; i++) memcpy(buf + sizeof TAG - 1 + i * 128, otp + BANKS[i] * 128, 128);
	uint8_t d[32]; sha256(buf, sizeof buf, d);
	for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", d[i]);
}

/* the refusal: the reason on both screens until HOME, then the process ends (main never runs the game) */
static void refuse(const char *es, const char *en) {
	WHBLogConsoleInit();
	WHBLogPrint("Nativ");
	WHBLogPrint("");
	WHBLogPrint(es);
	WHBLogPrint(en);
	WHBLogPrint("");
	WHBLogPrint("HOME: salir / quit");
	while (WHBProcIsRunning()) { WHBLogConsoleDraw(); OSSleepTicks(OSMillisecondsToTicks(16)); }
	WHBLogConsoleFree();
	WHBProcShutdown();
	exit(0);
}

void plat_wiiu_console_lock(const char *expect) {
	MochaUtilsStatus st = Mocha_InitLibrary();
	fprintf(stderr, "wiiu: console lock: Mocha %d\n", (int)st);
	if (st != MOCHA_RESULT_SUCCESS)
		refuse("Este canal necesita Aroma con Mocha para comprobar la consola.", "This channel needs Aroma with Mocha to check the console.");
	static WiiUConsoleOTP otp __attribute__((aligned(64)));
	st = Mocha_ReadOTP(&otp);
	Mocha_DeInitLibrary();
	if (st != MOCHA_RESULT_SUCCESS) {
		fprintf(stderr, "wiiu: console lock: reading the OTP failed (%d)\n", (int)st);
		refuse("No se pudo leer la identidad de la consola.", "The console's identity couldn't be read.");
	}
	char hex[65]; fingerprint((const uint8_t *)&otp, hex);
	memset(&otp, 0, sizeof otp);
	if (strcmp(hex, expect)) {
		fprintf(stderr, "wiiu: console lock: another console\n");
		refuse("Este canal fue hecho para otra consola.", "This channel was made for another console.");
	}
	fprintf(stderr, "wiiu: console lock: this console\n");
}
