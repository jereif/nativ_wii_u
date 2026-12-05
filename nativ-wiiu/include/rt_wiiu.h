#ifndef RT_WIIU_H
#define RT_WIIU_H

#include <stdint.h>
#include <stddef.h>

/*
 * Capa de compatibilidad de Project Nativ para Wii U (PowerPC Big-Endian).
 *
 * Diferencias clave frente a PC (nativ/recompiler/rt.h):
 * 1. Endianness: Vita es Little-Endian, Wii U es Big-Endian.
 *    Toda lectura/escritura a memoria guest usa __builtin_bswap*.
 * 2. Memoria: En Wii U (~1 GB usable) no se reservan 4 GiB planos.
 *    Las direcciones guest de 32 bits se traducen por tabla de segmentos.
 */

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define BSWAP16(x) __builtin_bswap16((uint16_t)(x))
#define BSWAP32(x) __builtin_bswap32((uint32_t)(x))
#define BSWAP64(x) __builtin_bswap64((uint64_t)(x))
#else
#define BSWAP16(x) ((uint16_t)(x))
#define BSWAP32(x) ((uint32_t)(x))
#define BSWAP64(x) ((uint64_t)(x))
#endif

typedef struct Cpu {
    uint32_t r[16];     /* r0..r12, sp (r13), lr (r14), pc (r15) */
    uint32_t cpsr;
    uint32_t fpscr;
    uint32_t tpidruro;
    union {
        uint64_t d[32];
        uint32_t s[64];
        float    f[64];
    } vfp;
} Cpu;

/* Traducción de dirección virtual de Vita -> puntero en RAM de Wii U */
void *vita_mem_translate(uint32_t vaddr);
int   vita_mem_map_segment(uint32_t vaddr, uint32_t size, void *host_ptr);
void  vita_mem_init(void);
void  vita_mem_shutdown(void);

/* Accesos a memoria guest con conversión Little-Endian <-> Big-Endian */
static inline uint8_t mem_r8(uint32_t va) {
    return *(const volatile uint8_t *)vita_mem_translate(va);
}

static inline uint16_t mem_r16(uint32_t va) {
    uint16_t v = *(const volatile uint16_t *)vita_mem_translate(va);
    return BSWAP16(v);
}

static inline uint32_t mem_r32(uint32_t va) {
    uint32_t v = *(const volatile uint32_t *)vita_mem_translate(va);
    return BSWAP32(v);
}

static inline uint64_t mem_r64(uint32_t va) {
    uint64_t v = *(const volatile uint64_t *)vita_mem_translate(va);
    return BSWAP64(v);
}

static inline void mem_w8(uint32_t va, uint8_t val) {
    *(volatile uint8_t *)vita_mem_translate(va) = val;
}

static inline void mem_w16(uint32_t va, uint16_t val) {
    *(volatile uint16_t *)vita_mem_translate(va) = BSWAP16(val);
}

static inline void mem_w32(uint32_t va, uint32_t val) {
    *(volatile uint32_t *)vita_mem_translate(va) = BSWAP32(val);
}

static inline void mem_w64(uint32_t va, uint64_t val) {
    *(volatile uint64_t *)vita_mem_translate(va) = BSWAP64(val);
}

#endif /* RT_WIIU_H */
