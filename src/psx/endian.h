/*
 * endian.h - Acceso a memoria PSX (little-endian) desde un host de cualquier
 * endianness.
 *
 * La memoria se guarda como palabras de 32 bits en orden NATIVO del host.
 * En un host big-endian (N64 / VR4300) los accesos de 8 y 16 bits se
 * corrigen con XOR sobre la dirección, que es mucho más rápido que
 * hacer byteswap en cada lectura de 32 bits (la más frecuente).
 */
#ifndef PSX_ENDIAN_H
#define PSX_ENDIAN_H

#include <stdint.h>
#include <stddef.h>

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#define PSX_HOST_BE 1
#define PSX_BX 3u
#define PSX_HX 2u
#else
#define PSX_HOST_BE 0
#define PSX_BX 0u
#define PSX_HX 0u
#endif

typedef uint16_t u16a __attribute__((may_alias));
typedef uint32_t u32a __attribute__((may_alias));

/* off debe estar alineado a 4 */
static inline uint32_t mem_r32(const uint8_t *m, uint32_t off) { return *(const u32a *)(m + off); }
static inline void mem_w32(uint8_t *m, uint32_t off, uint32_t v) { *(u32a *)(m + off) = v; }
/* off debe estar alineado a 2 */
static inline uint16_t mem_r16(const uint8_t *m, uint32_t off) { return *(const u16a *)(m + (off ^ PSX_HX)); }
static inline void mem_w16(uint8_t *m, uint32_t off, uint16_t v) { *(u16a *)(m + (off ^ PSX_HX)) = v; }
static inline uint8_t mem_r8(const uint8_t *m, uint32_t off) { return m[off ^ PSX_BX]; }
static inline void mem_w8(uint8_t *m, uint32_t off, uint8_t v) { m[off ^ PSX_BX] = v; }

/* Convierte un bloque recién leído de archivo (bytes little-endian) al
 * formato interno de palabras nativas. size múltiplo de 4. */
static inline void mem_fix_loaded(uint8_t *m, size_t size)
{
#if PSX_HOST_BE
    for (size_t i = 0; i + 3 < size; i += 4) {
        uint8_t a = m[i], b = m[i + 1];
        m[i] = m[i + 3]; m[i + 1] = m[i + 2];
        m[i + 2] = b; m[i + 3] = a;
    }
#else
    (void)m; (void)size;
#endif
}

#endif
