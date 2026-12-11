/* lock_test.c (2026-12-11): can a channel tell the console it was made for? The converter puts a fingerprint of the player's
 * otp.bin in the program (SHA-256 of "nativ-console-lock-v1" and the 1024 bytes: it can't be turned back into the file); here
 * the console's own OTP is read through Aroma's Mocha (libmocha, LGPL-3.0) and fingerprinted the same way. Built twice: with
 * the real fingerprint (should say MATCH) and with a made-up one (should say NO MATCH). Each run appends what it saw to the
 * card's nativ/lock_test.txt. EXPECT: the fingerprint, 64 hex digits (-DEXPECT="\"...\"") */
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <mocha/mocha.h>
#include <mocha/otp.h>
#include <whb/log.h>
#include <whb/log_console.h>
#include <whb/proc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef EXPECT
#define EXPECT "0000000000000000000000000000000000000000000000000000000000000000"
#endif

/* ---- SHA-256 (FIPS 180-4), small and plain */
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

static void note(const char *line) {
	WHBLogPrint(line);
	FILE *f = fopen("fs:/vol/external01/nativ/lock_test.txt", "a");
	if (f) { fprintf(f, "%s\n", line); fclose(f); }
}

int main(void) {
	WHBProcInit();
	WHBLogConsoleInit();
	char s[256];
	note("console lock test (" EXPECT_NAME ")");
	MochaUtilsStatus st = Mocha_InitLibrary();
	snprintf(s, sizeof s, "1. Mocha: %s (status %d)", st == MOCHA_RESULT_SUCCESS ? "YES, connected" : "NO", (int)st); note(s);
	if (st == MOCHA_RESULT_SUCCESS) {
		static WiiUConsoleOTP otp __attribute__((aligned(64)));
		st = Mocha_ReadOTP(&otp);
		snprintf(s, sizeof s, "2. reading the console's OTP: %s (status %d, %u bytes)", st == MOCHA_RESULT_SUCCESS ? "ok" : "FAILED", (int)st, (unsigned)sizeof otp); note(s);
		if (st == MOCHA_RESULT_SUCCESS) {
			static uint8_t buf[21 + 1024];
			memcpy(buf, "nativ-console-lock-v1", 21); memcpy(buf + 21, &otp, 1024);
			uint8_t d[32]; sha256(buf, sizeof buf, d);
			char hex[65]; for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", d[i]);
			snprintf(s, sizeof s, "   console's fingerprint begins %.16s...", hex); note(s);
			snprintf(s, sizeof s, "3. compared with the channel's: %s", strcmp(hex, EXPECT) ? "NO MATCH -- would refuse: made for another console" : "MATCH -- would play"); note(s);
		}
		Mocha_DeInitLibrary();
	}
	note("HOME: quit");
	while (WHBProcIsRunning()) { WHBLogConsoleDraw(); OSSleepTicks(OSMillisecondsToTicks(16)); }
	WHBLogConsoleFree();
	WHBProcShutdown();
	return 0;
}
