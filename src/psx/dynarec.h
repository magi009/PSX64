/*
 * dynarec.h - Recompilador dinámico R3000A (PS1) -> VR4300 (N64).
 *
 * Traduce bloques de código PS1 (hasta un salto + su delay slot) a código
 * MIPS nativo de la N64. Versión 2:
 *   - Encadenado: los bloques saltan directamente al siguiente a través de
 *     una búsqueda rápida en código generado, sin volver a C.
 *   - Caché de registros: hasta 6 registros PS1 viven en registros del
 *     host dentro de un bloque.
 *   - Caminos lentos (E/S, errores) fuera de línea, al final del bloque.
 *   - Bucles de espera detectados: se salta el tiempo en lugar de girar.
 */
#ifndef PSX_DYNAREC_H
#define PSX_DYNAREC_H

#include <stdint.h>
#include <stdbool.h>
#include "cpu.h"

#define DR_CODE_SIZE     (2u * 1024u * 1024u)
#define DR_HASH_BITS     14
#define DR_HASH_SIZE     (1u << DR_HASH_BITS)
#define DR_MAX_BLOCKS    16384
#define DR_MAX_INSNS     64
#define DR_NUM_PAGES     (PSX_RAM_SIZE >> PSX_CODE_PAGE_SHIFT)
#define DR_SLICE         1024u   /* ciclos PS1 máximos por entrada al código */

enum {
    DRH_LB, DRH_LBU, DRH_LH, DRH_LHU, DRH_LW,
    DRH_SB, DRH_SH, DRH_SW,
    DRH_INTERP, DRH_DIV, DRH_DIVU, DRH_OVF,
    DRH_COUNT
};

typedef struct {
    uint32_t pc;          /* 0xFFFFFFFF = libre/inválido */
    uint32_t code_off;
    uint16_t ninsns;
    uint16_t flags;
    uint32_t hash_slot;
    int32_t  page_next[2];
    uint16_t page[2];
    int32_t  link_head;   /* enlaces directos que llegan a este bloque */
} dr_block_t;

#define DR_MAX_LINKS 32768
typedef struct {
    uint32_t site_off;    /* byte del salto 'j' dentro del buffer de código */
    uint32_t target_pc;   /* pc PS1 de destino */
    int32_t  next;
} dr_link_t;

#define DRB_INTERP  1     /* se interpreta */
#define DRB_RAM     2     /* está en RAM (puede invalidarse) */
#define DRB_NOFAST  4     /* no entra en la tabla rápida (hooks) */
#define DRB_IDLE    8     /* bucle de espera detectado */

/* Direcciones tal como las ve el código generado */
typedef struct {
    uint32_t ram, code_page, code;
    uint32_t hash_pc, hash_code;   /* tablas rápidas */
    uint32_t irq_dirty;            /* &bus->irq_dirty */
    uint32_t helper[DRH_COUNT];
} dr_target_t;

typedef struct psx_dynarec dr_t;
/* Entra al código generado; devuelve el presupuesto de ciclos sobrante */
typedef int32_t (*dr_enter_fn)(dr_t *dr, uint32_t code_addr, int32_t budget);

struct psx_dynarec {
    psx_cpu_t *cpu;
    psx_bus_t *bus;

    uint8_t  *code;
    uint32_t  code_used;
    uint32_t  code_reserved;   /* trampolín y stubs al inicio */
    uint32_t  tramp_off, dispatch_off, exit_off;
    dr_target_t tgt;
    bool big_endian;

    int32_t  hash[DR_HASH_SIZE];
    uint32_t hash_pc[DR_HASH_SIZE];     /* tabla rápida: pc PS1 */
    uint32_t hash_code[DR_HASH_SIZE];   /* tabla rápida: dirección del código */
    dr_block_t blocks[DR_MAX_BLOCKS];
    uint32_t nblocks;
    dr_link_t links[DR_MAX_LINKS];
    uint32_t nlinks;
    int32_t  pend_head[DR_HASH_SIZE];   /* saltos esperando a que se compile su destino */
    int32_t  page_head[DR_NUM_PAGES];
    uint8_t  code_page[DR_NUM_PAGES];
    bool     flush_pending;

    dr_enter_fn enter;

    uint32_t stat_compiled, stat_invalidated, stat_flushes, stat_interp_blocks, stat_idle, stat_links;
    uint64_t stat_entries;
};

bool dr_init(dr_t *dr, psx_cpu_t *cpu);
void dr_free(dr_t *dr);
void dr_flush(dr_t *dr);
void dr_run(dr_t *dr, uint32_t cycles);
/* Vuelve a generar trampolín/stubs (tras cambiar tgt en las pruebas) */
void dr_emit_runtime(dr_t *dr);

typedef uint32_t (*dr_helper_fn)(psx_cpu_t *c, uint32_t a1, uint32_t a2, uint32_t a3);
extern const dr_helper_fn dr_helpers[DRH_COUNT];

#endif
