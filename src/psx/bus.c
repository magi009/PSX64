/*
 * bus.c - Mapa de memoria PSX, controlador de interrupciones, DMA,
 * timers y stubs de periféricos (GPU, SPU, CD-ROM, pad).
 *
 * Etapa 1: lo justo para que la BIOS arranque hasta el shell y para
 * correr ejecutables de prueba (PS-X EXE) que imprimen por TTY.
 */
#include "bus.h"
#include "endian.h"
#include "gpu.h"
#include "cdrom.h"
#include "sio.h"

#include <stdlib.h>
#include <string.h>

#define CPU_HZ          33868800u
#define VBLANK_PERIOD   (CPU_HZ / 60u)

/* ---------------------------------------------------------------- */

bool psx_bus_init(psx_bus_t *b)
{
    memset(b, 0, sizeof(*b));
    b->ram  = malloc(PSX_RAM_SIZE);
    b->bios = malloc(PSX_BIOS_SIZE);
    if (!b->ram || !b->bios || !gpu_init()) {
        psx_bus_free(b);
        return false;
    }
    memset(b->bios, 0, PSX_BIOS_SIZE);
    psx_bus_reset(b);
    return true;
}

void psx_bus_free(psx_bus_t *b)
{
    free(b->ram);  b->ram = NULL;
    free(b->bios); b->bios = NULL;
}

void psx_bus_reset(psx_bus_t *b)
{
    memset(b->ram, 0, PSX_RAM_SIZE);
    memset(b->scratch, 0, sizeof(b->scratch));
    b->i_stat = b->i_mask = 0;
    b->irq_dirty = true;
    memset(b->memctl, 0, sizeof(b->memctl));
    b->ram_size = 0x00000B88;
    b->cache_ctl = 0;
    memset(b->dma, 0, sizeof(b->dma));
    b->dpcr = 0x07654321;
    b->dicr = 0;
    memset(b->timer, 0, sizeof(b->timer));
    b->timer_frac = 0;
    b->vblank_cycles = 0;
    memset(b->spu_regs, 0, sizeof(b->spu_regs));
    b->unhandled_reads = b->unhandled_writes = 0;
    gpu_reset();
    cdrom_reset();
    sio_reset();
}

bool psx_bus_load_bios(psx_bus_t *b, const uint8_t *data, uint32_t size)
{
    if (size != PSX_BIOS_SIZE)
        return false;
    memcpy(b->bios, data, size);
    mem_fix_loaded(b->bios, size);
    return true;
}

void psx_bus_irq(psx_bus_t *b, int irq)
{
    b->i_stat |= 1u << irq;
    b->irq_dirty = true;
    b->irq_count[irq]++;
}

/* ---------------------------------------------------------------- */
/* DMA                                                              */

static void dma_update_master(psx_bus_t *b)
{
    uint32_t d = b->dicr;
    bool old = (d >> 31) & 1;
    bool force = (d >> 15) & 1;
    bool master_en = (d >> 23) & 1;
    uint32_t en = (d >> 16) & 0x7F;
    uint32_t fl = (d >> 24) & 0x7F;
    bool now = force || (master_en && (en & fl));
    if (now) d |= 0x80000000u; else d &= ~0x80000000u;
    b->dicr = d;
    if (now && !old)
        psx_bus_irq(b, IRQ_DMA);
}

static void dma_finish(psx_bus_t *b, int ch)
{
    b->dma[ch].chcr &= ~((1u << 24) | (1u << 28));
    if (b->dicr & (1u << (16 + ch)))
        b->dicr |= 1u << (24 + ch);
    dma_update_master(b);
}

static void dma_run(psx_bus_t *b, int ch)
{
    psx_dma_ch_t *c = &b->dma[ch];
    b->dma_runs[ch]++;
    b->dma_last_chcr[ch] = c->chcr;
    b->dma_last_bcr[ch] = c->bcr;
    uint32_t sync = (c->chcr >> 9) & 3;
    bool from_ram = c->chcr & 1;
    int32_t step = (c->chcr & 2) ? -4 : 4;
    uint32_t addr = c->madr & 0x1FFFFC;

    if (ch == 6) {
        /* OTC: limpia la tabla de ordenamiento (lista enlazada hacia atrás) */
        uint32_t n = c->bcr & 0xFFFF;
        if (n == 0) n = 0x10000;
        while (n--) {
            uint32_t v = n ? ((addr - 4) & 0x1FFFFF) : 0x00FFFFFF;
            mem_w32(b->ram, addr, v);
            psx_bus_ram_written(b, addr);
            addr = (addr - 4) & 0x1FFFFC;
        }
    } else if (sync == 2) {
        /* Linked list (GPU) */
        uint32_t guard = 0;
        for (;;) {
            uint32_t hdr = mem_r32(b->ram, addr);
            uint32_t n = hdr >> 24;
            for (uint32_t i = 0; i < n; i++) {
                addr = (addr + 4) & 0x1FFFFC;
                gpu_gp0(mem_r32(b->ram, addr));
                b->dma_words[ch]++;
            }
            if (hdr & 0x800000) break;
            addr = hdr & 0x1FFFFC;
            if (++guard > 0x100000) break; /* protección contra listas cíclicas */
        }
    } else {
        /* Manual (0) o por bloques (1) */
        uint32_t words;
        if (sync == 0) {
            words = c->bcr & 0xFFFF;
            if (words == 0) words = 0x10000;
        } else {
            words = (c->bcr & 0xFFFF) * (c->bcr >> 16);
        }
        while (words--) {
            if (from_ram) {
                uint32_t v = mem_r32(b->ram, addr);
                if (ch == 2) gpu_gp0(v);
                /* SPU (4), MDEC (0) y otros: se ignoran en esta etapa */
            } else {
                uint32_t v = 0;
                if (ch == 2) v = gpu_read();
                else if (ch == 3) v = cdrom_dma_read();
                mem_w32(b->ram, addr, v);
                psx_bus_ram_written(b, addr);
            }
            addr = (addr + step) & 0x1FFFFC;
        }
    }
    dma_finish(b, ch);
}

static void dma_write(psx_bus_t *b, uint32_t off, uint32_t v)
{
    if (off >= 0x70) {
        if (off == 0x70) b->dpcr = v;
        else if (off == 0x74) {
            /* bits 24-30: escribir 1 borra el flag; el bit 31 (maestro) se
             * conserva para que dma_update_master sólo dispare la IRQ en un
             * flanco 0 -> 1 real */
            uint32_t ack = v & 0x7F000000u;
            b->dicr = (b->dicr & 0xFF000000u & ~ack) | (v & 0x00FF803Fu);
            dma_update_master(b);
        }
        return;
    }
    int ch = off >> 4;
    psx_dma_ch_t *c = &b->dma[ch];
    switch (off & 0xC) {
    case 0x0: c->madr = v & 0xFFFFFF; break;
    case 0x4: c->bcr = v; break;
    case 0x8:
        if (ch == 6) v = (v & 0x51000000u) | 2u;
        c->chcr = v;
        {
            bool enabled = (b->dpcr >> (ch * 4 + 3)) & 1;
            bool start = (v >> 24) & 1;
            bool trigger = (((v >> 9) & 3) != 0) || ((v >> 28) & 1);
            if (enabled && start && trigger)
                dma_run(b, ch);
        }
        break;
    }
}

static uint32_t dma_read(psx_bus_t *b, uint32_t off)
{
    if (off == 0x70) return b->dpcr;
    if (off == 0x74) return b->dicr;
    if (off > 0x74) return 0;
    psx_dma_ch_t *c = &b->dma[off >> 4];
    switch (off & 0xC) {
    case 0x0: return c->madr;
    case 0x4: return c->bcr;
    case 0x8: return c->chcr;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* Timers (simplificados: todos cuentan con el reloj del sistema)   */

static void timer_advance(psx_bus_t *b, int n, uint32_t ticks)
{
    psx_timer_t *t = &b->timer[n];
    while (ticks) {
        uint32_t cnt = t->counter;
        uint32_t limit = (t->mode & 0x8) ? t->target : 0xFFFF;
        uint32_t to_limit = (limit >= cnt) ? (limit - cnt) : (0x10000 - cnt + limit);
        if (to_limit == 0) to_limit = 0x10000;
        if (ticks < to_limit) {
            t->counter = (uint16_t)(cnt + ticks);
            return;
        }
        ticks -= to_limit;
        cnt = limit;
        bool irq = false;
        if (cnt == t->target) {
            t->mode |= 1u << 11;
            if (t->mode & 0x10) irq = true;
        }
        if (cnt == 0xFFFF) {
            t->mode |= 1u << 12;
            if (t->mode & 0x20) irq = true;
        }
        if (irq) psx_bus_irq(b, IRQ_TMR0 + n);
        t->counter = (t->mode & 0x8 && cnt == t->target) ? 0 : (uint16_t)(cnt + 1);
    }
}

static uint32_t timer_read(psx_bus_t *b, uint32_t off)
{
    int n = (off >> 4) & 3;
    if (n > 2) return 0;
    psx_timer_t *t = &b->timer[n];
    switch (off & 0xC) {
    case 0x0: return t->counter;
    case 0x4: { uint32_t m = t->mode; t->mode &= ~((1u << 11) | (1u << 12)); return m; }
    case 0x8: return t->target;
    }
    return 0;
}

static void timer_write(psx_bus_t *b, uint32_t off, uint32_t v)
{
    int n = (off >> 4) & 3;
    if (n > 2) return;
    psx_timer_t *t = &b->timer[n];
    switch (off & 0xC) {
    case 0x0: t->counter = (uint16_t)v; break;
    case 0x4: t->mode = (uint16_t)((v & 0x3FF) | (1u << 10)); t->counter = 0; break;
    case 0x8: t->target = (uint16_t)v; break;
    }
}

void psx_bus_tick(psx_bus_t *b, uint32_t cycles)
{
    for (int n = 0; n < 3; n++) {
        uint32_t ticks = cycles;
        if (n == 2 && (b->timer[2].mode & 0x200)) {
            /* timer 2: reloj del sistema / 8 */
            uint32_t total = b->timer_frac + cycles;
            ticks = total >> 3;
            b->timer_frac = total & 7;
        }
        if (ticks) timer_advance(b, n, ticks);
    }

    cdrom_tick(b, cycles);
    sio_tick(b, cycles);

    b->vblank_cycles += cycles;
    if (b->vblank_cycles >= VBLANK_PERIOD) {
        b->vblank_cycles -= VBLANK_PERIOD;
        gpu_vblank();
        psx_bus_irq(b, IRQ_VBLANK);
    }
}

/* ---------------------------------------------------------------- */
/* Región de E/S 0x1F801000 - 0x1F802FFF                            */

static uint32_t io_read(psx_bus_t *b, uint32_t pa, int size)
{
    uint32_t off = pa - 0x1F801000u;

    if (off < 0x24) return b->memctl[off >> 2];
    if (off >= 0x40 && off < 0x50) return sio_read(off - 0x40, size);   /* mandos */
    if (off >= 0x50 && off < 0x60) {           /* SIO1 (puerto serie): sin uso */
        if ((off & 0xF) == 0x4) return 0x00000007;
        return 0;
    }
    if (off == 0x60) return b->ram_size;
    if (off == 0x70) { sio_poll(); return b->i_stat; }
    if (off == 0x74) return b->i_mask;
    if (off >= 0x80 && off < 0x100) return dma_read(b, (off - 0x80) & ~3u);
    if (off >= 0x100 && off < 0x130) return timer_read(b, (off - 0x100) & ~3u);
    if (off >= 0x800 && off < 0x804) return cdrom_read(off - 0x800);
    if (off == 0x810) return gpu_read();
    if (off == 0x814) return gpu_stat();
    if (off >= 0x820 && off < 0x828) return 0; /* MDEC (stub) */
    if (off >= 0xC00 && off < 0x1000) {        /* SPU */
        uint32_t r = (off - 0xC00) >> 1;
        if (off == 0xDAE)                      /* SPUSTAT refleja SPUCNT */
            return b->spu_regs[(0xDAA - 0xC00) >> 1] & 0x3F;
        uint32_t v = b->spu_regs[r];
        if (size == 4 && r + 1 < 0x200) v |= (uint32_t)b->spu_regs[r + 1] << 16;
        return v;
    }
    if (off >= 0x1000) return 0xFFFFFFFFu;     /* Expansión 2 */

    b->unhandled_reads++;
    b->last_unhandled_addr = pa;
    return 0;
}

static void io_write(psx_bus_t *b, uint32_t pa, uint32_t v, int size)
{
    uint32_t off = pa - 0x1F801000u;

    if (off < 0x24) { b->memctl[off >> 2] = v; return; }
    if (off >= 0x40 && off < 0x50) { sio_write(off - 0x40, v, size); return; }
    if (off >= 0x50 && off < 0x60) return;     /* SIO1 */
    if (off == 0x60) { b->ram_size = v; return; }
    if (off == 0x70) { b->i_stat &= v; b->irq_dirty = true; b->istat_writes++; return; }
    if (off == 0x74) { b->i_mask = v & 0x7FF; b->irq_dirty = true; return; }
    if (off >= 0x80 && off < 0x100) { dma_write(b, (off - 0x80) & ~3u, v); return; }
    if (off >= 0x100 && off < 0x130) { timer_write(b, (off - 0x100) & ~3u, v); return; }
    if (off >= 0x800 && off < 0x804) { cdrom_write(off - 0x800, (uint8_t)v); return; }
    if (off == 0x810) { gpu_gp0(v); return; }
    if (off == 0x814) { gpu_gp1(v); return; }
    if (off >= 0x820 && off < 0x828) return;   /* MDEC (stub) */
    if (off >= 0xC00 && off < 0x1000) {        /* SPU */
        uint32_t r = (off - 0xC00) >> 1;
        b->spu_regs[r] = (uint16_t)v;
        if (size == 4 && r + 1 < 0x200) b->spu_regs[r + 1] = (uint16_t)(v >> 16);
        return;
    }
    if (off >= 0x1000) return;                 /* Expansión 2 (POST, etc.) */

    b->unhandled_writes++;
    b->last_unhandled_addr = pa;
}

/* Lecturas de 8/16 bits: los registros SPU (16 bits) y CD-ROM (8 bits)
 * se direccionan exactos; el resto son registros de 32 bits. */
static uint32_t io_read_sized(psx_bus_t *b, uint32_t pa, int size)
{
    if ((pa >= 0x1F801C00u && pa < 0x1F802000u) || (pa >= 0x1F801800u && pa < 0x1F801804u))
        return io_read(b, pa, size);
    return io_read(b, pa & ~3u, 4) >> ((pa & 3) * 8);
}

/* ---------------------------------------------------------------- */
/* Accesos públicos                                                 */

#define IS_RAM(pa)     ((pa) < 0x00800000u)
#define IS_BIOS(pa)    ((pa) >= 0x1FC00000u && (pa) < 0x1FC80000u)
#define IS_SCRATCH(pa) ((pa) >= 0x1F800000u && (pa) < 0x1F800400u)
#define IS_IO(pa)      ((pa) >= 0x1F801000u && (pa) < 0x1F803000u)
#define IS_EXP1(pa)    ((pa) >= 0x1F000000u && (pa) < 0x1F800000u)

uint32_t psx_bus_read32(psx_bus_t *b, uint32_t addr)
{
    uint32_t pa = psx_phys(addr);
    if (IS_RAM(pa))     return mem_r32(b->ram, pa & 0x1FFFFF);
    if (IS_BIOS(pa))    return mem_r32(b->bios, pa & 0x7FFFF);
    if (IS_SCRATCH(pa)) return mem_r32(b->scratch, pa & 0x3FF);
    if (IS_IO(pa))      return io_read(b, pa, 4);
    if (IS_EXP1(pa))    return 0xFFFFFFFFu;
    if (pa == 0xFFFE0130u) return b->cache_ctl;
    b->unhandled_reads++;
    b->last_unhandled_addr = pa;
    return 0;
}

uint16_t psx_bus_read16(psx_bus_t *b, uint32_t addr)
{
    uint32_t pa = psx_phys(addr);
    if (IS_RAM(pa))     return mem_r16(b->ram, pa & 0x1FFFFF);
    if (IS_BIOS(pa))    return mem_r16(b->bios, pa & 0x7FFFF);
    if (IS_SCRATCH(pa)) return mem_r16(b->scratch, pa & 0x3FF);
    if (IS_IO(pa))      return (uint16_t)io_read_sized(b, pa, 2);
    if (IS_EXP1(pa))    return 0xFFFF;
    b->unhandled_reads++;
    b->last_unhandled_addr = pa;
    return 0;
}

uint8_t psx_bus_read8(psx_bus_t *b, uint32_t addr)
{
    uint32_t pa = psx_phys(addr);
    if (IS_RAM(pa))     return mem_r8(b->ram, pa & 0x1FFFFF);
    if (IS_BIOS(pa))    return mem_r8(b->bios, pa & 0x7FFFF);
    if (IS_SCRATCH(pa)) return mem_r8(b->scratch, pa & 0x3FF);
    if (IS_IO(pa))      return (uint8_t)io_read_sized(b, pa, 1);
    if (IS_EXP1(pa))    return 0xFF;
    b->unhandled_reads++;
    b->last_unhandled_addr = pa;
    return 0;
}

void psx_bus_write32(psx_bus_t *b, uint32_t addr, uint32_t v)
{
    uint32_t pa = psx_phys(addr);
    if (IS_RAM(pa))     { mem_w32(b->ram, pa & 0x1FFFFF, v); psx_bus_ram_written(b, pa & 0x1FFFFF); return; }
    if (IS_SCRATCH(pa)) { mem_w32(b->scratch, pa & 0x3FF, v); return; }
    if (IS_IO(pa))      { io_write(b, pa, v, 4); return; }
    if (IS_BIOS(pa) || IS_EXP1(pa)) return;
    if (pa == 0xFFFE0130u) { b->cache_ctl = v; return; }
    b->unhandled_writes++;
    b->last_unhandled_addr = pa;
}

void psx_bus_write16(psx_bus_t *b, uint32_t addr, uint16_t v)
{
    uint32_t pa = psx_phys(addr);
    if (IS_RAM(pa))     { mem_w16(b->ram, pa & 0x1FFFFF, v); psx_bus_ram_written(b, pa & 0x1FFFFF); return; }
    if (IS_SCRATCH(pa)) { mem_w16(b->scratch, pa & 0x3FF, v); return; }
    if (IS_IO(pa))      { io_write(b, pa, v, 2); return; }
    if (IS_BIOS(pa) || IS_EXP1(pa)) return;
    b->unhandled_writes++;
    b->last_unhandled_addr = pa;
}

void psx_bus_write8(psx_bus_t *b, uint32_t addr, uint8_t v)
{
    uint32_t pa = psx_phys(addr);
    if (IS_RAM(pa))     { mem_w8(b->ram, pa & 0x1FFFFF, v); psx_bus_ram_written(b, pa & 0x1FFFFF); return; }
    if (IS_SCRATCH(pa)) { mem_w8(b->scratch, pa & 0x3FF, v); return; }
    if (IS_IO(pa))      { io_write(b, pa, v, 1); return; }
    if (IS_BIOS(pa) || IS_EXP1(pa)) return;
    b->unhandled_writes++;
    b->last_unhandled_addr = pa;
}
