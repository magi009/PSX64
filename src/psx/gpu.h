/*
 * gpu.h - GPU de la PlayStation por software (etapa 3).
 *
 * Dibuja en una VRAM de 1024x512 píxeles de 16 bits (formato PS1:
 * bit 15 = máscara, bits 14-10 azul, 9-5 verde, 4-0 rojo), igual que el
 * hardware real. El frontend copia la zona visible a la pantalla de la N64.
 */
#ifndef PSX_GPU_H
#define PSX_GPU_H

#include <stdint.h>
#include <stdbool.h>

#define VRAM_W 1024
#define VRAM_H 512

typedef struct {
    bool enabled;
    uint16_t x, y;          /* inicio de la imagen visible en VRAM */
    uint16_t w, h;          /* tamaño en píxeles de VRAM */
    bool rgb24;             /* modo de 24 bits (vídeos) */
} gpu_display_t;

bool     gpu_init(void);
void     gpu_reset(void);
void     gpu_gp0(uint32_t v);
void     gpu_gp1(uint32_t v);
uint32_t gpu_read(void);
uint32_t gpu_stat(void);
void     gpu_vblank(void);          /* alterna el campo entrelazado */

uint16_t *gpu_vram(void);
void     gpu_get_display(gpu_display_t *d);
uint32_t gpu_frame_count(void);     /* vblanks vistos */

/* Estadísticas */
uint32_t gpu_gp0_count(void);
uint32_t gpu_prims_count(void);

#endif
