/*
 * bus.h - Mapa de memoria de la PlayStation y registros de E/S básicos.
 */
#ifndef PSX_BUS_H
#define PSX_BUS_H

#include <stdint.h>
#include <stdbool.h>

#define PSX_RAM_SIZE     (2u * 1024u * 1024u)
#define PSX_BIOS_SIZE    (512u * 1024u)
#define PSX_SCRATCH_SIZE 1024u

/* Bits de interrupción (I_STAT / I_MASK) */
enum {
    IRQ_VBLANK = 0, IRQ_GPU = 1, IRQ_CDROM = 2, IRQ_DMA = 3,
    IRQ_TMR0 = 4, IRQ_TMR1 = 5, IRQ_TMR2 = 6, IRQ_PAD = 7,
    IRQ_SIO = 8, IRQ_SPU = 9, IRQ_LIGHTPEN = 10
};

typedef struct {
    uint16_t counter, mode, target;
} psx_timer_t;

typedef struct {
    uint32_t madr, bcr, chcr;
} psx_dma_ch_t;

typedef struct psx_bus {
    uint8_t *ram;      /* 2 MB, palabras nativas (ver endian.h) */
    uint8_t *bios;     /* 512 KB */
    uint8_t scratch[PSX_SCRATCH_SIZE] __attribute__((aligned(8)));

    uint32_t i_stat, i_mask;
    bool irq_dirty;    /* el estado de IRQ cambió: el CPU debe reevaluar */
    uint32_t memctl[9];
    uint32_t ram_size;
    uint32_t cache_ctl;

    psx_dma_ch_t dma[7];
    uint32_t dpcr, dicr;

    psx_timer_t timer[3];
    uint32_t timer_frac;

    uint32_t vblank_cycles;

    uint16_t spu_regs[0x200];  /* 0x1F801C00-0x1F801FFF */

    /* Recompilador: marca de código compilado por cada 256 bytes de RAM.
     * Si se escribe en un bloque marcado se avisa para descartar el código. */
    uint8_t *code_page;
    void (*invalidate)(void *user, uint32_t ram_off);
    void *invalidate_user;

    /* Contadores para depuración */
    uint32_t irq_count[11], istat_writes;
    uint32_t dma_runs[7], dma_words[7], dma_last_chcr[7], dma_last_bcr[7];
    uint32_t unhandled_reads, unhandled_writes;
    uint32_t last_unhandled_addr;
} psx_bus_t;

bool psx_bus_init(psx_bus_t *b);
void psx_bus_free(psx_bus_t *b);
void psx_bus_reset(psx_bus_t *b);

/* Carga la BIOS desde un buffer con bytes tal como vienen del archivo */
bool psx_bus_load_bios(psx_bus_t *b, const uint8_t *data, uint32_t size);

/* Accesos con dirección virtual (KUSEG/KSEG0/KSEG1/KSEG2).
 * La alineación ya fue verificada por el CPU. */
uint32_t psx_bus_read32(psx_bus_t *b, uint32_t addr);
uint16_t psx_bus_read16(psx_bus_t *b, uint32_t addr);
uint8_t  psx_bus_read8 (psx_bus_t *b, uint32_t addr);
void psx_bus_write32(psx_bus_t *b, uint32_t addr, uint32_t v);
void psx_bus_write16(psx_bus_t *b, uint32_t addr, uint16_t v);
void psx_bus_write8 (psx_bus_t *b, uint32_t addr, uint8_t v);

/* Avanza el tiempo del sistema (ciclos de CPU a 33.8688 MHz) */
void psx_bus_tick(psx_bus_t *b, uint32_t cycles);

void psx_bus_irq(psx_bus_t *b, int irq);
static inline bool psx_bus_irq_pending(const psx_bus_t *b) { return (b->i_stat & b->i_mask) != 0; }

#define PSX_CODE_PAGE_SHIFT 8
static inline void psx_bus_ram_written(psx_bus_t *b, uint32_t ram_off)
{
    if (b->code_page && b->code_page[ram_off >> PSX_CODE_PAGE_SHIFT])
        b->invalidate(b->invalidate_user, ram_off);
}

/* Convierte dirección virtual a física */
static inline uint32_t psx_phys(uint32_t addr)
{
    static const uint32_t mask[8] = {
        0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, /* KUSEG */
        0x7FFFFFFFu,                                        /* KSEG0 */
        0x1FFFFFFFu,                                        /* KSEG1 */
        0xFFFFFFFFu, 0xFFFFFFFFu                            /* KSEG2 */
    };
    return addr & mask[addr >> 29];
}

#endif
