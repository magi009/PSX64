/*
 * dynarec.h - Recompilador dinámico R3000A (PS1) -> VR4300 (N64).
 *
 * Traduce bloques de código PS1 (hasta un salto + su delay slot) a código
 * MIPS nativo de la N64 y los guarda en una caché. Las instrucciones
 * comunes (aritmética, lógica, cargas/escrituras en RAM, saltos) se
 * generan en línea; las raras (COP0, GTE, LWL/LWR, SYSCALL...) llaman al
 * intérprete para esa instrucción sola.
 *
 * Los registros de la PS1 viven en la estructura del CPU (s0 apunta a
 * ella). Es un diseño simple que ya elimina el costo de decodificar cada
 * instrucción; la asignación de registros llega en una versión posterior.
 */
#ifndef PSX_DYNAREC_H
#define PSX_DYNAREC_H

#include <stdint.h>
#include <stdbool.h>
#include "cpu.h"

#define DR_CODE_SIZE     (1024u * 1024u)   /* código generado */
#define DR_HASH_BITS     14
#define DR_HASH_SIZE     (1u << DR_HASH_BITS)
#define DR_MAX_BLOCKS    16384
#define DR_MAX_INSNS     64                /* instrucciones PS1 por bloque */
#define DR_NUM_PAGES     (PSX_RAM_SIZE >> PSX_CODE_PAGE_SHIFT)

/* Helpers que el código generado llama (índices) */
enum {
    DRH_LB, DRH_LBU, DRH_LH, DRH_LHU, DRH_LW,
    DRH_SB, DRH_SH, DRH_SW,
    DRH_INTERP, DRH_DIV, DRH_DIVU, DRH_OVF,
    DRH_COUNT
};

typedef struct {
    uint32_t pc;          /* dirección PS1 del bloque (0xFFFFFFFF = libre) */
    uint32_t code_off;    /* desplazamiento en el buffer de código */
    uint16_t ninsns;      /* instrucciones PS1 cubiertas */
    uint16_t flags;
    uint32_t hash_slot;
    int32_t  page_next[2];/* lista enlazada por página de RAM */
    uint16_t page[2];
} dr_block_t;

#define DRB_INTERP 1      /* no compilable: se interpreta */
#define DRB_RAM    2      /* el bloque está en RAM (puede invalidarse) */

/* Direcciones tal como las ve el código generado. En la N64 son punteros
 * reales; en las pruebas del PC son direcciones simuladas. */
typedef struct {
    uint32_t ram;
    uint32_t code_page;
    uint32_t code;
    uint32_t helper[DRH_COUNT];
} dr_target_t;

typedef struct psx_dynarec dr_t;
typedef void (*dr_call_fn)(dr_t *dr, uint32_t target_addr);

struct psx_dynarec {
    psx_cpu_t *cpu;
    psx_bus_t *bus;

    uint8_t  *code;          /* buffer de código (memoria del host) */
    uint32_t  code_used;
    dr_target_t tgt;
    bool big_endian;         /* el host es big-endian (N64) */

    int32_t  hash[DR_HASH_SIZE];        /* índice de bloque o -1 */
    dr_block_t blocks[DR_MAX_BLOCKS];
    uint32_t nblocks;
    int32_t  page_head[DR_NUM_PAGES];
    uint8_t  code_page[DR_NUM_PAGES];
    bool     flush_pending;

    dr_call_fn call;         /* cómo ejecutar un bloque (nativo o simulado) */

    /* Estadísticas */
    uint32_t stat_compiled, stat_invalidated, stat_flushes, stat_interp_blocks;
    uint64_t stat_block_runs;
};

bool dr_init(dr_t *dr, psx_cpu_t *cpu);
void dr_free(dr_t *dr);
void dr_flush(dr_t *dr);
void dr_run(dr_t *dr, uint32_t cycles);

/* Helpers (expuestos para el simulador de pruebas) */
typedef uint32_t (*dr_helper_fn)(psx_cpu_t *c, uint32_t a1, uint32_t a2, uint32_t a3);
extern const dr_helper_fn dr_helpers[DRH_COUNT];

#endif
