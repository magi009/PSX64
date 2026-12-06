/*
 * gpu_stub.h - GPU provisional (etapa 1). Acepta comandos y reporta
 * "listo" en GPUSTAT para que la BIOS avance. No dibuja nada todavía;
 * la GPU real (hacia el RDP del N64) llega en la etapa 3.
 */
#ifndef PSX_GPU_STUB_H
#define PSX_GPU_STUB_H

#include <stdint.h>

void     gpu_stub_reset(void);
void     gpu_stub_gp0(uint32_t v);
void     gpu_stub_gp1(uint32_t v, uint32_t *gpustat);
uint32_t gpu_stub_read(void);
uint32_t gpu_stub_stat(uint32_t gpustat);
uint32_t gpu_stub_gp0_count(void);

#endif
