/*
 * gpu_rdp.h - Backend de la GPU de la PS1 sobre el RDP de la N64 (rdpq).
 */
#ifndef GPU_RDP_H
#define GPU_RDP_H

#include <libdragon.h>
#include <stdbool.h>
#include "psx/gpu.h"

/* Reserva el destino de dibujo (1 MB). Devuelve false si no hay memoria. */
bool gpu_rdp_init(void);
const gpu_hw_ops_t *gpu_rdp_ops(void);

/* Escala la zona visible de la PS1 al framebuffer 'fb' usando el RDP y
 * espera a que termine (para poder dibujar texto encima con el CPU). */
void gpu_rdp_present(surface_t *fb, const gpu_display_t *d);

#endif
