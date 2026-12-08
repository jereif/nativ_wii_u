/*
 * Runtime for statically recompiled ARMv7 (Thumb-2, VFP, NEON) code: recompiler/recomp.py
 * turns each guest function into a C function over a Cpu (the guest register file and flags);
 * guest memory is one 4 GiB arena (guest address a lives at mem + a), so the recompiled code keeps
 * the original's 32-bit pointers inside a 64-bit host process.
 */
#ifndef RECOMP_RT_H
#define RECOMP_RT_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <setjmp.h>
#if defined(__WIIU__) && !defined(_longjmp)   /* (newlib has only setjmp/longjmp; recomp.py emits the underscore forms) */
#define _setjmp setjmp
#define _longjmp longjmp
#endif
/* the Vita's VFP multiply-accumulates (vmla/vmls/vnmla) round the product before adding; a C
 * compiler may fuse "d + a * b" into one fused multiply-add (one rounding: different last bits,
 * found by the in-place checker), so contraction is off for all recompiled code */
#pragma STDC FP_CONTRACT OFF

/* The host's byte order and word size. Guest memory stays little-endian, as on the Vita, on every host: a big-endian
 * host (the Wii U's PowerPC) byte-reverses each guest load and store (LE16/LE32/LE64 below; on PowerPC the compiler
 * makes them single lhbrx/lwbrx/sthbrx/stwbrx instructions), and on a little-endian host they are nothing, so the PC
 * build is unchanged. A 32-bit host (the Wii U again) has no __int128 and no 64-bit atomics (devkitPPC ships no
 * libatomic): RECOMP_HOST_64 picks the code that avoids them. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define RECOMP_HOST_BE 1
#define LE16(x) __builtin_bswap16((uint16_t)(x))
#define LE32(x) __builtin_bswap32((uint32_t)(x))
#define LE64(x) __builtin_bswap64((uint64_t)(x))
#else
#define RECOMP_HOST_BE 0
#define LE16(x) ((uint16_t)(x))
#define LE32(x) ((uint32_t)(x))
#define LE64(x) ((uint64_t)(x))
#endif
#if defined(__WIIU__) && !defined(RECOMP_NO_TLS)
#define RECOMP_NO_TLS 1   /* (the Wii U: see recomp_thread_vars below) */
#endif
#if UINTPTR_MAX > 0xffffffffu
#define RECOMP_HOST_64 1
#else
#define RECOMP_HOST_64 0
#endif
/* The VFP register file's single-precision view: s[2n] is the low half of d[n] on the Vita. In the union below that holds
 * on a little-endian host; on a big-endian one the low half of d[n] is s[2n + 1], so a single register's index is
 * flipped in its pair (VS). recomp.py writes every s/f index of the generated code through it (vs_index), and the
 * runtime's and packs' own register reads and writes use it too */
#define VS(i) (RECOMP_HOST_BE ? ((i) ^ 1) : (i))

/* the VFP/NEON register file: s0-s63 (f: the same words as floats) over d0-d31 (fd: as doubles) */
typedef union { uint32_t s[64]; uint64_t d[32]; float f[64]; double fd[32]; } VfpRegs;
typedef struct Cpu {
	uint32_t r[16];
	uint32_t n, z, c, v;          /* APSR flags, 0 or 1 */
	uint32_t q;                   /* sticky saturation */
	uint32_t ge;                  /* the APSR's GE bits (3..0): set by the ARMv6 parallel adds and subtracts, read by sel. (It
	                               * also keeps the VFP bank 8-aligned at a fixed offset; difftest and insnsweep mirror this layout) */
	VfpRegs vfp;
	uint32_t fpscr;               /* N Z C V in bits 31..28 */
	uint32_t stop;                /* set by the runtime to unwind (unimplemented, fault) */
	uint32_t prof_fn;             /* (-DRECOMP_FPROF) the guest function running now, innermost: ENTER sets it, its scope's end restores it */
} Cpu;

typedef void (*GuestFn)(Cpu *);
/* a guest setjmp (recomp.py emits _setjmp(recomp_setjmp_begin(c)->host) at each call to the import): the
 * guest's buffer, the registers a longjmp to it gives back (r4-r11, sp, lr; d8-d15; fpscr) and the host
 * frame to return to (main.c's recomp_longjmp) */
typedef struct RecompJmp { uint32_t guest, r[16], fpscr; uint64_t d[8]; jmp_buf host; } RecompJmp;
extern RecompJmp *recomp_setjmp_begin(Cpu *c);
/* the guest arena's base. Set once before any guest code runs and never again, so generated code (RECOMP_GENERATED) sees it
 * const: the compiler keeps it in a register through a function, where a plain global was loaded again before every
 * guest memory access (a game's own stores might have changed it, as far as the compiler knew: one load in five of
 * Uncharted's hot code, 2026-11-17). The runtime, which sets it, sees the plain variable. */
#ifdef RECOMP_GENERATED
extern uint8_t *const recomp_mem;
#else
extern uint8_t *recomp_mem;
#endif
/* provided by the host: a call to a guest address that isn't recompiled code (an import) */
extern void recomp_call_external(Cpu *c, uint32_t addr);
extern uint64_t guest_time_us(void);
extern void recomp_unimplemented(Cpu *c, uint32_t addr);
extern void recomp_missed_jump(Cpu *c, uint32_t addr, int thumb);   /* a computed jump to code the analysis never saw: recorded for the next build */
extern GuestFn recomp_lookup(uint32_t addr);
extern const char *recomp_import_name(uint32_t addr);   /* the import a stub address stands for */
/* A module's functions (or import stubs) by guest address: recomp.py's list, hashed once before main() runs
 * (recomp_addr_map_init, the runtime's). Every indirect call looks its target up here: a switch over a game's tens of
 * thousands of entries compiled to a binary search, about 5% of Uncharted's main thread (2026-11-17); this is one
 * multiply and a probe or two. Key 0 marks an empty slot (no function lives at 0). */
typedef struct { uint32_t a; const void *v; } RecompAddrEntry;
typedef struct { const RecompAddrEntry *list; uint32_t n, mask, shift; uint32_t *keys; const void **vals; } RecompAddrMap;
/* (2026-12-04) the Wii U's compare-and-swap, written out: the Espresso wants a dcbst before every stwcx. (an erratum the Wii U
 * Linux port names; Cemu doesn't reproduce it). In inline assembly GCC counts its length; an instruction slipped into its
 * output afterwards (platform/wiiu/espresso_as.py, for the runtime's own files) put branches of the game's huge functions
 * out of range. Sequentially consistent as __ATOMIC_SEQ_CST: sync before, isync after. 1: swapped */
#if defined(__WIIU__)
static inline int recomp_cas32(uint32_t *p, uint32_t expect, uint32_t desired) {
	uint32_t old;
	__asm__ volatile("sync\n1:\tlwarx %0,0,%1\n\tcmpw %0,%2\n\tbne- 2f\n\tdcbst 0,%1\n\tstwcx. %3,0,%1\n\tbne- 1b\n2:\tisync"
	                 : "=&r"(old) : "r"(p), "r"(expect), "r"(desired) : "cr0", "memory");
	return old == expect;
}
/* a byte or halfword: the same on the aligned word around it (big-endian host: the lowest address is the top byte) */
static inline int recomp_cas_narrow(void *p, unsigned size, uint32_t expect, uint32_t desired) {
	uint32_t *w = (uint32_t *)((uintptr_t)p & ~(uintptr_t)3);
	const unsigned sh = (4u - size - (unsigned)((uintptr_t)p & 3)) * 8u;
	const uint32_t m = (size == 1 ? 0xffu : 0xffffu) << sh;
	for (;;) {
		const uint32_t cur = __atomic_load_n(w, __ATOMIC_RELAXED);
		if (((cur & m) >> sh) != expect) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return 0; }
		if (recomp_cas32(w, cur, (cur & ~m) | ((desired << sh) & m))) return 1;
	}
}
#define RECOMP_CAS32(p, e, d) recomp_cas32((uint32_t *)(p), (e), (d))
#define RECOMP_CAST(T, p, e, d) recomp_cas_narrow((p), sizeof(T), (uint32_t)(T)(e), (uint32_t)(T)(d))
#else
#define RECOMP_CAS32(p, e, d) __extension__ ({ uint32_t e_ = (e); __atomic_compare_exchange_n((uint32_t *)(p), &e_, (d), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); })
#define RECOMP_CAST(T, p, e, d) __extension__ ({ T e_ = (T)(e); __atomic_compare_exchange_n((T *)(p), &e_, (T)(d), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); })
#endif
static inline void recomp_addr_map_init(RecompAddrMap *m) {   /* (from each module's constructor, before main()) */
	uint32_t size = 16, bits = 4; while (size < 2 * m->n) { size *= 2; bits++; }
	m->mask = size - 1; m->shift = 32 - bits;
	m->keys = (uint32_t *)calloc(size, sizeof *m->keys); m->vals = (const void **)calloc(size, sizeof *m->vals);
	if (!m->keys || !m->vals) abort();
	for (uint32_t k = 0; k < m->n; k++) {
		uint32_t i = ((m->list[k].a >> 1) * 0x9E3779B1u) >> m->shift;
		while (m->keys[i] && m->keys[i] != m->list[k].a) i = (i + 1) & m->mask;
		m->keys[i] = m->list[k].a; m->vals[i] = m->list[k].v;
	}
}
static inline const void *recomp_addr_map_find(const RecompAddrMap *m, uint32_t a) {
	uint32_t i = ((a >> 1) * 0x9E3779B1u) >> m->shift;
	for (;;) { const uint32_t k = m->keys[i]; if (k == a) return m->vals[i]; if (!k) return 0; i = (i + 1) & m->mask; }
}
/* an indirect call's target (blx/bx through a register: C++'s virtual calls, function pointers), through a one-entry cache at
 * the call site: the guest address in the high word, the host function as an offset from recomp_lookup in the low word, so
 * one 64-bit load reads a consistent pair whichever thread filled it. Filled once, by the first target found, and never
 * replaced: a site calling one target (most of them) skips the table's hash and its two dependent loads into a table of
 * megabytes; one calling several finds its others in the table as before, without threads rewriting a shared line. In a
 * module the miss looks that module's table up first (RECOMP_IC_MISS). Assassin's Creed III: Liberation's job threads spent ~9%
 * of their time in recomp_lookup (2026-11-22) */
static inline GuestFn recomp_ic_fill(uint64_t *ic, uint32_t t, GuestFn f, uint64_t e) {
	if (f && !e) {
		const intptr_t d = (intptr_t)(void *)f - (intptr_t)(void *)recomp_lookup;
		if (d == (intptr_t)(int32_t)d) __atomic_store_n(ic, (uint64_t)t << 32 | (uint32_t)(int32_t)d, __ATOMIC_RELAXED);
	}
	return f;
}
#if RECOMP_HOST_64
#define RECOMP_LOOKUP_IC(t) __extension__ ({ static uint64_t recomp_ic_; const uint32_t recomp_t_ = (t); \
	const uint64_t recomp_e_ = __atomic_load_n(&recomp_ic_, __ATOMIC_RELAXED); \
	recomp_e_ && (uint32_t)(recomp_e_ >> 32) == recomp_t_ ? (GuestFn)(void *)((intptr_t)(void *)recomp_lookup + (int32_t)(uint32_t)recomp_e_) \
	                                                    : recomp_ic_fill(&recomp_ic_, recomp_t_, RECOMP_IC_MISS(recomp_t_), recomp_e_); })
#else
/* a 32-bit host has no 64-bit atomic load: the guest address and the host function in two words. The first thread to
 * fill the site claims it (its key 0 -> 1, an address no function has), writes the function, then publishes the key with
 * release order; a reader that sees its address with acquire order sees that function. Filled once, never replaced, as
 * above */
static inline GuestFn recomp_ic_fill32(uint32_t *key, GuestFn *fn, uint32_t t, GuestFn f) {
	uint32_t z = 0;
	(void)z; if (f && t > 1 && RECOMP_CAS32(key, 0u, 1u)) {
		*fn = f; __atomic_store_n(key, t, __ATOMIC_RELEASE);
	}
	return f;
}
#define RECOMP_LOOKUP_IC(t) __extension__ ({ static uint32_t recomp_ick_; static GuestFn recomp_icf_; const uint32_t recomp_t_ = (t); \
	__atomic_load_n(&recomp_ick_, __ATOMIC_ACQUIRE) == recomp_t_ && recomp_t_ > 1 ? recomp_icf_ \
	                                                    : recomp_ic_fill32(&recomp_ick_, &recomp_icf_, recomp_t_, RECOMP_IC_MISS(recomp_t_)); })
#endif
#ifndef RECOMP_IC_MISS
#define RECOMP_IC_MISS recomp_lookup   /* (a module's generated header points it at recomp_lookup_here) */
#endif

/* (in unsigned host arithmetic: on a 32-bit host the guest's 4 GiB can't all be there, and the runtime may set recomp_mem
 * below the block it maps so that the guest's range lands in it, the sum wrapping round 2^32) */
#if defined(RECOMP_WIIU_BOUNDS)
/* (the Wii U, 2026-12-03) the guest has only its window there (0x80000000 + recomp_win_size): an address outside it, which a
 * PC run's 4 GiB reservation takes in silently, wraps round to the console's own memory -- the system's, Aroma's, the
 * runtime's threads and heap. Such an access goes to a sink instead, and is reported (main.c recomp_stray) */
#ifdef RECOMP_GENERATED
extern const uint32_t recomp_win_size;
#else
extern uint32_t recomp_win_size;
#endif
extern uint8_t *recomp_stray(uint32_t a);
static inline uint8_t *recomp_g(uint32_t a) {
	if (__builtin_expect(a - 0x80000000u >= recomp_win_size, 0)) return recomp_stray(a);
	return (uint8_t *)((uintptr_t)recomp_mem + a);
}
#define G(a) ((uint8_t *)((uintptr_t)recomp_mem + (uint32_t)(a)))
#define GW(a) recomp_g((uint32_t)(a))   /* (stores only: a load outside the window can't corrupt, and checking every one doubled the code) */
#else
#define G(a) ((uint8_t *)((uintptr_t)recomp_mem + (uint32_t)(a)))
#define GW(a) G(a)
#endif
/* a NANTRAP build (below, at NANCHK) also reports the first store of the default NaN to each place, and the first load of
 * one: most NaNs a game makes are thrown away (a zero vector's length, masked off by its own compare), and an engine that
 * keeps NaN as its "not set" value stores it everywhere; the one that matters is read back as a number */
#if defined(RECOMP_NANTRAP)
extern void recomp_nan_stored(uint32_t a);
extern void recomp_nan_loaded(uint32_t a);
#define NANSTORE32(a, v) do { if (__builtin_expect((v) == 0x7fc00000u, 0)) recomp_nan_stored(a); } while (0)
#define NANLOAD32(a, v) do { if (__builtin_expect((v) == 0x7fc00000u, 0)) recomp_nan_loaded(a); } while (0)
#else
#define NANSTORE32(a, v) ((void)0)
#define NANLOAD32(a, v) ((void)0)
#endif
static inline uint32_t RD32(uint32_t a) { uint32_t v; memcpy(&v, G(a), 4); v = LE32(v); NANLOAD32(a, v); return v; }
static inline uint16_t RD16(uint32_t a) { uint16_t v; memcpy(&v, G(a), 2); return LE16(v); }
static inline uint8_t RD8(uint32_t a) { return *G(a); }
/* ordered loads (recomp.py SYNC_MN: in lock-free code): no later load is satisfied before this one -- an acquire load
 * (LDAPR on an Apple core, a plain mov on x86); an unaligned address takes a plain load and a load fence */
static inline uint32_t RD32A(uint32_t a) { if (a & 3) { uint32_t v = RD32(a); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v; } return LE32(__atomic_load_n((uint32_t *)G(a), __ATOMIC_ACQUIRE)); }
/* a load in a loop that neither stores nor calls (recomp.py spin_loads): relaxed atomic, so the compiler reads it every
 * time round instead of once (a wait on another thread's flag); misaligned, a volatile byte read */
static inline uint32_t RD32V(uint32_t a) { if (a & 3) { volatile uint8_t *p = G(a); return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; } return LE32(__atomic_load_n((uint32_t *)G(a), __ATOMIC_RELAXED)); }
static inline uint16_t RD16V(uint32_t a) { if (a & 1) { volatile uint8_t *p = G(a); return (uint16_t)(p[0] | p[1] << 8); } return LE16(__atomic_load_n((uint16_t *)G(a), __ATOMIC_RELAXED)); }
static inline uint8_t RD8V(uint32_t a) { return __atomic_load_n(G(a), __ATOMIC_RELAXED); }
static inline uint16_t RD16A(uint32_t a) { if (a & 1) { uint16_t v = RD16(a); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v; } return LE16(__atomic_load_n((uint16_t *)G(a), __ATOMIC_ACQUIRE)); }
static inline uint8_t RD8A(uint32_t a) { return __atomic_load_n(G(a), __ATOMIC_ACQUIRE); }
static inline void WR32(uint32_t a, uint32_t v) { NANSTORE32(a, v); v = LE32(v); memcpy(GW(a), &v, 4); }
static inline void WR16(uint32_t a, uint16_t v) { v = LE16(v); memcpy(GW(a), &v, 2); }
static inline void WR8(uint32_t a, uint8_t v) { *GW(a) = v; }
/* a guest float (little-endian in guest memory like everything else): the runtime's reads and writes of the game's float
 * parameters (NGS's frequencies and volumes, the motion sensors) go through these, so a big-endian host gets the value */
static inline float RDF(uint32_t a) { uint32_t v; memcpy(&v, G(a), 4); v = LE32(v); float f; memcpy(&f, &v, 4); return f; }
static inline void WRF(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); v = LE32(v); memcpy(GW(a), &v, 4); }
static inline uint64_t RD64(uint32_t a) { uint64_t v; memcpy(&v, G(a), 8); v = LE64(v); NANLOAD32(a, (uint32_t)v); NANLOAD32(a + 4, (uint32_t)(v >> 32)); return v; }
static inline void WR64(uint32_t a, uint64_t v) { NANSTORE32(a, (uint32_t)v); NANSTORE32(a + 4, (uint32_t)(v >> 32)); v = LE64(v); memcpy(GW(a), &v, 8); }

/* condition codes (capstone's ARM_CC_*: EQ=1 .. LE=14, AL=15) */
static inline int COND(Cpu *c, int cc) {
	switch (cc) {
	case 1: return c->z;               case 2: return !c->z;
	case 3: return c->c;               case 4: return !c->c;
	case 5: return c->n;               case 6: return !c->n;
	case 7: return c->v;               case 8: return !c->v;
	case 9: return c->c && !c->z;      case 10: return !c->c || c->z;
	case 11: return c->n == c->v;      case 12: return c->n != c->v;
	case 13: return !c->z && c->n == c->v; case 14: return c->z || c->n != c->v;
	default: return 1;
	}
}
static inline void NZ(Cpu *c, uint32_t r) { c->n = r >> 31; c->z = r == 0; }
static inline uint32_t ADDC(Cpu *c, uint32_t a, uint32_t b, uint32_t cin, int setf) {
	uint64_t u = (uint64_t)a + b + cin;
	uint32_t r = (uint32_t)u;
	if (setf) { NZ(c, r); c->c = (uint32_t)(u >> 32); c->v = ((~(a ^ b) & (a ^ r)) >> 31) & 1; }
	return r;
}
/* a - b - !cin, as the ARM ARM's AddWithCarry(a, NOT(b), cin) */
static inline uint32_t SUBC(Cpu *c, uint32_t a, uint32_t b, uint32_t cin, int setf) { return ADDC(c, a, ~b, cin, setf); }

/* shifter: type 1 ASR, 2 LSL, 3 LSR, 4 ROR, 5 RRX (capstone ARM_SFT_*; *_REG variants 6..10
 * take the amount from a register). Sets *carry like the barrel shifter when setc. */
static inline uint32_t SHIFT(Cpu *c, uint32_t v, int type, uint32_t amt, int setc) {
	uint32_t r = v, co = c->c;
	if (type >= 6) type -= 5;
	switch (type) {
	case 2: if (amt == 0) break; if (amt < 32) { co = (v >> (32 - amt)) & 1; r = v << amt; }
	        else { co = amt == 32 ? v & 1 : 0; r = 0; } break;
	case 3: if (amt == 0) break; if (amt < 32) { co = (v >> (amt - 1)) & 1; r = v >> amt; }
	        else { co = amt == 32 ? v >> 31 : 0; r = 0; } break;
	case 1: if (amt == 0) break; if (amt < 32) { co = ((int32_t)v >> (amt - 1)) & 1; r = (uint32_t)((int32_t)v >> amt); }
	        else { co = v >> 31; r = co ? 0xffffffffu : 0; } break;
	case 4: if (amt == 0) break; amt &= 31; if (amt == 0) { co = v >> 31; break; }
	        r = (v >> amt) | (v << (32 - amt)); co = r >> 31; break;
	case 5: co = v & 1; r = (v >> 1) | (c->c << 31); break;
	}
	if (setc) c->c = co;
	return r;
}
/* Thumb-2 modified immediates that rotate set C to bit 31 of the constant when flag-setting */
static inline uint32_t CLZ(uint32_t v) { return v ? __builtin_clz(v) : 32; }
static inline uint32_t BSWAP(uint32_t v) { return __builtin_bswap32(v); }

/* VFP comparison into FPSCR NZCV, as vcmp/vcmpe (NaN: 0011) */
static inline void VCMP(Cpu *c, double a, double b) {
	uint32_t f;
	if (a != a || b != b) f = 0x3; else if (a == b) f = 0x6; else if (a < b) f = 0x8; else f = 0x2;
	c->fpscr = (c->fpscr & 0x0fffffffu) | (f << 28);
}
static inline void VMRS_APSR2(Cpu *f, const Cpu *c) {   /* (recomp.py's flags as locals: f the function's copy of them) */
	f->n = c->fpscr >> 31; f->z = (c->fpscr >> 30) & 1; f->c = (c->fpscr >> 29) & 1; f->v = (c->fpscr >> 28) & 1;
}
static inline void VMRS_APSR(Cpu *c) {
	c->n = c->fpscr >> 31; c->z = (c->fpscr >> 30) & 1; c->c = (c->fpscr >> 29) & 1; c->v = (c->fpscr >> 28) & 1;
}
/* float-to-int conversions saturate and truncate (vcvt.s32/u32.f32 round toward zero) */
static inline int32_t F2S(double x) { if (x != x) return 0; if (x >= 2147483647.0) return 0x7fffffff; if (x <= -2147483648.0) return (int32_t)0x80000000; return (int32_t)x; }
static inline uint32_t F2U(double x) { if (x != x || x <= 0) return 0; if (x >= 4294967295.0) return 0xffffffffu; return (uint32_t)x; }

/* exclusive access (ldrex/strex): a per-thread monitor holding the address and the value the
 * load saw; the store is a compare-and-swap against that value (fails if another thread changed it
 * meanwhile, as the hardware monitor would; an ABA change in between goes unnoticed, which the
 * lock-free code compilers emit for atomics tolerates) */
/* (a host with no thread-local storage -- an RPX can't carry it: elf2rpl refuses its TPREL relocations -- keeps these, and
 * the TLS pointer below, in a per-thread block the runtime hands out, recomp_thread_vars(): the platform's thread-specific
 * slot. The names stay, so the generated code reads them as it reads the __thread ones) */
#if defined(RECOMP_NO_TLS)
typedef struct { uint32_t excl_addr, excl_val; int excl_valid; uint32_t tpidruro; uint64_t excl_val64; } RecompThreadVars;
extern RecompThreadVars *recomp_thread_vars(void);
#define recomp_excl_addr (recomp_thread_vars()->excl_addr)
#define recomp_excl_val (recomp_thread_vars()->excl_val)
#define recomp_excl_valid (recomp_thread_vars()->excl_valid)
#define recomp_excl_val64 (recomp_thread_vars()->excl_val64)
#define recomp_tpidruro (recomp_thread_vars()->tpidruro)
#else
extern __thread uint32_t recomp_excl_addr, recomp_excl_val;
extern __thread int recomp_excl_valid;
#endif
/* (the monitor keeps the value as memory holds it, little-endian; the guest gets it in its own order) */
static inline uint32_t LDREX(uint32_t a) {
	uint32_t v = __atomic_load_n((uint32_t *)G(a), __ATOMIC_SEQ_CST);
	recomp_excl_addr = a; recomp_excl_val = v; recomp_excl_valid = 1;
	return LE32(v);
}
static inline uint32_t STREX(uint32_t a, uint32_t v) {
	if (!recomp_excl_valid || recomp_excl_addr != a) return 1;
	recomp_excl_valid = 0;
	uint32_t expect = recomp_excl_val;
	return RECOMP_CAS32(GW(a), expect, LE32(v)) ? 0 : 1;
}
static inline void CLREX(void) { recomp_excl_valid = 0; }
/* 64-bit exclusive pair (ldrexd/strexd): the same monitor over a doubleword */
#if !defined(RECOMP_NO_TLS)
extern __thread uint64_t recomp_excl_val64;
#endif
#if RECOMP_HOST_64
static inline uint64_t LDREXD(uint32_t a) {
	uint64_t v = __atomic_load_n((uint64_t *)G(a), __ATOMIC_SEQ_CST);
	recomp_excl_addr = a; recomp_excl_val64 = v; recomp_excl_valid = 2;
	return LE64(v);
}
static inline uint32_t STREXD(uint32_t a, uint64_t v) {
	if (recomp_excl_valid != 2 || recomp_excl_addr != a) return 1;
	recomp_excl_valid = 0;
	uint64_t expect = recomp_excl_val64;
	return __atomic_compare_exchange_n((uint64_t *)GW(a), &expect, LE64(v), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
}
#else
/* a 32-bit host has no 64-bit compare-and-swap: the runtime's (platform) does the doubleword under one lock, which every
 * ldrexd/strexd pair takes (rare: 64-bit atomics in the games' lock-free code) */
extern uint64_t recomp_atomic64_load(uint64_t *p);
extern int recomp_atomic64_cas(uint64_t *p, uint64_t expect, uint64_t v);   /* 1: swapped */
static inline uint64_t LDREXD(uint32_t a) {
	uint64_t v = recomp_atomic64_load((uint64_t *)G(a));
	recomp_excl_addr = a; recomp_excl_val64 = v; recomp_excl_valid = 2;
	return LE64(v);
}
static inline uint32_t STREXD(uint32_t a, uint64_t v) {
	if (recomp_excl_valid != 2 || recomp_excl_addr != a) return 1;
	recomp_excl_valid = 0;
	return recomp_atomic64_cas((uint64_t *)GW(a), recomp_excl_val64, LE64(v)) ? 0 : 1;
}
#endif
/* byte and halfword exclusives (ldrexb/strexb, ldrexh/strexh): the same monitor over 1 or 2 bytes */
#define RECOMP_EXCL_NARROW(N, T, K, SW) \
static inline uint32_t LDREX##N(uint32_t a) { \
	T v = __atomic_load_n((T *)G(a), __ATOMIC_SEQ_CST); \
	recomp_excl_addr = a; recomp_excl_val = v; recomp_excl_valid = K; \
	return SW(v); \
} \
static inline uint32_t STREX##N(uint32_t a, uint32_t v) { \
	if (recomp_excl_valid != K || recomp_excl_addr != a) return 1; \
	recomp_excl_valid = 0; \
	return RECOMP_CAST(T, GW(a), recomp_excl_val, SW(v)) ? 0 : 1; \
}
#define RECOMP_EXCL_SAME(x) ((uint8_t)(x))
RECOMP_EXCL_NARROW(B, uint8_t, 3, RECOMP_EXCL_SAME)
RECOMP_EXCL_NARROW(H, uint16_t, 4, LE16)
/* -DRECOMP_NANTRAP (a debug build: RECOMP_CFLAGS=-DRECOMP_NANTRAP): where a NaN is born. The host's Invalid Operation
 * flag (FPSR.IOC) is set by an operation that makes a NaN out of numbers (0/0, inf-inf, 0*inf, sqrt of a negative) and
 * not by one that only carries a NaN along, so a float result that is NaN with the flag up names the instruction that
 * made it: recomp_nan_born reports the function around it (main.c), once per place, with the frame. A NaN that spreads
 * through a game's state (a camera that follows a skeleton that looks at the camera) shows only copies of itself
 * afterwards; this finds the first one. */
#if defined(RECOMP_NANTRAP) && defined(__aarch64__)
/* RECOMP_NANTAG=1 (with the NANTRAP build): NaNs carry where they were born. FPCR.DN is left off (recomp_runfast) and the
 * helpers below keep a NaN's payload instead of making it the default NaN, so a NaN made at a place leaves it as
 * 0x7fe00000 | that place's number (recomp_nan_born: the log names the number) and keeps it through arithmetic, memory,
 * threads and frames: the NaN in a camera matrix says which instruction made it. A NaN that reaches a register some other
 * way keeps its own bits: 0x7fc00000, the game's own constant (its "not set"); 0x7fdf0xxx, a half-float NaN from data;
 * anything else, data that isn't a float at all. (A game comparing NaN bit patterns could act differently in this build.) */
extern int recomp_nan_tag;
extern uint32_t recomp_nan_born(void);   /* reports the place; the NaN to leave there (0 while tagging is off) */
static inline uint32_t NAN_PASS(uint32_t b) { return recomp_nan_tag ? (b | 0x00400000u) : 0x7fc00000u; }   /* a NaN carried along */
static inline uint32_t NAN_NEW(void) { uint32_t t = recomp_nan_born(); return t ? t : 0x7fc00000u; }   /* one made here with no flag raised */
static inline uint32_t NAN_HALF(uint32_t m) { return recomp_nan_tag ? (0x7fdf0000u | m) : 0x7fc00000u; }   /* a half-float NaN widened */
static inline float NANCHK(float x) {
	uint64_t s; __asm__ volatile("mrs %0, fpsr" : "=r"(s) : "w"(x));
	if (__builtin_expect(s & 1, 0)) {
		__asm__ volatile("msr fpsr, %0" : : "r"(s & ~1ull));
		if (x != x) { uint32_t t = recomp_nan_born(); if (t) memcpy(&x, &t, 4); }
	}
	return x;
}
static inline double NANCHKD(double x) {
	uint64_t s; __asm__ volatile("mrs %0, fpsr" : "=r"(s) : "w"(x));
	if (__builtin_expect(s & 1, 0)) {
		__asm__ volatile("msr fpsr, %0" : : "r"(s & ~1ull));
		if (x != x) { uint32_t t = recomp_nan_born(); if (t) { uint64_t d = 0x7ff8000000000000ull | (uint64_t)(t & 0x3fffffu) << 29; memcpy(&x, &d, 8); } }   /* (the float payload's bits, where a narrowing keeps them) */
	}
	return x;
}
#else
#define NANCHK(x) (x)
#define NANCHKD(x) (x)
#define NAN_PASS(b) 0x7fc00000u
#define NAN_NEW() 0x7fc00000u
#define NAN_HALF(m) 0x7fc00000u
#endif
/* NEON floating point always runs in the "standard FPSCR" mode: denormals flushed to zero */
#if defined(__WIIU__) && defined(RECOMP_FAST_FZF)
/* RECOMP_FAST_FZF: skip per-lane denormal checks in NEON FZF while keeping default NaN (0x7fc00000);
 * FZFIN skips redundant input/intermediate NaN checks (IEEE-754 propagates any input NaN to the final FZF) */
static inline float FZF(float x) { return __builtin_expect(x != x, 0) ? __builtin_nanf("") : x; }
#define FZFIN(x) (x)
#elif defined(__WIIU__) && !defined(RECOMP_SOFT_FZ)
/* The Wii U (2026-12-01): the same result as below -- a denormal becomes zero of its sign, a NaN the default NaN -- from float
 * compares alone. Below, the float went through memory to an integer register and back for every operand and result (the 750
 * has no move between the two): the bulk of the game's float time. (Passing every value unchanged, with the FPU's non-IEEE
 * mode flushing denormals, froze the console 25 s in, as a streamed sound started: NaNs reached the game with payloads the
 * Vita never gives it) */
static inline float FZF(float x) {
	if (__builtin_expect(__builtin_fabsf(x) < 1.17549435e-38f, 0)) return x < 0.0f ? -0.0f : (x > 0.0f ? 0.0f : x);   /* (a zero keeps its sign) */
	if (__builtin_expect(x != x, 0)) return __builtin_nanf("");   /* 0x7fc00000 */
	return x;
}
#else
static inline float FZF(float x) {   /* and NaNs become the default NaN (NEON's DN) */
	x = NANCHK(x);
	uint32_t b; memcpy(&b, &x, 4);
	if (!(b & 0x7f800000u)) b &= 0x80000000u;
	else if ((b & 0x7f800000u) == 0x7f800000u && (b & 0x7fffff)) b = NAN_PASS(b);
	memcpy(&x, &b, 4); return x;
}
#endif
#ifndef FZFIN
#define FZFIN(x) FZF(x)
#endif
/* Espresso Paired-Singles NEON .f32 helpers (NATIV_WIIU_PS=1): 2 floats/op via psq_l/ps_add/ps_sub/ps_mul/ps_muls0/1/psq_st,
 * with out-of-line cold NaN canonicalization (default NaN 0x7fc00000). On Wii U big-endian, d[k] holds [lane 1, lane 0]
 * so ps0 = lane 1 and ps1 = lane 0 (scalar lane 0 -> ps_muls1, lane 1 -> ps_muls0). */
#if defined(__WIIU__) && defined(RECOMP_WIIU_PS)
extern void recomp_ps_fix_nan2(uint64_t *d);
extern void recomp_ps_fix_nan4(uint64_t *d0, uint64_t *d1);
#define RECOMP_DEF_PS_BIN2(NAME, OP) \
static inline void NAME(uint64_t *d, const uint64_t *a, const uint64_t *b) { \
	double va, vb; \
	__asm__ goto ( \
		"psq_l %[va], 0(%[pa]), 0, 0\n\t" \
		"psq_l %[vb], 0(%[pb]), 0, 0\n\t" \
		OP " %[va], %[va], %[vb]\n\t" \
		"psq_st %[va], 0(%[pd]), 0, 0\n\t" \
		"ps_cmpu0 cr0, %[va], %[va]\n\t" \
		"ps_cmpu1 cr7, %[va], %[va]\n\t" \
		"cror 3, 3, 31\n\t" \
		"bun- %l[nan_fix]" \
		: [va]"=&f"(va), [vb]"=&f"(vb), "=m"(*d) \
		: [pd]"b"(d), [pa]"b"(a), [pb]"b"(b), "m"(*a), "m"(*b) \
		: "cr0", "cr7" : nan_fix); \
	return; \
nan_fix: recomp_ps_fix_nan2(d); \
}
#define RECOMP_DEF_PS_BIN4(NAME, OP) \
static inline void NAME(uint64_t *d0, uint64_t *d1, const uint64_t *a0, const uint64_t *a1, const uint64_t *b0, const uint64_t *b1) { \
	double va0, va1, vb0, vb1; \
	__asm__ goto ( \
		"psq_l %[va0], 0(%[pa]), 0, 0\n\t" \
		"psq_l %[vb0], 0(%[pb]), 0, 0\n\t" \
		"psq_l %[va1], 8(%[pa]), 0, 0\n\t" \
		"psq_l %[vb1], 8(%[pb]), 0, 0\n\t" \
		OP " %[va0], %[va0], %[vb0]\n\t" \
		OP " %[va1], %[va1], %[vb1]\n\t" \
		"psq_st %[va0], 0(%[pd]), 0, 0\n\t" \
		"psq_st %[va1], 8(%[pd]), 0, 0\n\t" \
		"ps_cmpu0 cr0, %[va0], %[va0]\n\t" \
		"ps_cmpu1 cr7, %[va0], %[va0]\n\t" \
		"cror 3, 3, 31\n\t" \
		"ps_cmpu0 cr6, %[va1], %[va1]\n\t" \
		"ps_cmpu1 cr7, %[va1], %[va1]\n\t" \
		"cror 27, 27, 31\n\t" \
		"cror 3, 3, 27\n\t" \
		"bun- %l[nan_fix]" \
		: [va0]"=&f"(va0), [va1]"=&f"(va1), [vb0]"=&f"(vb0), [vb1]"=&f"(vb1), "=m"(*d0), "=m"(*d1) \
		: [pd]"b"(d0), [pa]"b"(a0), [pb]"b"(b0), "m"(*a0), "m"(*a1), "m"(*b0), "m"(*b1) \
		: "cr0", "cr6", "cr7" : nan_fix); \
	return; \
nan_fix: recomp_ps_fix_nan4(d0, d1); \
}
#define RECOMP_DEF_PS_MLA2(NAME, OP) \
static inline void NAME(uint64_t *d, const uint64_t *a, const uint64_t *b) { \
	double va, vb, vd; \
	__asm__ goto ( \
		"psq_l %[va], 0(%[pa]), 0, 0\n\t" \
		"psq_l %[vb], 0(%[pb]), 0, 0\n\t" \
		"psq_l %[vd], 0(%[pd]), 0, 0\n\t" \
		"ps_mul %[va], %[va], %[vb]\n\t" \
		OP " %[vd], %[vd], %[va]\n\t" \
		"psq_st %[vd], 0(%[pd]), 0, 0\n\t" \
		"ps_cmpu0 cr0, %[vd], %[vd]\n\t" \
		"ps_cmpu1 cr7, %[vd], %[vd]\n\t" \
		"cror 3, 3, 31\n\t" \
		"bun- %l[nan_fix]" \
		: [va]"=&f"(va), [vb]"=&f"(vb), [vd]"=&f"(vd), "+m"(*d) \
		: [pd]"b"(d), [pa]"b"(a), [pb]"b"(b), "m"(*a), "m"(*b) \
		: "cr0", "cr7" : nan_fix); \
	return; \
nan_fix: recomp_ps_fix_nan2(d); \
}
#define RECOMP_DEF_PS_MLA4(NAME, OP) \
static inline void NAME(uint64_t *d0, uint64_t *d1, const uint64_t *a0, const uint64_t *a1, const uint64_t *b0, const uint64_t *b1) { \
	double va0, va1, vb0, vb1, vd0, vd1; \
	__asm__ goto ( \
		"psq_l %[va0], 0(%[pa]), 0, 0\n\t" \
		"psq_l %[vb0], 0(%[pb]), 0, 0\n\t" \
		"psq_l %[vd0], 0(%[pd]), 0, 0\n\t" \
		"psq_l %[va1], 8(%[pa]), 0, 0\n\t" \
		"psq_l %[vb1], 8(%[pb]), 0, 0\n\t" \
		"psq_l %[vd1], 8(%[pd]), 0, 0\n\t" \
		"ps_mul %[va0], %[va0], %[vb0]\n\t" \
		"ps_mul %[va1], %[va1], %[vb1]\n\t" \
		OP " %[vd0], %[vd0], %[va0]\n\t" \
		OP " %[vd1], %[vd1], %[va1]\n\t" \
		"psq_st %[vd0], 0(%[pd]), 0, 0\n\t" \
		"psq_st %[vd1], 8(%[pd]), 0, 0\n\t" \
		"ps_cmpu0 cr0, %[vd0], %[vd0]\n\t" \
		"ps_cmpu1 cr7, %[vd0], %[vd0]\n\t" \
		"cror 3, 3, 31\n\t" \
		"ps_cmpu0 cr6, %[vd1], %[vd1]\n\t" \
		"ps_cmpu1 cr7, %[vd1], %[vd1]\n\t" \
		"cror 27, 27, 31\n\t" \
		"cror 3, 3, 27\n\t" \
		"bun- %l[nan_fix]" \
		: [va0]"=&f"(va0), [va1]"=&f"(va1), [vb0]"=&f"(vb0), [vb1]"=&f"(vb1), [vd0]"=&f"(vd0), [vd1]"=&f"(vd1), "+m"(*d0), "+m"(*d1) \
		: [pd]"b"(d0), [pa]"b"(a0), [pb]"b"(b0), "m"(*a0), "m"(*a1), "m"(*b0), "m"(*b1) \
		: "cr0", "cr6", "cr7" : nan_fix); \
	return; \
nan_fix: recomp_ps_fix_nan4(d0, d1); \
}
#define RECOMP_DEF_PS_MULS2(NAME, MULOP) \
static inline void NAME(uint64_t *d, const uint64_t *a, const uint64_t *s) { \
	double va, sc; \
	__asm__ goto ( \
		"psq_l %[va], 0(%[pa]), 0, 0\n\t" \
		"psq_l %[sc], 0(%[ps]), 0, 0\n\t" \
		MULOP " %[va], %[va], %[sc]\n\t" \
		"psq_st %[va], 0(%[pd]), 0, 0\n\t" \
		"ps_cmpu0 cr0, %[va], %[va]\n\t" \
		"ps_cmpu1 cr7, %[va], %[va]\n\t" \
		"cror 3, 3, 31\n\t" \
		"bun- %l[nan_fix]" \
		: [va]"=&f"(va), [sc]"=&f"(sc), "=m"(*d) \
		: [pd]"b"(d), [pa]"b"(a), [ps]"b"(s), "m"(*a), "m"(*s) \
		: "cr0", "cr7" : nan_fix); \
	return; \
nan_fix: recomp_ps_fix_nan2(d); \
}
#define RECOMP_DEF_PS_MULS4(NAME, MULOP) \
static inline void NAME(uint64_t *d0, uint64_t *d1, const uint64_t *a0, const uint64_t *a1, const uint64_t *s) { \
	double va0, va1, sc; \
	__asm__ goto ( \
		"psq_l %[sc], 0(%[ps]), 0, 0\n\t" \
		"psq_l %[va0], 0(%[pa]), 0, 0\n\t" \
		"psq_l %[va1], 8(%[pa]), 0, 0\n\t" \
		MULOP " %[va0], %[va0], %[sc]\n\t" \
		MULOP " %[va1], %[va1], %[sc]\n\t" \
		"psq_st %[va0], 0(%[pd]), 0, 0\n\t" \
		"psq_st %[va1], 8(%[pd]), 0, 0\n\t" \
		"ps_cmpu0 cr0, %[va0], %[va0]\n\t" \
		"ps_cmpu1 cr7, %[va0], %[va0]\n\t" \
		"cror 3, 3, 31\n\t" \
		"ps_cmpu0 cr6, %[va1], %[va1]\n\t" \
		"ps_cmpu1 cr7, %[va1], %[va1]\n\t" \
		"cror 27, 27, 31\n\t" \
		"cror 3, 3, 27\n\t" \
		"bun- %l[nan_fix]" \
		: [va0]"=&f"(va0), [va1]"=&f"(va1), [sc]"=&f"(sc), "=m"(*d0), "=m"(*d1) \
		: [pd]"b"(d0), [pa]"b"(a0), [ps]"b"(s), "m"(*a0), "m"(*a1), "m"(*s) \
		: "cr0", "cr6", "cr7" : nan_fix); \
	return; \
nan_fix: recomp_ps_fix_nan4(d0, d1); \
}
#define RECOMP_DEF_PS_MLAS2(NAME, MULOP, ADDOP) \
static inline void NAME(uint64_t *d, const uint64_t *a, const uint64_t *s) { \
	double va, vd, sc; \
	__asm__ goto ( \
		"psq_l %[sc], 0(%[ps]), 0, 0\n\t" \
		"psq_l %[va], 0(%[pa]), 0, 0\n\t" \
		"psq_l %[vd], 0(%[pd]), 0, 0\n\t" \
		MULOP " %[va], %[va], %[sc]\n\t" \
		ADDOP " %[vd], %[vd], %[va]\n\t" \
		"psq_st %[vd], 0(%[pd]), 0, 0\n\t" \
		"ps_cmpu0 cr0, %[vd], %[vd]\n\t" \
		"ps_cmpu1 cr7, %[vd], %[vd]\n\t" \
		"cror 3, 3, 31\n\t" \
		"bun- %l[nan_fix]" \
		: [va]"=&f"(va), [vd]"=&f"(vd), [sc]"=&f"(sc), "+m"(*d) \
		: [pd]"b"(d), [pa]"b"(a), [ps]"b"(s), "m"(*a), "m"(*s) \
		: "cr0", "cr7" : nan_fix); \
	return; \
nan_fix: recomp_ps_fix_nan2(d); \
}
#define RECOMP_DEF_PS_MLAS4(NAME, MULOP, ADDOP) \
static inline void NAME(uint64_t *d0, uint64_t *d1, const uint64_t *a0, const uint64_t *a1, const uint64_t *s) { \
	double va0, va1, vd0, vd1, sc; \
	__asm__ goto ( \
		"psq_l %[sc], 0(%[ps]), 0, 0\n\t" \
		"psq_l %[va0], 0(%[pa]), 0, 0\n\t" \
		"psq_l %[vd0], 0(%[pd]), 0, 0\n\t" \
		"psq_l %[va1], 8(%[pa]), 0, 0\n\t" \
		"psq_l %[vd1], 8(%[pd]), 0, 0\n\t" \
		MULOP " %[va0], %[va0], %[sc]\n\t" \
		MULOP " %[va1], %[va1], %[sc]\n\t" \
		ADDOP " %[vd0], %[vd0], %[va0]\n\t" \
		ADDOP " %[vd1], %[vd1], %[va1]\n\t" \
		"psq_st %[vd0], 0(%[pd]), 0, 0\n\t" \
		"psq_st %[vd1], 8(%[pd]), 0, 0\n\t" \
		"ps_cmpu0 cr0, %[vd0], %[vd0]\n\t" \
		"ps_cmpu1 cr7, %[vd0], %[vd0]\n\t" \
		"cror 3, 3, 31\n\t" \
		"ps_cmpu0 cr6, %[vd1], %[vd1]\n\t" \
		"ps_cmpu1 cr7, %[vd1], %[vd1]\n\t" \
		"cror 27, 27, 31\n\t" \
		"cror 3, 3, 27\n\t" \
		"bun- %l[nan_fix]" \
		: [va0]"=&f"(va0), [va1]"=&f"(va1), [vd0]"=&f"(vd0), [vd1]"=&f"(vd1), [sc]"=&f"(sc), "+m"(*d0), "+m"(*d1) \
		: [pd]"b"(d0), [pa]"b"(a0), [ps]"b"(s), "m"(*a0), "m"(*a1), "m"(*s) \
		: "cr0", "cr6", "cr7" : nan_fix); \
	return; \
nan_fix: recomp_ps_fix_nan4(d0, d1); \
}
RECOMP_DEF_PS_BIN2(PS_VADD2, "ps_add")
RECOMP_DEF_PS_BIN2(PS_VSUB2, "ps_sub")
RECOMP_DEF_PS_BIN2(PS_VMUL2, "ps_mul")
RECOMP_DEF_PS_BIN4(PS_VADD4, "ps_add")
RECOMP_DEF_PS_BIN4(PS_VSUB4, "ps_sub")
RECOMP_DEF_PS_BIN4(PS_VMUL4, "ps_mul")
RECOMP_DEF_PS_MLA2(PS_VMLA2, "ps_add")
RECOMP_DEF_PS_MLA2(PS_VMLS2, "ps_sub")
RECOMP_DEF_PS_MLA4(PS_VMLA4, "ps_add")
RECOMP_DEF_PS_MLA4(PS_VMLS4, "ps_sub")
RECOMP_DEF_PS_MULS2(PS_VMUL_S2_0, "ps_muls1")
RECOMP_DEF_PS_MULS2(PS_VMUL_S2_1, "ps_muls0")
RECOMP_DEF_PS_MULS4(PS_VMUL_S4_0, "ps_muls1")
RECOMP_DEF_PS_MULS4(PS_VMUL_S4_1, "ps_muls0")
RECOMP_DEF_PS_MLAS2(PS_VMLA_S2_0, "ps_muls1", "ps_add")
RECOMP_DEF_PS_MLAS2(PS_VMLA_S2_1, "ps_muls0", "ps_add")
RECOMP_DEF_PS_MLAS2(PS_VMLS_S2_0, "ps_muls1", "ps_sub")
RECOMP_DEF_PS_MLAS2(PS_VMLS_S2_1, "ps_muls0", "ps_sub")
RECOMP_DEF_PS_MLAS4(PS_VMLA_S4_0, "ps_muls1", "ps_add")
RECOMP_DEF_PS_MLAS4(PS_VMLA_S4_1, "ps_muls0", "ps_add")
RECOMP_DEF_PS_MLAS4(PS_VMLS_S4_0, "ps_muls1", "ps_sub")
RECOMP_DEF_PS_MLAS4(PS_VMLS_S4_1, "ps_muls0", "ps_sub")
#else
#define RECOMP_DEF_PS_BIN2(NAME, OP) \
static inline void NAME(uint64_t *d, const uint64_t *a, const uint64_t *b) { \
	const float *fa = (const float *)a, *fb = (const float *)b; float *fd = (float *)d; \
	float t0 = FZF(FZFIN(fa[0]) OP FZFIN(fb[0])), t1 = FZF(FZFIN(fa[1]) OP FZFIN(fb[1])); fd[0] = t0; fd[1] = t1; \
}
#define RECOMP_DEF_PS_BIN4(NAME, OP) \
static inline void NAME(uint64_t *d0, uint64_t *d1, const uint64_t *a0, const uint64_t *a1, const uint64_t *b0, const uint64_t *b1) { \
	const float *fa0 = (const float *)a0, *fa1 = (const float *)a1, *fb0 = (const float *)b0, *fb1 = (const float *)b1; \
	float *fd0 = (float *)d0, *fd1 = (float *)d1; \
	float t0 = FZF(FZFIN(fa0[0]) OP FZFIN(fb0[0])), t1 = FZF(FZFIN(fa0[1]) OP FZFIN(fb0[1])); \
	float t2 = FZF(FZFIN(fa1[0]) OP FZFIN(fb1[0])), t3 = FZF(FZFIN(fa1[1]) OP FZFIN(fb1[1])); \
	fd0[0] = t0; fd0[1] = t1; fd1[0] = t2; fd1[1] = t3; \
}
#define RECOMP_DEF_PS_MLA2(NAME, OP) \
static inline void NAME(uint64_t *d, const uint64_t *a, const uint64_t *b) { \
	const float *fa = (const float *)a, *fb = (const float *)b; float *fd = (float *)d; \
	float t0 = FZF(FZFIN(fd[0]) OP FZFIN(FZFIN(fa[0]) * FZFIN(fb[0]))), t1 = FZF(FZFIN(fd[1]) OP FZFIN(FZFIN(fa[1]) * FZFIN(fb[1]))); \
	fd[0] = t0; fd[1] = t1; \
}
#define RECOMP_DEF_PS_MLA4(NAME, OP) \
static inline void NAME(uint64_t *d0, uint64_t *d1, const uint64_t *a0, const uint64_t *a1, const uint64_t *b0, const uint64_t *b1) { \
	const float *fa0 = (const float *)a0, *fa1 = (const float *)a1, *fb0 = (const float *)b0, *fb1 = (const float *)b1; \
	float *fd0 = (float *)d0, *fd1 = (float *)d1; \
	float t0 = FZF(FZFIN(fd0[0]) OP FZFIN(FZFIN(fa0[0]) * FZFIN(fb0[0]))), t1 = FZF(FZFIN(fd0[1]) OP FZFIN(FZFIN(fa0[1]) * FZFIN(fb0[1]))); \
	float t2 = FZF(FZFIN(fd1[0]) OP FZFIN(FZFIN(fa1[0]) * FZFIN(fb1[0]))), t3 = FZF(FZFIN(fd1[1]) OP FZFIN(FZFIN(fa1[1]) * FZFIN(fb1[1]))); \
	fd0[0] = t0; fd0[1] = t1; fd1[0] = t2; fd1[1] = t3; \
}
#define RECOMP_DEF_PS_MULS2(NAME, LANE) \
static inline void NAME(uint64_t *d, const uint64_t *a, const uint64_t *s) { \
	const float *fa = (const float *)a; float sc = FZFIN(((const float *)s)[VS(LANE)]), *fd = (float *)d; \
	float t0 = FZF(FZFIN(fa[0]) * sc), t1 = FZF(FZFIN(fa[1]) * sc); fd[0] = t0; fd[1] = t1; \
}
#define RECOMP_DEF_PS_MULS4(NAME, LANE) \
static inline void NAME(uint64_t *d0, uint64_t *d1, const uint64_t *a0, const uint64_t *a1, const uint64_t *s) { \
	const float *fa0 = (const float *)a0, *fa1 = (const float *)a1; float sc = FZFIN(((const float *)s)[VS(LANE)]), *fd0 = (float *)d0, *fd1 = (float *)d1; \
	float t0 = FZF(FZFIN(fa0[0]) * sc), t1 = FZF(FZFIN(fa0[1]) * sc), t2 = FZF(FZFIN(fa1[0]) * sc), t3 = FZF(FZFIN(fa1[1]) * sc); \
	fd0[0] = t0; fd0[1] = t1; fd1[0] = t2; fd1[1] = t3; \
}
#define RECOMP_DEF_PS_MLAS2(NAME, LANE, OP) \
static inline void NAME(uint64_t *d, const uint64_t *a, const uint64_t *s) { \
	const float *fa = (const float *)a; float sc = FZFIN(((const float *)s)[VS(LANE)]), *fd = (float *)d; \
	float t0 = FZF(FZFIN(fd[0]) OP FZFIN(FZFIN(fa[0]) * sc)), t1 = FZF(FZFIN(fd[1]) OP FZFIN(FZFIN(fa[1]) * sc)); \
	fd[0] = t0; fd[1] = t1; \
}
#define RECOMP_DEF_PS_MLAS4(NAME, LANE, OP) \
static inline void NAME(uint64_t *d0, uint64_t *d1, const uint64_t *a0, const uint64_t *a1, const uint64_t *s) { \
	const float *fa0 = (const float *)a0, *fa1 = (const float *)a1; float sc = FZFIN(((const float *)s)[VS(LANE)]), *fd0 = (float *)d0, *fd1 = (float *)d1; \
	float t0 = FZF(FZFIN(fd0[0]) OP FZFIN(FZFIN(fa0[0]) * sc)), t1 = FZF(FZFIN(fd0[1]) OP FZFIN(FZFIN(fa0[1]) * sc)); \
	float t2 = FZF(FZFIN(fd1[0]) OP FZFIN(FZFIN(fa1[0]) * sc)), t3 = FZF(FZFIN(fd1[1]) OP FZFIN(FZFIN(fa1[1]) * sc)); \
	fd0[0] = t0; fd0[1] = t1; fd1[0] = t2; fd1[1] = t3; \
}
RECOMP_DEF_PS_BIN2(PS_VADD2, +)
RECOMP_DEF_PS_BIN2(PS_VSUB2, -)
RECOMP_DEF_PS_BIN2(PS_VMUL2, *)
RECOMP_DEF_PS_BIN4(PS_VADD4, +)
RECOMP_DEF_PS_BIN4(PS_VSUB4, -)
RECOMP_DEF_PS_BIN4(PS_VMUL4, *)
RECOMP_DEF_PS_MLA2(PS_VMLA2, +)
RECOMP_DEF_PS_MLA2(PS_VMLS2, -)
RECOMP_DEF_PS_MLA4(PS_VMLA4, +)
RECOMP_DEF_PS_MLA4(PS_VMLS4, -)
RECOMP_DEF_PS_MULS2(PS_VMUL_S2_0, 0)
RECOMP_DEF_PS_MULS2(PS_VMUL_S2_1, 1)
RECOMP_DEF_PS_MULS4(PS_VMUL_S4_0, 0)
RECOMP_DEF_PS_MULS4(PS_VMUL_S4_1, 1)
RECOMP_DEF_PS_MLAS2(PS_VMLA_S2_0, 0, +)
RECOMP_DEF_PS_MLAS2(PS_VMLA_S2_1, 1, +)
RECOMP_DEF_PS_MLAS2(PS_VMLS_S2_0, 0, -)
RECOMP_DEF_PS_MLAS2(PS_VMLS_S2_1, 1, -)
RECOMP_DEF_PS_MLAS4(PS_VMLA_S4_0, 0, +)
RECOMP_DEF_PS_MLAS4(PS_VMLA_S4_1, 1, +)
RECOMP_DEF_PS_MLAS4(PS_VMLS_S4_0, 0, -)
RECOMP_DEF_PS_MLAS4(PS_VMLS_S4_1, 1, -)
#endif
static inline float B2F(uint32_t b) { float x; memcpy(&x, &b, 4); return x; }
static inline uint32_t F2B(float x) { uint32_t b; memcpy(&b, &x, 4); return b; }
/* VRSQRTE.F32: the ARMv7 ARM's FPRSqrtEstimate (bit-exact) */
static inline uint32_t RSQRTE_F32(uint32_t b) {
	uint32_t sign = b & 0x80000000u, exp = (b >> 23) & 0xff, frac = b & 0x7fffff;
	if (exp == 0xff && frac) return NAN_PASS(b);               /* NaN */
	if (exp == 0) return sign | 0x7f800000u;                    /* zero, flushed denormal: inf */
	if (sign) return NAN_NEW();                                 /* negative: default NaN */
	if (exp == 0xff) return 0;                                  /* +inf: +0 */
	double a;   /* the operand's significand scaled into [0.25, 1) by the exponent's parity */
	uint64_t frac64 = (uint64_t)frac << 29;
	uint64_t bits = ((exp & 1) ? 0x3fd0000000000000ull : 0x3fe0000000000000ull) | frac64;
	memcpy(&a, &bits, 8);
	double r;
	if (a < 0.5) { double q = (double)(int)(a * 512.0); r = 1.0 / sqrt((q + 0.5) / 512.0); }
	else { double q = (double)(int)(a * 256.0); r = 1.0 / sqrt((q + 0.5) / 256.0); }
	uint32_t e = (uint32_t)(int)(256.0 * r + 0.5);              /* 256..511 */
	uint32_t result_exp = (380 - exp) / 2;
	return (result_exp << 23) | ((e & 0xff) << 15);
}
/* VRSQRTS.F32: (3 - a*b) / 2, inf*0 gives 1.5 */
static inline float RSQRTS_F32(float a, float b) {
	a = FZF(a); b = FZF(b);
	if ((isinf(a) && b == 0) || (isinf(b) && a == 0)) return 1.5f;
	return FZF(FZF(3.0f - FZF(a * b)) / 2.0f);
}
/* thread-local storage: TPIDRURO (mrc p15, 0, rX, c13, c0, 3), set per guest thread by the host */
#if !defined(RECOMP_NO_TLS)
extern __thread uint32_t recomp_tpidruro;
#endif
/* IEEE half precision (FPSCR.AHP = 0): to single exactly; from single rounding to nearest even,
 * overflow to infinity; a NaN becomes the default NaN either way (the console runs FPSCR.DN = 1,
 * and NEON always does: insnsweep.py found the payload carried through) */
static inline uint32_t H2F(uint16_t h) {
	uint32_t sign = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 31, m = h & 0x3ff;
	if (e == 31) return m ? NAN_HALF(m) : sign | 0x7f800000u;
	if (e == 0) {
		if (!m) return sign;
		while (!(m & 0x400)) { m <<= 1; e--; }   /* subnormal half: normalise */
		m &= 0x3ff; e++;
	}
	return sign | ((e + 112) << 23) | (m << 13);
}
static inline uint16_t F2H(uint32_t f) {
	uint32_t sign = (f >> 16) & 0x8000, e = (f >> 23) & 0xff, m = f & 0x7fffff;
	if (e == 0xff) return m ? 0x7e00 : (uint16_t)(sign | 0x7c00);
	int ne = (int)e - 112;
	if (ne >= 31) return (uint16_t)(sign | 0x7c00);
	if (ne <= 0) {                                /* subnormal or zero half */
		if (ne < -10) return (uint16_t)sign;
		m |= 0x800000;
		uint32_t shift = (uint32_t)(14 - ne), hm = m >> shift, rem = m & ((1u << shift) - 1), half = 1u << (shift - 1);
		if (rem > half || (rem == half && (hm & 1))) hm++;
		return (uint16_t)(sign | hm);
	}
	uint32_t hm = m >> 13, rem = m & 0x1fff;
	uint32_t r = sign | ((uint32_t)ne << 10) | hm;
	if (rem > 0x1000 || (rem == 0x1000 && (hm & 1))) r++;   /* may carry into the exponent: correct */
	return (uint16_t)r;
}
/* VRECPE.F32: the ARMv7 ARM's FPRecipEstimate (a 9-bit table-free estimate, bit-exact) */
static inline uint32_t RECPE_F32(uint32_t b) {
	uint32_t sign = b & 0x80000000u, exp = (b >> 23) & 0xff, frac = b & 0x7fffff;
	if (exp == 0xff && frac) return NAN_PASS(b);               /* NaN -> default NaN */
	if (exp == 0) return sign | 0x7f800000u;                    /* zero, flushed denormal -> inf */
	if (exp == 0xff) return sign;                               /* inf -> zero */
	if (exp >= 253) return sign;                                /* |x| >= 2^126 -> zero (flushed) */
	uint32_t q = 256 + (frac >> 15);                            /* a = q/512 in [0.5, 1) */
	double r = 1.0 / (((double)q + 0.5) / 512.0);
	uint32_t e = (uint32_t)(256.0 * r + 0.5);                   /* estimate = e/256 in [1, 2) */
	return sign | ((253 - exp) << 23) | ((e & 0xff) << 15);
}
/* VRECPS.F32: 2 - a*b, two roundings, inf*0 gives 2 */
static inline float RECPS_F32(float a, float b) {
	a = FZF(a); b = FZF(b);
	if ((isinf(a) && b == 0) || (isinf(b) && a == 0)) return 2.0f;
	return FZF(2.0f - FZF(a * b));
}
/* NEON sub-lanes: byte b (0..3) and halfword h (0..1) of a 32-bit word, and the words packed back
 * from elements (each truncated to its width); recomp.py's narrow-lane emitter computes every
 * element of a result as a uint32_t and packs them per word */
#define LANE8(w, b) ((uint32_t)(uint8_t)((w) >> (8 * (b))))
#define LANE16(w, h) ((uint32_t)(uint16_t)((w) >> (16 * (h))))
#define PACK8(a, b, c, d) ((uint32_t)(uint8_t)(a) | (uint32_t)(uint8_t)(b) << 8 | (uint32_t)(uint8_t)(c) << 16 | (uint32_t)(uint8_t)(d) << 24)
#define PACK16(a, b) ((uint32_t)(uint16_t)(a) | (uint32_t)(uint16_t)(b) << 16)
/* saturation to a bits-wide signed/unsigned integer (vqadd/vqsub/vqshl; the Q flag isn't modelled) */
static inline int64_t SATS(int64_t v, int bits) { int64_t mx = ((int64_t)1 << (bits - 1)) - 1; return v > mx ? mx : v < -mx - 1 ? -mx - 1 : v; }
static inline uint64_t SATU(int64_t v, int bits) { int64_t mx = ((int64_t)1 << bits) - 1; return v < 0 ? 0 : v > mx ? (uint64_t)mx : (uint64_t)v; }
/* VFP arithmetic with FPSCR.DN (RunFast, as the console runs): a NaN result is the default NaN. arm64 hosts do that
 * in hardware (recomp_runfast sets FPCR.DN); x86 has no such mode and makes its own (0xffc00000 for 0/0), so there
 * the result is replaced (isacover found vdiv.f32 s3, s3, s3 differing on x86) */
#if defined(__aarch64__)
#define DNS(x) NANCHK(x)
#define DND(x) NANCHKD(x)
#else
static inline float DNS(float x) { return x != x ? B2F(0x7fc00000u) : x; }
static inline double DND(double x) { if (x != x) { uint64_t b = 0x7ff8000000000000ull; memcpy(&x, &b, 8); } return x; }
#endif
/* The scalar VFP arithmetic, compares and conversions between precisions (recomp.py). The Vita runs them in RunFast: FPSCR.FZ
 * makes a denormal operand or result zero of its sign. The PC gets that from MXCSR's DAZ|FTZ (main.c recomp_runfast), so there
 * these are the plain expressions they always were. The Wii U's 750 has no flush for operands (2026-12-03, ppcsweep.py, the
 * translations run on a PowerPC against the ARM originals: every one of these differed -- vcmp of a denormal against 0 said
 * "greater" where the Vita says "equal", 0/denormal gave a number where the Vita gives infinity -- and God of War II's Kratos
 * couldn't dig his blades into a wall the PC and the Vita climb down). There each is a call to a function that flushes its
 * operands and its result: smaller than the flush written out at each of the game's ~32000 sites (the RPX's ~32 MB limit) */
#if defined(__WIIU__) && !defined(RECOMP_NO_SCALAR_FZ)
static inline float FZS(float x) { return __builtin_fabsf(x) < 1.17549435e-38f ? (x < 0.0f ? -0.0f : x > 0.0f ? 0.0f : x) : x; }
static inline double FZD(double x) { return __builtin_fabs(x) < 2.2250738585072014e-308 ? (x < 0.0 ? -0.0 : x > 0.0 ? 0.0 : x) : x; }
#define RECOMP_FZ_FN static __attribute__((noinline, unused))
RECOMP_FZ_FN float recomp_fadd_s(float a, float b) { return DNS(FZS(FZS(a) + FZS(b))); }
RECOMP_FZ_FN float recomp_fsub_s(float a, float b) { return DNS(FZS(FZS(a) - FZS(b))); }
RECOMP_FZ_FN float recomp_fmul_s(float a, float b) { return DNS(FZS(FZS(a) * FZS(b))); }
RECOMP_FZ_FN float recomp_fdiv_s(float a, float b) { return DNS(FZS(FZS(a) / FZS(b))); }
RECOMP_FZ_FN float recomp_fsqrt_s(float a) { return DNS(sqrtf(FZS(a))); }
RECOMP_FZ_FN float recomp_fmac_s(float d, float a, float b, int nd, int np) {   /* the product rounded and flushed, then the sum */
	float p = FZS(FZS(a) * FZS(b)); d = FZS(d);
	return DNS(FZS((nd ? -d : d) + (np ? -p : p)));
}
RECOMP_FZ_FN double recomp_fadd_d(double a, double b) { return DND(FZD(FZD(a) + FZD(b))); }
RECOMP_FZ_FN double recomp_fsub_d(double a, double b) { return DND(FZD(FZD(a) - FZD(b))); }
RECOMP_FZ_FN double recomp_fmul_d(double a, double b) { return DND(FZD(FZD(a) * FZD(b))); }
RECOMP_FZ_FN double recomp_fdiv_d(double a, double b) { return DND(FZD(FZD(a) / FZD(b))); }
RECOMP_FZ_FN double recomp_fsqrt_d(double a) { return DND(sqrt(FZD(a))); }
RECOMP_FZ_FN double recomp_fmac_d(double d, double a, double b, int nd, int np) {
	double p = FZD(FZD(a) * FZD(b)); d = FZD(d);
	return DND(FZD((nd ? -d : d) + (np ? -p : p)));
}
#define VFADD_S(a, b) recomp_fadd_s((a), (b))
#define VFSUB_S(a, b) recomp_fsub_s((a), (b))
#define VFMUL_S(a, b) recomp_fmul_s((a), (b))
#define VFDIV_S(a, b) recomp_fdiv_s((a), (b))
#define VFSQRT_S(a) recomp_fsqrt_s(a)
#define VFMAC_S(d, a, b, nd, np) recomp_fmac_s((d), (a), (b), (nd), (np))
#define VFADD_D(a, b) recomp_fadd_d((a), (b))
#define VFSUB_D(a, b) recomp_fsub_d((a), (b))
#define VFMUL_D(a, b) recomp_fmul_d((a), (b))
#define VFDIV_D(a, b) recomp_fdiv_d((a), (b))
#define VFSQRT_D(a) recomp_fsqrt_d(a)
#define VFMAC_D(d, a, b, nd, np) recomp_fmac_d((d), (a), (b), (nd), (np))
#else
#define FZS(x) (x)
#define FZD(x) (x)
#define VFADD_S(a, b) DNS((a) + (b))
#define VFSUB_S(a, b) DNS((a) - (b))
#define VFMUL_S(a, b) DNS((a) * (b))
#define VFDIV_S(a, b) DNS((a) / (b))
#define VFSQRT_S(a) DNS(sqrtf(a))
#define VFADD_D(a, b) DND((a) + (b))
#define VFSUB_D(a, b) DND((a) - (b))
#define VFMUL_D(a, b) DND((a) * (b))
#define VFDIV_D(a, b) DND((a) / (b))
#define VFSQRT_D(a) DND(sqrt(a))
/* (d + a*b, d - a*b, -d - a*b, -d + a*b: as the expressions written before, x - y being x + -y exactly) */
#define VFMAC_S(d, a, b, nd, np) DNS(((nd) ? -(d) : (d)) + ((np) ? -((a) * (b)) : (a) * (b)))
#define VFMAC_D(d, a, b, nd, np) DND(((nd) ? -(d) : (d)) + ((np) ? -((a) * (b)) : (a) * (b)))
#endif
/* the rounding shifts by register (VRSHL / VQRSHL): the shift the signed low byte, left as VSHL, right rounded
 * (floor((v + 2^(n-1)) / 2^n), in infinite precision; __int128 for the 64-bit elements) */
#ifdef __SIZEOF_INT128__
static inline uint64_t RSHL_U(uint64_t v, int sh, int bits) {
	if (sh >= 0) return sh >= bits ? 0 : (bits == 64 ? v << sh : (v << sh) & ((1ull << bits) - 1));
	int n = -sh; if (n > bits) return 0;
	return (uint64_t)(((unsigned __int128)v + ((unsigned __int128)1 << (n - 1))) >> n);
}
static inline int64_t RSHL_S(int64_t v, int sh, int bits) {
	if (sh >= 0) return sh >= bits ? 0 : (int64_t)((uint64_t)v << sh);
	int n = -sh; if (n > bits) return 0;
	return (int64_t)(((__int128)v + ((__int128)1 << (n - 1))) >> n);
}
#else
/* (no __int128, a 32-bit host: the same floor((v + 2^(n-1)) / 2^n), as the truncating shift plus the last bit shifted
 * out -- exact for n in 1..64, which can't overflow) */
static inline uint64_t RSHL_U(uint64_t v, int sh, int bits) {
	if (sh >= 0) return sh >= bits ? 0 : (bits == 64 ? v << sh : (v << sh) & ((1ull << bits) - 1));
	int n = -sh; if (n > bits) return 0;
	return n >= 64 ? v >> 63 : (v >> n) + ((v >> (n - 1)) & 1);
}
static inline int64_t RSHL_S(int64_t v, int sh, int bits) {
	if (sh >= 0) return sh >= bits ? 0 : (int64_t)((uint64_t)v << sh);
	int n = -sh; if (n > bits) return 0;
	return n >= 64 ? 0 : (v >> n) + ((v >> (n - 1)) & 1);
}
#endif
/* count leading sign bits (VCLS): the bits after the sign bit equal to it, in a bits-wide element */
static inline uint32_t CLS(int64_t v, int bits) { uint64_t y = (uint64_t)(v < 0 ? ~v : v) & (bits == 64 ? ~0ull : (1ull << bits) - 1); int n = 0; while (n < bits && !(y >> (bits - 1 - n) & 1)) n++; return (uint32_t)(n - 1); }
/* 64-bit saturating add and subtract (VQADD / VQSUB .s64 .u64) */
static inline int64_t QADDS64(int64_t a, int64_t b) { int64_t r; return __builtin_add_overflow(a, b, &r) ? (b > 0 ? INT64_MAX : INT64_MIN) : r; }
static inline int64_t QSUBS64(int64_t a, int64_t b) { int64_t r; return __builtin_sub_overflow(a, b, &r) ? (b < 0 ? INT64_MAX : INT64_MIN) : r; }
static inline uint64_t SATU64U(uint64_t v, int bits) { uint64_t mx = bits >= 64 ? ~0ull : (1ull << bits) - 1; return v > mx ? mx : v; }   /* (unsigned in, unsigned out) */
/* VQDMULL / VQDMLAL / VQDMLSL: twice a product of two bits-wide signed elements, saturated to 2 * bits (only
 * MIN * MIN overflows), and the saturating accumulate into a 2 * bits element */
static inline int64_t QDMULL(int64_t p, int bits) { return bits >= 32 ? (p > (INT64_MAX >> 1) ? INT64_MAX : 2 * p) : SATS(2 * p, 2 * bits); }
static inline int64_t QACC(int64_t d, int64_t x, int sgn, int bits) {
	if (bits < 32) return SATS((int64_t)(int32_t)d + (sgn > 0 ? x : -x), 2 * bits);
	int64_t r; int o = sgn > 0 ? __builtin_add_overflow(d, x, &r) : __builtin_sub_overflow(d, x, &r);
	return o ? ((sgn > 0) == (x > 0) ? INT64_MAX : INT64_MIN) : r;
}
/* VSHL/VQSHL by register: the shift is the signed low byte of the other operand's element, negative
 * shifts right (logical/arithmetic by sign), results truncated or saturated to the element */
static inline uint32_t SHLR_U(uint32_t v, int sh, int bits) { return sh >= bits || sh <= -bits ? 0 : sh >= 0 ? v << sh : v >> -sh; }
static inline uint32_t SHLR_S(int32_t v, int sh, int bits) { return sh >= bits ? 0 : sh <= -bits ? (uint32_t)(v >> 31) : sh >= 0 ? (uint32_t)v << sh : (uint32_t)(v >> -sh); }
static inline uint64_t QSHLU(uint64_t v, int sh, int bits) {
	uint64_t mx = bits == 64 ? ~0ull : (1ull << bits) - 1;
	if (sh <= -64) return 0;
	if (sh < 0) return v >> -sh;
	if (sh >= 64) return v ? mx : 0;
	return v > (mx >> sh) ? mx : v << sh;
}
static inline int64_t QSHLS(int64_t v, int sh, int bits) {
	int64_t mx = bits == 64 ? INT64_MAX : ((int64_t)1 << (bits - 1)) - 1, mn = -mx - 1;
	if (sh <= -64) return v < 0 ? -1 : 0;
	if (sh < 0) return v >> -sh;
	if (sh >= bits) return v > 0 ? mx : v < 0 ? mn : 0;   /* (below that, mn >> sh is exact) */
	return v > (mx >> sh) ? mx : v < (mn >> sh) ? mn : (int64_t)((uint64_t)v << sh);
}
/* rounding shift right by 1..64 (vrshr/vrsra/vraddhn's RoundingShiftRight: floor((v + 2^(n-1)) / 2^n)
 * in infinite precision, which is the truncating shift plus the last bit shifted out) */
static inline uint64_t RSHR64_U(uint64_t v, int n) { return n >= 64 ? v >> 63 : (v >> n) + ((v >> (n - 1)) & 1); }
static inline int64_t RSHR64_S(int64_t v, int n) { return n >= 64 ? 0 : (v >> n) + ((v >> (n - 1)) & 1); }
/* NEON VMAX/VMIN.F32 (FPMax/FPMin with the standard FPSCR): any NaN gives the default NaN; equal
 * values (the two zeros) take the sign that wins (+0 for max, -0 for min); denormals flushed */
static inline uint32_t FMAX_F32(uint32_t a, uint32_t b) {
	float x = FZF(B2F(a)), y = FZF(B2F(b));
	if (x != x || y != y) return NAN_PASS(x != x ? F2B(x) : F2B(y));
	if (x == y) return F2B(x) & F2B(y);
	return F2B(x > y ? x : y);
}
static inline uint32_t FMIN_F32(uint32_t a, uint32_t b) {
	float x = FZF(B2F(a)), y = FZF(B2F(b));
	if (x != x || y != y) return NAN_PASS(x != x ? F2B(x) : F2B(y));
	if (x == y) return F2B(x) | F2B(y);
	return F2B(x < y ? x : y);
}
/* NEON element copies between the d registers and a buffer, as recomp.py emits them: the name says the direction and the
 * element size in bytes, and they keep memcpy's three arguments (dst, src, bytes) and its name inside theirs, so
 * reg_locals' span finder (_vfp_spans) reads them as it reads memcpy. A register operand is &d[k], or a byte offset into
 * it, ((uint8_t *)&d[k]) + o.
 *   VG<e>memcpy(buf, reg, n)  the registers' elements into buf, each in the host's order (a C array of e-byte elements)
 *   VP<e>memcpy(reg, buf, n)  back
 *   VPL<e>memcpy(reg, mem, n) elements stored little-endian (guest memory, or bytes read from it) into the registers
 *   VGL<e>memcpy(mem, reg, n) the registers' elements out little-endian
 * On a little-endian host every form is memcpy: the register file's bytes already are the Vita's. On a big-endian host a
 * d register is a host uint64_t whose element j is bits [8ej, 8e(j+1)) (as the shifts elsewhere in the generated code
 * read it), so the copies go element by element through those bits. RECOMP_VALUE_LANES takes that path on any host (it
 * must give the memcpy results on a little-endian one: a check of the helpers, not of the element sizes) */
#if RECOMP_HOST_BE || defined(RECOMP_VALUE_LANES)
static inline uint64_t *recomp_vbase(const void *reg, unsigned *o) { const uintptr_t p = (uintptr_t)reg; *o = (unsigned)(p & 7); return (uint64_t *)(p & ~(uintptr_t)7); }
static inline uint64_t recomp_vget1(const uint64_t *b, unsigned pos, unsigned e) {
	if (e == 8) return b[pos >> 3];
	return (b[pos >> 3] >> (8 * (pos & 7))) & ((1ull << (8 * e)) - 1);
}
static inline void recomp_vput1(uint64_t *b, unsigned pos, unsigned e, uint64_t v) {
	if (e == 8) { b[pos >> 3] = v; return; }
	const unsigned sh = 8 * (pos & 7); const uint64_t m = ((1ull << (8 * e)) - 1) << sh;
	b[pos >> 3] = (b[pos >> 3] & ~m) | ((v << sh) & m);
}
static inline uint64_t recomp_nload(const uint8_t *p, unsigned e) {   /* an e-byte element in the host's order */
	switch (e) { case 1: return *p; case 2: { uint16_t v; memcpy(&v, p, 2); return v; } case 4: { uint32_t v; memcpy(&v, p, 4); return v; } default: { uint64_t v; memcpy(&v, p, 8); return v; } }
}
static inline void recomp_nstore(uint8_t *p, unsigned e, uint64_t x) {
	switch (e) { case 1: *p = (uint8_t)x; break; case 2: { uint16_t v = (uint16_t)x; memcpy(p, &v, 2); } break; case 4: { uint32_t v = (uint32_t)x; memcpy(p, &v, 4); } break; default: memcpy(p, &x, 8); }
}
static inline uint64_t recomp_lload(const uint8_t *p, unsigned e) { uint64_t v = 0; for (unsigned k = 0; k < e; k++) v |= (uint64_t)p[k] << (8 * k); return v; }
static inline void recomp_lstore(uint8_t *p, unsigned e, uint64_t v) { for (unsigned k = 0; k < e; k++) p[k] = (uint8_t)(v >> (8 * k)); }
static inline void recomp_vg(void *dst, const void *reg, unsigned n, unsigned e, int le) {
	unsigned o; const uint64_t *b = recomp_vbase(reg, &o);
	for (unsigned i = 0; i < n; i += e) { const uint64_t v = recomp_vget1(b, o + i, e); if (le) recomp_lstore((uint8_t *)dst + i, e, v); else recomp_nstore((uint8_t *)dst + i, e, v); }
}
static inline void recomp_vp(void *reg, const void *src, unsigned n, unsigned e, int le) {
	unsigned o; uint64_t *b = recomp_vbase(reg, &o);
	for (unsigned i = 0; i < n; i += e) recomp_vput1(b, o + i, e, le ? recomp_lload((const uint8_t *)src + i, e) : recomp_nload((const uint8_t *)src + i, e));
}
#define VG1memcpy(d, s, n) recomp_vg((d), (s), (n), 1, 0)
#define VG2memcpy(d, s, n) recomp_vg((d), (s), (n), 2, 0)
#define VG4memcpy(d, s, n) recomp_vg((d), (s), (n), 4, 0)
#define VG8memcpy(d, s, n) recomp_vg((d), (s), (n), 8, 0)
#define VP1memcpy(d, s, n) recomp_vp((d), (s), (n), 1, 0)
#define VP2memcpy(d, s, n) recomp_vp((d), (s), (n), 2, 0)
#define VP4memcpy(d, s, n) recomp_vp((d), (s), (n), 4, 0)
#define VP8memcpy(d, s, n) recomp_vp((d), (s), (n), 8, 0)
#define VGL1memcpy(d, s, n) recomp_vg((d), (s), (n), 1, 1)
#define VGL2memcpy(d, s, n) recomp_vg((d), (s), (n), 2, 1)
#define VGL4memcpy(d, s, n) recomp_vg((d), (s), (n), 4, 1)
#define VGL8memcpy(d, s, n) recomp_vg((d), (s), (n), 8, 1)
#define VPL1memcpy(d, s, n) recomp_vp((d), (s), (n), 1, 1)
#define VPL2memcpy(d, s, n) recomp_vp((d), (s), (n), 2, 1)
#define VPL4memcpy(d, s, n) recomp_vp((d), (s), (n), 4, 1)
#define VPL8memcpy(d, s, n) recomp_vp((d), (s), (n), 8, 1)
#else
#define VG1memcpy memcpy
#define VG2memcpy memcpy
#define VG4memcpy memcpy
#define VG8memcpy memcpy
#define VP1memcpy memcpy
#define VP2memcpy memcpy
#define VP4memcpy memcpy
#define VP8memcpy memcpy
#define VGL1memcpy memcpy
#define VGL2memcpy memcpy
#define VGL4memcpy memcpy
#define VGL8memcpy memcpy
#define VPL1memcpy memcpy
#define VPL2memcpy memcpy
#define VPL4memcpy memcpy
#define VPL8memcpy memcpy
#endif
/* RBIT: the 32 bits reversed */
static inline uint32_t RBIT(uint32_t v) {
	v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
	v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
	v = ((v >> 4) & 0x0f0f0f0fu) | ((v & 0x0f0f0f0fu) << 4);
	return __builtin_bswap32(v);
}
/* -DRECOMP_TRACE: every guest instruction reports the state before it runs (difftest's lockstep mode) */
#ifdef RECOMP_TRACE
extern void recomp_trace(Cpu *c, uint32_t addr);
/* (registers kept as locals, recomp.py's REG_LOCALS: written back first, so the tracer sees them) */
#ifndef RECOMP_TR_SYNC
#define RECOMP_TR_SYNC
#endif
#define TR(a) do { RECOMP_TR_SYNC recomp_trace(c, a); } while (0)
#else
#define TR(a) ((void)0)
#endif
/* -DRECOMP_VERIFY: every function entry reports itself (the host's in-place checker, which runs
 * sampled calls both natively and as the original code in Unicorn, from the game's real state) */
#if defined(RECOMP_FPROF) && !defined(RECOMP_VERIFY)
/* -DRECOMP_FPROF (the Wii U's build, 2026-12-01): each function names itself in its Cpu on entry, and its caller again when it
 * returns (a cleanup on a local: every return, whichever), so a thread sampling the game's main Cpu sees the innermost guest
 * function at that moment (runtime/platform/wiiu/stubs.c's profiler). Two stores and a load a call */
typedef struct { Cpu *c; uint32_t prev; } RecompProfFrame;
#if defined(__powerpc__)
_Static_assert(__builtin_offsetof(Cpu, prof_fn) == 352, "ppc_emit.py stores to Cpu.prof_fn at 352");
#endif
static inline void recomp_prof_leave(RecompProfFrame *f) { f->c->prof_fn = f->prev; }
#define ENTER(c, a) RecompProfFrame recomp_pf_ __attribute__((cleanup(recomp_prof_leave))) = { (c), (c)->prof_fn }; (c)->prof_fn = (a)
#elif defined(RECOMP_VERIFY)
extern void recomp_enter(Cpu *c, uint32_t addr);
#define ENTER(c, a) recomp_enter(c, a)
#else
#define ENTER(c, a) ((void)0)
#endif
#define UNIMPL(c, a) do { recomp_unimplemented(c, a); return; } while (0)
#endif
