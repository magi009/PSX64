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
uint32_t gpu_hw_prims_count(void);

/* ---------------------------------------------------------------- */
/* Aceleración por hardware (RDP de la N64)                         */
/*
 * Con un backend activo, todo lo dibujado vive en 'target': una copia de
 * la VRAM de 1024x512 en formato N64 RGBA5551. La VRAM en formato PS1
 * sigue siendo la fuente de texturas, CLUT y transferencias.
 * Cada función devuelve false si no puede dibujar la primitiva; entonces
 * se dibuja por software sobre 'target' (tras esperar al hardware).
 */
typedef struct { int x, y; uint8_t r, g, b; int u, v; } gpu_hw_vtx_t;

/* Textura ya convertida: página de 256x256 texels RGBA5551 (fila = 256).
 * Bit 0 (alfa) = 1 si el texel se dibuja en esta pasada. Sólo es válida la
 * zona u0..u1, v0..v1 (inclusiva). */
typedef struct {
    const uint16_t *texels;
    int u0, v0, u1, v1;
} gpu_hw_tex_t;

typedef struct {
    bool semi;              /* semitransparencia activa */
    int semi_mode;          /* 0: B/2+F/2  1: B+F  2: B-F  3: B+F/4 */
    int da_x1, da_y1, da_x2, da_y2;   /* área de dibujo (inclusiva) */
} gpu_hw_draw_t;

typedef struct {
    bool (*triangle)(const gpu_hw_vtx_t v[3], bool shaded, const gpu_hw_draw_t *d);
    bool (*rect)(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, const gpu_hw_draw_t *d);
    bool (*fill)(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b);
    void (*sync)(void);     /* esperar a que el hardware termine */
    uint16_t *target;       /* 1024x512, formato N64 */
    /* Con textura. raw: sin modular por el color. d->semi: mezclar todos los
     * texels visibles (gpu.c ya separa opacos y semitransparentes). */
    bool (*tex_triangle)(const gpu_hw_vtx_t v[3], bool shaded, bool raw,
                         const gpu_hw_tex_t *t, const gpu_hw_draw_t *d);
    bool (*tex_rect)(int x, int y, int w, int h, int u, int v, uint8_t r, uint8_t g, uint8_t b,
                     bool raw, const gpu_hw_tex_t *t, const gpu_hw_draw_t *d);
} gpu_hw_ops_t;

/* Primitivas con textura: dibujadas por hardware y motivos para ir por software */
enum { GPU_TEX_HW, GPU_TEX_NOMEM, GPU_TEX_MASK, GPU_TEX_BIG, GPU_TEX_RANGE, GPU_TEX_STATS };
extern uint32_t gpu_tex_stat[GPU_TEX_STATS];
int gpu_tex_cache_init(int max_pages);   /* reserva la caché; devuelve cuántas páginas */
/* Estadística: primitivas con textura dibujadas por el hardware */
uint32_t  gpu_hw_tex_count(void);

void      gpu_set_hw(const gpu_hw_ops_t *ops);   /* NULL = sólo software */
uint16_t *gpu_hw_target(void);                   /* NULL si no hay backend */
void      gpu_hw_sync(void);
extern uint32_t gpu_prof_ticks;
/* esperas al hardware (ciclos y veces), bloques convertidos, páginas expulsadas e invalidadas */
extern uint32_t gpu_prof_sync_ticks, gpu_prof_syncs, gpu_prof_conv, gpu_prof_evict, gpu_prof_inval;   /* N64: ciclos de contador dentro de gpu_gp0 */

static inline uint16_t gpu_ps1_to_n64(uint16_t c)
{
    return (uint16_t)(((c & 0x1F) << 11) | ((c & 0x3E0) << 1) | ((c >> 9) & 0x3E) | (c >> 15));
}
static inline uint16_t gpu_n64_to_ps1(uint16_t c)
{
    return (uint16_t)(((c >> 11) & 0x1F) | (((c >> 6) & 0x1F) << 5) | (((c >> 1) & 0x1F) << 10) | ((c & 1) << 15));
}

#endif
