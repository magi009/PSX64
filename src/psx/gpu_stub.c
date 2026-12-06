#include "gpu_stub.h"

static uint32_t gp0_count;

void gpu_stub_reset(void) { gp0_count = 0; }

void gpu_stub_gp0(uint32_t v) { (void)v; gp0_count++; }

void gpu_stub_gp1(uint32_t v, uint32_t *st)
{
    uint32_t cmd = v >> 24;
    switch (cmd) {
    case 0x00: *st = 0x14802000u; break;                           /* reset */
    case 0x03: *st = (*st & ~(1u << 23)) | ((v & 1) << 23); break; /* display on/off */
    case 0x04: *st = (*st & ~(3u << 29)) | ((v & 3) << 29); break; /* dirección DMA */
    case 0x08:                                                     /* modo de pantalla */
        *st = (*st & ~((0x3Fu << 17) | (1u << 16) | (1u << 14)))
            | ((v & 0x3F) << 17) | (((v >> 6) & 1) << 16) | (((v >> 7) & 1) << 14);
        break;
    default: break;
    }
}

uint32_t gpu_stub_read(void) { return 0; }

uint32_t gpu_stub_stat(uint32_t st)
{
    /* bits 26-28: listo para comando / VRAM->CPU / DMA */
    return st | 0x1C000000u;
}

uint32_t gpu_stub_gp0_count(void) { return gp0_count; }
